/* lattice-account-manager.c - every signed-in account, and the active one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The manager LatticeApp owns:
 *
 *   - the accounts, as a GListModel of LatticeAccount, and which one is
 *     active (the frontends draw the active account's rooms);
 *   - the account list, `$XDG_DATA_HOME/lattice/accounts.yaml` (0600 in
 *     a 0700 directory, written atomically): user ids, homeservers and
 *     the active account, never a token;
 *   - the secret store every account shares, by `security.secret_backend`:
 *     the desktop keyring (libsecret), or matrix-glib's passphrase files
 *     under `$XDG_DATA_HOME/lattice/secrets/` with the passphrase asked
 *     through the frontend's LatticeSecretPrompt; tests and ephemeral
 *     sessions use the in-memory store (lattice_account_manager_use_memory_secrets());
 *   - homeserver probing for the login screen (discovery, login flows,
 *     OAuth 2.0 metadata).
 *
 * Account directories are named by a hash of the user id
 * (`accounts/<sha256 prefix>/`), so the data directory listing does not
 * name the accounts.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "model/lattice-draft-store-private.h"
#include "ipc/lattice-remote-private.h"
#include "plugin/lattice-plugin-private.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>

#define ACCOUNTS_MAX_FILE (64 * 1024)

/**
 * LatticeAccountManager:
 *
 * The accounts.
 */
struct _LatticeAccountManager
{
	GObject               parent_instance;

	LatticeConfig        *config;
	gchar                *data_dir;
	GListStore           *accounts;
	LatticeAccount       *active;
	MatrixSecretStore    *secrets;
	gboolean              memory_secrets;
	LatticeSecretPrompt  *prompt;
	LatticeSystemKey     *system_key;           /* the frontend's, or NULL: the passphrase is typed */
	GBytes               *sealed;               /* the passphrase, sealed with it; NULL when it is not */
	gboolean              sealed_only;          /* lattice made the passphrase up: nobody can type it */
	LatticeNotifier      *notifier;
	LatticePluginManager *plugins;
	gulong                config_id;
	gboolean              loading;
	gboolean              offline;      /* load opens stores read-only (lattice --query) */
	GHashTable           *oidc_clients;  /* issuer -> client id, lazy */
	gboolean              oidc_read;     /* oidc-clients.yaml was read (off the main loop) */
	gboolean              content_locked;       /* the app lock is closed */
	gchar                *passphrase_verifier;  /* PBKDF2 verifier, memory only */
	LatticeDaemonClient  *daemon;               /* the daemon has the accounts; NULL without one */
	gchar                *pending_passphrase;   /* wiped once verified or refused */
	LatticeDraftStore    *drafts;               /* the app's, or NULL while it has none */
	gint                  list_damaged;         /* atomic: accounts.yaml holds what is not in the list; kept
	                                             * aside before it is written (see write_list()) */
};

G_DEFINE_FINAL_TYPE(LatticeAccountManager, lattice_account_manager, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONFIG,
	PROP_ACTIVE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static guint gate_signal;

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
on_config_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeAccountManager *self;
	guint i;

	(void)config;
	self = LATTICE_ACCOUNT_MANAGER(user_data);
	if (key == NULL || (!g_str_has_prefix(key, "matrix.") && !g_str_has_prefix(key, "security.") &&
	                    !g_str_has_prefix(key, "media.") && !g_str_has_prefix(key, "search.")))
		return;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->accounts)); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		lattice_account_apply_config_internal(account);
	}
}

static void
lattice_account_manager_dispose(
	GObject *object
){
	LatticeAccountManager *self;

	self = LATTICE_ACCOUNT_MANAGER(object);
	if (self->config != NULL)
		g_clear_signal_handler(&self->config_id, self->config);
	if (self->accounts != NULL)
		lattice_account_manager_stop_all(self);
	g_clear_object(&self->active);
	g_clear_object(&self->accounts);
	g_clear_object(&self->daemon);
	g_clear_object(&self->secrets);
	g_clear_object(&self->prompt);
	g_clear_object(&self->system_key);
	g_clear_pointer(&self->sealed, g_bytes_unref);
	g_clear_object(&self->notifier);
	g_clear_object(&self->drafts);
	if (self->plugins != NULL)
		lattice_plugin_manager_set_secret_store_func_internal(self->plugins, NULL, NULL);
	g_clear_object(&self->plugins);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lattice_account_manager_parent_class)->dispose(object);
}

static void
lattice_account_manager_finalize(
	GObject *object
){
	g_free(LATTICE_ACCOUNT_MANAGER(object)->data_dir);
	g_free(LATTICE_ACCOUNT_MANAGER(object)->passphrase_verifier);
	lattice_secret_free(LATTICE_ACCOUNT_MANAGER(object)->pending_passphrase);
	g_clear_pointer(&LATTICE_ACCOUNT_MANAGER(object)->oidc_clients, g_hash_table_unref);
	G_OBJECT_CLASS(lattice_account_manager_parent_class)->finalize(object);
}

static void
lattice_account_manager_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeAccountManager *self;

	self = LATTICE_ACCOUNT_MANAGER(object);
	switch (prop_id)
	{
	case PROP_CONFIG:
		g_value_set_object(value, self->config);
		break;
	case PROP_ACTIVE:
		g_value_set_object(value, self->active);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_account_manager_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeAccountManager *self;

	self = LATTICE_ACCOUNT_MANAGER(object);
	switch (prop_id)
	{
	case PROP_CONFIG:
		self->config = g_value_dup_object(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_account_manager_constructed(
	GObject *object
){
	LatticeAccountManager *self;

	G_OBJECT_CLASS(lattice_account_manager_parent_class)->constructed(object);
	self = LATTICE_ACCOUNT_MANAGER(object);
	if (self->config == NULL)
		self->config = lattice_config_new();
	self->config_id = g_signal_connect(self->config, "changed", G_CALLBACK(on_config_changed), self);
}

static void
lattice_account_manager_class_init(
	LatticeAccountManagerClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_account_manager_dispose;
	object_class->finalize = lattice_account_manager_finalize;
	object_class->get_property = lattice_account_manager_get_property;
	object_class->set_property = lattice_account_manager_set_property;
	object_class->constructed = lattice_account_manager_constructed;

	/**
	 * LatticeAccountManager:config:
	 *
	 * The configuration accounts read their matrix.*, security.*, media.*
	 * and notifications.* options from.
	 */
	props[PROP_CONFIG] = g_param_spec_object("config", NULL, NULL, LATTICE_TYPE_CONFIG,
	                                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeAccountManager:active:
	 *
	 * The account the frontends show, or %NULL.
	 */
	props[PROP_ACTIVE] = g_param_spec_object("active", NULL, NULL, LATTICE_TYPE_ACCOUNT,
	                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/* liblattice's own, for the app lock of a client of the daemon with a
	 * passphrase store: "close" when it becomes one (nobody asked this
	 * user for the passphrase yet), "open" when they just gave it, "known"
	 * when there is something to check it against now */
	gate_signal = g_signal_new("passphrase-gate", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                           G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_account_manager_init(
	LatticeAccountManager *self
){
	self->accounts = g_list_store_new(LATTICE_TYPE_ACCOUNT);
	self->data_dir = g_build_filename(g_get_user_data_dir(), "lattice", NULL);
}

/**
 * lattice_account_manager_new:
 * @config: (nullable): the configuration, or %NULL for the defaults
 *
 * Returns: (transfer full): a manager with no accounts loaded yet
 */
LatticeAccountManager *
lattice_account_manager_new(
	LatticeConfig *config
){
	return g_object_new(LATTICE_TYPE_ACCOUNT_MANAGER, "config", config, NULL);
}

/**
 * lattice_account_manager_get_config:
 * @self: a #LatticeAccountManager
 *
 * Returns: (transfer none): the configuration
 */
LatticeConfig *
lattice_account_manager_get_config(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return self->config;
}

/**
 * lattice_account_manager_set_data_dir:
 * @self: a #LatticeAccountManager
 * @dir: (nullable): where accounts.yaml, account stores and passphrase
 *   secrets live; %NULL for `$XDG_DATA_HOME/lattice`
 *
 * Changes the data directory (before anything is loaded).
 */
void
lattice_account_manager_set_data_dir(
	LatticeAccountManager *self,
	const gchar           *dir
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	g_free(self->data_dir);
	g_clear_pointer(&self->oidc_clients, g_hash_table_unref);
	self->data_dir = (dir != NULL) ? g_strdup(dir) : g_build_filename(g_get_user_data_dir(), "lattice", NULL);
}

/**
 * lattice_account_manager_get_data_dir:
 * @self: a #LatticeAccountManager
 *
 * Returns: (transfer none): the data directory
 */
const gchar *
lattice_account_manager_get_data_dir(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return self->data_dir;
}

/* the store plugins' secret settings use: the accounts' own, opened when
 * that needs nothing from the user; NULL while a passphrase store is
 * locked */
static GObject *
plugin_secret_store(
	gpointer user_data
){
	return (GObject *)lattice_account_manager_open_secret_store_internal(user_data);
}

/**
 * lattice_account_manager_set_plugins:
 * @self: a #LatticeAccountManager
 * @plugins: (nullable): the plugin manager hooks are dispatched to
 *
 * Accounts dispatch `message_received` and `room_opened` to @plugins.
 */
void
lattice_account_manager_set_plugins(
	LatticeAccountManager *self,
	LatticePluginManager  *plugins
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	if (self->plugins != NULL)
		lattice_plugin_manager_set_secret_store_func_internal(self->plugins, NULL, NULL);
	g_set_object(&self->plugins, plugins);
	/* plugins' secret settings (API tokens) live in the same store */
	if (plugins != NULL)
		lattice_plugin_manager_set_secret_store_func_internal(plugins, plugin_secret_store, self);
}

LatticePluginManager *
lattice_account_manager_get_plugins_internal(
	LatticeAccountManager *self
){
	return self->plugins;
}

/**
 * lattice_account_manager_set_notifier:
 * @self: a #LatticeAccountManager
 * @notifier: (nullable): what shows notifications (the frontend)
 *
 * Without a notifier nothing is shown.
 */
void
lattice_account_manager_set_notifier(
	LatticeAccountManager *self,
	LatticeNotifier       *notifier
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	g_set_object(&self->notifier, notifier);
}

/**
 * lattice_account_manager_get_notifier:
 * @self: a #LatticeAccountManager
 *
 * Returns: (transfer none) (nullable): the notifier
 */
LatticeNotifier *
lattice_account_manager_get_notifier(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return self->notifier;
}

/*
 * lattice_transport_configure_internal:
 *
 * matrix.proxy (http, https or socks5; empty: the system's settings) and
 * matrix.request_timeout (seconds, per request attempt) onto @http.
 * matrix-glib never falls back to a direct connection when the proxy
 * cannot be reached; an invalid proxy URI fails here, and the caller must
 * then not connect at all (fail closed).
 */
gboolean
lattice_transport_configure_internal(
	MatrixHttp    *http,
	LatticeConfig *config,
	GError       **error
){
	g_autofree gchar *proxy = NULL;
	g_autoptr(GError) local = NULL;

	if (config == NULL)
		return TRUE;
	proxy = lattice_config_get_string(config, "matrix.proxy");
	if (!matrix_http_set_proxy(http, (proxy != NULL && *proxy != '\0') ? proxy : NULL, &local))
	{
		/* the URI is the user's, not a secret, but keep the error generic */
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "matrix.proxy is not a usable proxy address (http://, https:// or socks5://host:port); "
		                    "lattice will not connect without it");
		return FALSE;
	}
	matrix_http_set_timeout(http, (guint)CLAMP(lattice_config_get_int(config, "matrix.request_timeout"), 5, 600));
	return TRUE;
}

/*
 * lattice_account_manager_get_secret_prompt_internal:
 *
 * The frontend's prompt (for user-interactive auth), or NULL.
 */
LatticeSecretPrompt *
lattice_account_manager_get_secret_prompt_internal(
	LatticeAccountManager *self
){
	return self->prompt;
}

/**
 * lattice_account_manager_set_secret_prompt:
 * @self: a #LatticeAccountManager
 * @prompt: (nullable): asks for the passphrase
 *   (`security.secret_backend: passphrase`)
 *
 * Set by the frontend before lattice_account_manager_unlock_async().
 */
void
lattice_account_manager_set_secret_prompt(
	LatticeAccountManager *self,
	LatticeSecretPrompt   *prompt
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	g_set_object(&self->prompt, prompt);
}

/**
 * lattice_account_manager_set_system_key:
 * @self: a #LatticeAccountManager
 * @key: (nullable): a key the operating system keeps
 *
 * With @key the passphrase store is opened by the system (the fingerprint
 * on Android) instead of by typing:
 *
 *  - a new store gets a random passphrase, which only @key can open; when
 *    the user declines, the #LatticeSecretPrompt asks for one to choose;
 *  - a store with a typed passphrase asks for it once more, and @key opens
 *    it from then on.  The passphrase keeps working.
 *
 * Set by the frontend before lattice_account_manager_unlock_async().
 */
void
lattice_account_manager_set_system_key(
	LatticeAccountManager *self,
	LatticeSystemKey      *key
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	g_set_object(&self->system_key, key);
}

/**
 * lattice_account_manager_get_system_key_opens:
 * @self: a #LatticeAccountManager
 *
 * Known once the store was looked at (an unlock was tried).
 *
 * Returns: whether the system's key opens the passphrase store
 */
gboolean
lattice_account_manager_get_system_key_opens(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), FALSE);
	return self->system_key != NULL && self->sealed != NULL;
}

/**
 * lattice_account_manager_get_passphrase_known:
 * @self: a #LatticeAccountManager
 *
 * Returns: %FALSE when the store's passphrase is one lattice made up for
 *   the system's key, so that asking the user for it makes no sense
 */
gboolean
lattice_account_manager_get_passphrase_known(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), TRUE);
	return !(lattice_account_manager_get_system_key_opens(self) && self->sealed_only);
}

/**
 * lattice_account_manager_use_memory_secrets:
 * @self: a #LatticeAccountManager
 *
 * Keeps tokens and keys in memory only (matrix-glib's in-memory secret
 * store): nothing survives the process.  For tests and ephemeral
 * sessions; call before anything is unlocked.
 */
void
lattice_account_manager_use_memory_secrets(
	LatticeAccountManager *self
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	self->memory_secrets = TRUE;
	g_clear_object(&self->secrets);
	self->secrets = MATRIX_SECRET_STORE(matrix_secret_store_memory_new());
}

/**
 * lattice_account_manager_get_secret_store:
 * @self: a #LatticeAccountManager
 *
 * The secret store accounts use, once unlocked.  It is a
 * `MatrixSecretStore` from matrix-glib; only code that uses matrix-glib
 * itself (tests) has a reason to look at it.
 *
 * Returns: (transfer none) (nullable): the secret store
 */
GObject *
lattice_account_manager_get_secret_store(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return (GObject *)self->secrets;
}

/**
 * lattice_account_manager_set_secret_store:
 * @self: a #LatticeAccountManager
 * @store: a `MatrixSecretStore` from matrix-glib (for an embedder that
 *   keeps its own, or tests sharing one between managers)
 * @error: return location for a #GError
 *
 * Uses @store instead of the one `security.secret_backend` names.  Call
 * before anything is unlocked or loaded.
 *
 * Returns: %FALSE (%LATTICE_ERROR_INVALID) when @store is not a secret
 *   store
 */
gboolean
lattice_account_manager_set_secret_store(
	LatticeAccountManager  *self,
	GObject                *store,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), FALSE);
	if (store == NULL || !MATRIX_IS_SECRET_STORE(store))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a MatrixSecretStore");
		return FALSE;
	}
	g_set_object(&self->secrets, MATRIX_SECRET_STORE(store));
	return TRUE;
}

MatrixSecretStore *
lattice_account_manager_get_secret_store_internal(
	LatticeAccountManager *self
){
	return self->secrets;
}

/*
 * lattice_secret_backend_is_passphrase_internal:
 *
 * Whether the secret store `security.secret_backend` names is the
 * start-up passphrase.  macOS has no Secret Service for libsecret to
 * reach (no session bus, no keyring daemon), so there the default
 * `libsecret` means `passphrase` as well: signing in works without a
 * change to the config, and nothing is ever kept outside an encrypted
 * store.  Android and Windows have none either.  Every reader of the option goes
 * through this.
 */
gboolean
lattice_secret_backend_is_passphrase_internal(
	LatticeConfig *config
){
#if defined(__APPLE__) || defined(__ANDROID__) || defined(G_OS_WIN32)
	return config != NULL;
#else
	g_autofree gchar *backend = NULL;

	if (config == NULL)
		return FALSE;
	backend = lattice_config_get_string(config, "security.secret_backend");
	return g_strcmp0(backend, "passphrase") == 0;
#endif
}

/*
 * lattice_account_manager_open_secret_store_internal:
 *
 * The secret store, opened now when that needs nothing from the user:
 * the keyring backend (libsecret; a locked keyring prompts on first use
 * through its own agent).  The passphrase backend stays closed until
 * lattice_account_manager_unlock_async() asked for the passphrase, so
 * this returns NULL for it.  Sign-in and QR login call this, so a first
 * sign-in works whether or not the frontend unlocked first.
 */
MatrixSecretStore *
lattice_account_manager_open_secret_store_internal(
	LatticeAccountManager *self
){
	if (self->secrets != NULL)
		return self->secrets;
	if (lattice_secret_backend_is_passphrase_internal(self->config))
	{
		/* the daemon has it open; it answers for plugins' and AI's keys */
		if (self->daemon == NULL)
			return NULL;
		self->secrets = MATRIX_SECRET_STORE(lattice_remote_secrets_new_internal(self->daemon));
		return self->secrets;
	}
	self->secrets = MATRIX_SECRET_STORE(matrix_secret_store_libsecret_new());
	return self->secrets;
}

/* The app lock is closed: notifications carry no sender, room or text. */
void
lattice_account_manager_set_content_locked_internal(
	LatticeAccountManager *self,
	gboolean               locked
){
	self->content_locked = locked;
	if (self->daemon != NULL)
		lattice_daemon_client_set_locked_internal(self->daemon, locked);
}

gboolean
lattice_account_manager_get_content_locked_internal(
	LatticeAccountManager *self
){
	return self->content_locked;
}

/* The start-up passphrase's app-lock verifier, or NULL (another backend,
 * not entered yet, still being derived). */
const gchar *
lattice_account_manager_get_passphrase_verifier_internal(
	LatticeAccountManager *self
){
	return self->passphrase_verifier;
}

/* `<data dir>/accounts/<first 32 hex digits of sha256(user id)>`. */
gchar *
lattice_account_hash_user_id(
	const gchar *user_id
){
	g_autofree gchar *full = NULL;

	full = g_compute_checksum_for_string(G_CHECKSUM_SHA256, user_id != NULL ? user_id : "", -1);
	return g_strndup(full, 32);
}

gchar *
lattice_account_manager_account_dir_internal(
	LatticeAccountManager *self,
	const gchar           *user_id
){
	g_autofree gchar *hash = lattice_account_hash_user_id(user_id);

	return g_build_filename(self->data_dir, "accounts", hash, NULL);
}

/* ── unlocking the secret store ──────────────────────────────────────── */

static gchar *
secrets_dir(
	LatticeAccountManager *self
){
	return g_build_filename(self->data_dir, "secrets", NULL);
}

/* Whether the passphrase store in @dir holds anything yet (reads the disk). */
static gboolean
passphrase_store_exists(
	const gchar *dir
){
	g_autoptr(GDir) handle = NULL;
	const gchar *name;

	handle = g_dir_open(dir, 0, NULL);
	if (handle == NULL)
		return FALSE;
	while ((name = g_dir_read_name(handle)) != NULL)
		if (g_str_has_suffix(name, ".secret"))
			return TRUE;
	return FALSE;
}

/* ── the start-up passphrase's verifier (for the app lock) ───────────── */

static void
verifier_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	gchar *verifier;

	verifier = lattice_app_lock_hash_secret(task_data, NULL);
	if (verifier == NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "no verifier");
	else
		g_task_return_pointer(task, verifier, g_free);
}

static void
on_verifier(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccountManager *self;
	gchar *verifier;

	self = LATTICE_ACCOUNT_MANAGER(source);
	verifier = g_task_propagate_pointer(G_TASK(result), NULL);
	if (verifier != NULL)
	{
		g_free(self->passphrase_verifier);
		self->passphrase_verifier = verifier;
		g_signal_emit(self, gate_signal, 0, "known");
	}
}

/* In a client of the daemon: what the daemon checks the passphrase with.
 * @given: this client's user just entered it. */
void
lattice_account_manager_take_verifier_internal(
	LatticeAccountManager *self,
	const gchar           *verifier,
	gboolean               given
){
	if (verifier == NULL)
		return;
	g_free(self->passphrase_verifier);
	self->passphrase_verifier = g_strdup(verifier);
	g_signal_emit(self, gate_signal, 0, "known");
	if (given)
		g_signal_emit(self, gate_signal, 0, "open");
}

/*
 * remember_passphrase:
 *
 * The passphrase opened the store: derive its app-lock verifier (a
 * salted PBKDF2 hash, in a worker thread, kept in memory only) and wipe
 * the copy.  @accepted FALSE only wipes it.
 */
static void
remember_passphrase(
	LatticeAccountManager *self,
	gboolean               accepted
){
	GTask *task;
	gchar *passphrase;

	passphrase = g_steal_pointer(&self->pending_passphrase);
	if (passphrase == NULL)
		return;
	if (!accepted)
	{
		lattice_secret_free(passphrase);
		return;
	}
	task = g_task_new(self, NULL, on_verifier, NULL);
	g_task_set_task_data(task, passphrase, (GDestroyNotify)lattice_secret_free);
	g_task_run_in_thread(task, verifier_thread);
	g_object_unref(task);
}

/* ── is it the right passphrase? ─────────────────────────────────────── */

/*
 * The passphrase store knows a wrong passphrase only when it reads a
 * secret.  So it has one for that: CHECK_ACCOUNT / CHECK_NAME, a word
 * encrypted like the others, made once the passphrase is known to be right
 * (a new store, or it opened a listed account's key).  Every passphrase
 * is tried on it, also when no account is listed.
 *
 * A store from before that has none until then.  Without a listed account
 * there is nothing to try a passphrase on, so it is asked for twice.
 */
#define CHECK_ACCOUNT "lattice"
#define CHECK_NAME    "lattice.passphrase-check"

/* what is in the store's folder (store_exists_thread()) */
typedef enum
{
	STORE_NEW,        /* nothing */
	STORE_UNCHECKED,  /* secrets, but not the one to check with */
	STORE_CHECKED
} StoreState;

static void
on_check_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error))
		g_warning("the passphrase's check could not be stored: %s", error->message);
}

/* ── the system's key ────────────────────────────────────────────────── */

/*
 * The passphrase, sealed with the LatticeSystemKey, is SEALED_FILE beside
 * the secrets it opens.  What the unlock task remembers on the way:
 *
 *   "lattice-seal"    seal the passphrase once it is accepted
 *   "lattice-opened"  the passphrase came from the system's key
 */
#define SEALED_FILE "system-key"
/* random bytes of a passphrase nobody types */
#define MADE_PASSPHRASE_LEN (32)

static void ask_passphrase(LatticeAccountManager *self, GTask *task, StoreState state);
static void passphrase_given(GTask *task, gchar *passphrase);

static gchar *
sealed_path(
	LatticeAccountManager *self
){
	return g_build_filename(self->data_dir, "secrets", SEALED_FILE, NULL);
}

/* A passphrase on its way into SEALED_FILE. */
typedef struct
{
	LatticeAccountManager *self;
	GTask                 *task;        /* the unlock that waits for it, or NULL */
	gchar                 *passphrase;  /* for @task; wiped */
	GBytes                *sealed;
	gboolean               only;
} Sealing;

static void
sealing_free(
	Sealing *sealing
){
	lattice_secret_free(sealing->passphrase);
	g_clear_pointer(&sealing->sealed, g_bytes_unref);
	g_clear_object(&sealing->task);
	g_object_unref(sealing->self);
	g_free(sealing);
}

/* It is on disk, or it is not and never will be (@error). */
static void
sealing_done(
	Sealing *sealing,
	GError  *error
){
	LatticeAccountManager *self = sealing->self;
	GTask *task = g_steal_pointer(&sealing->task);

	if (error == NULL)
	{
		g_clear_pointer(&self->sealed, g_bytes_unref);
		self->sealed = g_bytes_ref(sealing->sealed);
		self->sealed_only = sealing->only;
	}
	else
		g_message("the system's key does not open lattice: %s", error->message);
	if (task != NULL && error == NULL)
		passphrase_given(task, g_steal_pointer(&sealing->passphrase));
	else if (task != NULL)
		/* declined, or it does not work here: the user chooses one */
		ask_passphrase(self, task, STORE_NEW);
	sealing_free(sealing);
}

static void
on_sealed_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)lattice_file_write_finish(result, &error);
	sealing_done(user_data, error);
}

static void
on_sealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Sealing *sealing = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) text = NULL;
	g_autofree gchar *path = NULL;

	sealing->sealed = lattice_system_key_seal_finish(LATTICE_SYSTEM_KEY(source), result, &error);
	if (sealing->sealed == NULL)
	{
		sealing_done(sealing, error);
		return;
	}
	path = sealed_path(sealing->self);
	text = lattice_system_key_file_new_internal(sealing->sealed, sealing->only);
	lattice_file_write_async(path, text, 0600, NULL, on_sealed_written, sealing);
}

/*
 * seal_passphrase:
 *
 * With @task (transfer full) the unlock goes on once the sealed passphrase
 * is on disk: nothing may be encrypted with a made-up one before that.
 */
static void
seal_passphrase(
	LatticeAccountManager *self,
	GTask                 *task,
	const gchar           *passphrase,
	gboolean               only
){
	Sealing *sealing = g_new0(Sealing, 1);

	sealing->self = g_object_ref(self);
	sealing->task = task;
	sealing->passphrase = task != NULL ? g_strdup(passphrase) : NULL;
	sealing->only = only;
	lattice_system_key_seal_async(self->system_key, passphrase, NULL, on_sealed, sealing);
}

/* A new store: a passphrase nobody has to know. */
static void
make_passphrase(
	LatticeAccountManager *self,
	GTask                 *task
){
	guint8 random[MADE_PASSPHRASE_LEN];
	g_autoptr(GError) error = NULL;
	gchar *passphrase;

	if (!matrix_secure_random(random, sizeof random, &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	passphrase = g_base64_encode(random, sizeof random);
	matrix_secure_wipe(random, sizeof random);
	seal_passphrase(self, task, passphrase, TRUE);
	lattice_secret_free(passphrase);
}

/* The system's key did not give the passphrase: the user types it, or
 * (nobody knows it) the unlock fails with @error (transfer full). */
static void
system_key_failed(
	GTask  *task,
	GError *error
){
	LatticeAccountManager *self = g_task_get_source_object(task);
	StoreState state = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(task), "lattice-store"));

	if (self->sealed_only)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	/* typed, and sealed anew: not after the user said no */
	if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_message("the system's key did not open lattice: %s", error->message);
		g_object_set_data(G_OBJECT(task), "lattice-seal", GINT_TO_POINTER(TRUE));
	}
	g_error_free(error);
	ask_passphrase(self, task, state);
}

static void
on_system_key_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	GError *error = NULL;
	gboolean outdated = FALSE;
	gchar *passphrase;

	passphrase = lattice_system_key_open_finish(LATTICE_SYSTEM_KEY(source), result, &outdated, &error);
	if (passphrase == NULL)
	{
		system_key_failed(task, error);
		return;
	}
	g_object_set_data(G_OBJECT(task), "lattice-opened", GINT_TO_POINTER(TRUE));
	if (outdated)
		g_object_set_data(G_OBJECT(task), "lattice-seal", GINT_TO_POINTER(TRUE));
	passphrase_given(task, passphrase);
}

static void
on_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	gchar *passphrase;

	passphrase = lattice_system_key_open_finish(LATTICE_SYSTEM_KEY(source), result, NULL, &error);
	if (passphrase == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, passphrase, (GDestroyNotify)lattice_secret_free);
}

/* The passphrase once more, for the app lock to check: the system asks for
 * the user. */
void
lattice_account_manager_reveal_async_internal(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);

	if (!lattice_account_manager_get_system_key_opens(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the system's key does not open lattice");
		g_object_unref(task);
		return;
	}
	lattice_system_key_open_for_user_async(self->system_key, self->sealed, cancellable, on_revealed, task);
}

gchar *
lattice_account_manager_reveal_finish_internal(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* secrets/ and accounts/ of @data (the data folder) into a new folder. */
static void
start_over_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	static const gchar * const names[] = { "secrets", "accounts" };
	g_autofree gchar *name = g_strdup_printf("unreadable-%" G_GINT64_FORMAT, g_get_real_time() / G_USEC_PER_SEC);
	g_autofree gchar *aside = g_build_filename(data, name, NULL);
	guint i;

	(void)source;
	(void)cancellable;
	if (g_mkdir_with_parents(aside, 0700) != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "%s could not be made", aside);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *from = g_build_filename(data, names[i], NULL);
		g_autofree gchar *to = g_build_filename(aside, names[i], NULL);

		if (g_file_test(from, G_FILE_TEST_EXISTS) && g_rename(from, to) != 0)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "%s could not be moved", from);
			return;
		}
	}
	g_task_return_boolean(task, TRUE);
}

static void
on_started_over(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccountManager *self = LATTICE_ACCOUNT_MANAGER(source);
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		g_task_return_error(task, error);
		return;
	}
	g_clear_pointer(&self->sealed, g_bytes_unref);
	self->sealed_only = FALSE;
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_account_manager_start_over_async:
 * @self: a #LatticeAccountManager
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_manager_start_over_finish()
 * @user_data: data for @callback
 *
 * After the system's key was lost (lattice_account_manager_unlock_finish()
 * failed with %LATTICE_ERROR_NOT_FOUND; Android destroys it with the
 * screen lock): the secrets and stores nobody can decrypt any more move
 * into a folder `unreadable-<time>`, and the next unlock makes a new store.
 * The accounts stay listed, signed out.  Refused with
 * %LATTICE_ERROR_CONFLICT while the store is open.
 */
void
lattice_account_manager_start_over_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) move = NULL;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_manager_start_over_async);
	if (self->secrets != NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "the secret store is open");
		g_object_unref(task);
		return;
	}
	move = g_task_new(self, cancellable, on_started_over, task);
	g_task_set_task_data(move, g_strdup(self->data_dir), g_free);
	lattice_io_run_in_thread(move, start_over_thread);
}

/**
 * lattice_account_manager_start_over_finish:
 * @self: a #LatticeAccountManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when nothing unreadable is in the way any more
 */
gboolean
lattice_account_manager_start_over_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* The passphrase is right, or as good as: the store is open. */
static void
passphrase_accepted(
	GTask    *task,
	gboolean  make_check
){
	LatticeAccountManager *self = g_task_get_source_object(task);

	if (make_check)
	{
		g_autoptr(GBytes) word = g_bytes_new_static("lattice", strlen("lattice"));

		matrix_secret_store_store_async(self->secrets, CHECK_ACCOUNT, CHECK_NAME, word, NULL, on_check_stored,
		                                NULL);
	}
	/* in its own time: the store is open already */
	if (self->system_key != NULL && self->pending_passphrase != NULL &&
	    g_object_get_data(G_OBJECT(task), "lattice-seal") != NULL)
		seal_passphrase(self, NULL, self->pending_passphrase, self->sealed_only);
	remember_passphrase(self, TRUE);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void on_passphrase_checked(GObject *source, GAsyncResult *result, gpointer user_data);

/* Tries the passphrase on the next listed account's key; with none left it
 * is taken as it is, and no check is made from it. */
static void
check_next_account(
	GTask *task
){
	LatticeAccountManager *self = g_task_get_source_object(task);
	guint i = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(task), "lattice-account"));

	for (; i < g_list_model_get_n_items(G_LIST_MODEL(self->accounts)); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		if (lattice_account_get_user_id(account) == NULL)
			continue;
		g_object_set_data(G_OBJECT(task), "lattice-account", GUINT_TO_POINTER(i + 1));
		matrix_secret_store_lookup_async(self->secrets, lattice_account_get_user_id(account),
		                                 LATTICE_SECRET_STORE_KEY, g_task_get_cancellable(task),
		                                 on_passphrase_checked, task);
		return;
	}
	passphrase_accepted(task, FALSE);
}

static void
on_passphrase_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccountManager *self;
	g_autoptr(GBytes) value = NULL;
	g_autoptr(GError) error = NULL;
	gboolean on_check;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	on_check = g_object_get_data(G_OBJECT(task), "lattice-account") == NULL;
	value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	if (error != NULL)
	{
		/* a wrong passphrase: forget the store, the user may try again */
		g_clear_object(&self->secrets);
		remember_passphrase(self, FALSE);
		if (g_object_get_data(G_OBJECT(task), "lattice-opened") != NULL)
		{
			/* the system's key opened a passphrase of another store */
			g_object_set_data(G_OBJECT(task), "lattice-opened", NULL);
			system_key_failed(task, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
			                                            "the system's key does not fit"));
			return;
		}
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "wrong passphrase");
		g_object_unref(task);
		return;
	}
	if (value == NULL)
		check_next_account(task);
	else
		passphrase_accepted(task, !on_check);
}

static void
on_passphrase(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	gchar *passphrase;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	passphrase = lattice_secret_prompt_ask_passphrase_finish(LATTICE_SECRET_PROMPT(source), result, &error);
	if (passphrase == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	passphrase_given(task, passphrase);
}

/* @passphrase (transfer full), typed or from the system's key: tried on
 * the store. */
static void
passphrase_given(
	GTask *task,
	gchar *passphrase
){
	LatticeAccountManager *self = g_task_get_source_object(task);
	g_autofree gchar *dir = secrets_dir(self);
	MatrixSecretStorePassphrase *store;
	GError *error = NULL;

	store = matrix_secret_store_passphrase_new(dir, passphrase, &error);
	/* kept (wiped later) until the store accepted it: the app lock's verifier */
	lattice_secret_free(self->pending_passphrase);
	self->pending_passphrase = passphrase;
	if (store == NULL)
	{
		remember_passphrase(self, FALSE);
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	g_clear_object(&self->secrets);
	self->secrets = MATRIX_SECRET_STORE(store);

	/* nothing is encrypted with another one yet */
	if (GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(task), "lattice-store")) == STORE_NEW)
	{
		passphrase_accepted(task, TRUE);
		return;
	}
	/* a wrong passphrase shows on the first read of an existing secret */
	matrix_secret_store_lookup_async(self->secrets, CHECK_ACCOUNT, CHECK_NAME, g_task_get_cancellable(task),
	                                 on_passphrase_checked, task);
}

/* What is in the store's folder. */
typedef struct
{
	StoreState  state;
	GBytes     *sealed;
	gboolean    only;
} StoreLook;

static void
store_look_free(
	gpointer data
){
	StoreLook *look = data;

	g_clear_pointer(&look->sealed, g_bytes_unref);
	g_free(look);
}

static void
store_exists_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	StoreLook *look = g_new0(StoreLook, 1);
	g_autofree gchar *sealed = g_build_filename(data, SEALED_FILE, NULL);

	look->state = STORE_NEW;
	(void)source;
	(void)cancellable;
	if (passphrase_store_exists(data))
	{
		/* only for the name of its file: no passphrase is needed */
		g_autoptr(MatrixSecretStorePassphrase) names = matrix_secret_store_passphrase_new(data, "-", NULL);
		g_autofree gchar *check = names != NULL
			? matrix_secret_store_passphrase_get_path(names, CHECK_ACCOUNT, CHECK_NAME) : NULL;

		look->state = check != NULL && g_file_test(check, G_FILE_TEST_EXISTS) ? STORE_CHECKED : STORE_UNCHECKED;
		look->sealed = lattice_system_key_file_read_internal(sealed, &look->only);
	}
	g_task_return_pointer(task, look, store_look_free);
}

static void
on_store_looked_at(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccountManager *self = LATTICE_ACCOUNT_MANAGER(source);
	GTask *task = G_TASK(user_data);
	GError *error = NULL;
	StoreLook *look = g_task_propagate_pointer(G_TASK(result), &error);
	StoreState state;

	/* cancelled */
	if (look == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	state = look->state;
	g_object_set_data(G_OBJECT(task), "lattice-store", GUINT_TO_POINTER((guint)state));
	g_clear_pointer(&self->sealed, g_bytes_unref);
	self->sealed = g_steal_pointer(&look->sealed);
	self->sealed_only = self->sealed != NULL && look->only;
	store_look_free(look);
	if (self->system_key == NULL)
		ask_passphrase(self, task, state);
	else if (state == STORE_NEW)
		make_passphrase(self, task);
	/* with the app lock on the start is an unlocking too: not without the
	 * user, though the key might open by itself */
	else if (self->sealed != NULL && lattice_config_get_boolean(self->config, "security.app_lock"))
		lattice_system_key_open_for_user_async(self->system_key, self->sealed, g_task_get_cancellable(task),
		                                       on_system_key_opened, task);
	else if (self->sealed != NULL)
		lattice_system_key_open_async(self->system_key, self->sealed, g_task_get_cancellable(task),
		                              on_system_key_opened, task);
	else
	{
		/* typed until now: once more, then the system's key has it */
		g_object_set_data(G_OBJECT(task), "lattice-seal", GINT_TO_POINTER(TRUE));
		ask_passphrase(self, task, state);
	}
}

/**
 * lattice_account_manager_unlock_async:
 * @self: a #LatticeAccountManager
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_manager_unlock_finish()
 * @user_data: data for @callback
 *
 * Opens the secret store `security.secret_backend` names: the keyring
 * (nothing is asked; a locked keyring prompts on first use), or the
 * passphrase store (the LatticeSecretPrompt asks; a wrong passphrase
 * fails with %LATTICE_ERROR_DENIED and may be retried).  With a
 * #LatticeSystemKey that has the passphrase, the system asks instead; when
 * nobody could type it either (see
 * lattice_account_manager_get_passphrase_known()) this fails with
 * %G_IO_ERROR_CANCELLED for a closed prompt and with
 * %LATTICE_ERROR_NOT_FOUND for a lost key
 * (lattice_account_manager_start_over_async()).  Does nothing when already
 * unlocked.
 */
void
lattice_account_manager_unlock_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_manager_unlock_async);
	/* the daemon has the secrets, and asks when it needs them opened */
	if (self->daemon != NULL)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->secrets != NULL)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (!lattice_secret_backend_is_passphrase_internal(self->config))
	{
		lattice_account_manager_open_secret_store_internal(self);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->prompt == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the passphrase secret store needs a frontend that can ask for it");
		g_object_unref(task);
		return;
	}
	/* whether the store exists yet is asked of the disk off the main loop */
	{
		g_autoptr(GTask) look = g_task_new(self, cancellable, on_store_looked_at, task);

		g_task_set_task_data(look, secrets_dir(self), g_free);
		lattice_io_run_in_thread(look, store_exists_thread);
	}
}

static void
ask_passphrase(
	LatticeAccountManager *self,
	GTask                 *task,
	StoreState             state
){
	GCancellable *cancellable = g_task_get_cancellable(task);
	gboolean create = state == STORE_NEW;
	/* nothing here can tell a mistyped one: ask twice */
	gboolean twice = create ||
		(state == STORE_UNCHECKED && g_list_model_get_n_items(G_LIST_MODEL(self->accounts)) == 0);

	const gchar *why = "Your sign-in tokens and keys are encrypted with it.";

	if (create)
		why = "lattice encrypts your sign-in tokens and keys with it. It cannot be recovered.";
	else if (g_object_get_data(G_OBJECT(task), "lattice-seal") != NULL)
#if defined(__APPLE__)
		why = "Type the passphrase you chose for lattice, not your account's password. This device remembers it "
		      "after that.";
#else
		why = "Type the passphrase you chose for lattice, not your account's password. After that the fingerprint "
		      "or the screen lock of this device unlocks lattice.";
#endif
	lattice_secret_prompt_ask_passphrase_async(self->prompt, create ? "Choose a passphrase" : "Unlock lattice", why,
	                                           twice, cancellable, on_passphrase, task);
}

/**
 * lattice_account_manager_unlock_finish:
 * @self: a #LatticeAccountManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the secret store is open
 */
gboolean
lattice_account_manager_unlock_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── the account list file ───────────────────────────────────────────── */

static void yaml_quote(GString *out, const gchar *text);
static const gchar *mapping_scalar(YamlMapping *mapping, const gchar *key);

/* ── OAuth 2.0 client registrations (oidc-clients.yaml) ──────────────── */

/* The file: issuer -> client id of lattice's dynamic registration there. */
#define OIDC_CLIENTS_FILE "oidc-clients.yaml"
#define OIDC_CLIENTS_MAX  (32)
#define OIDC_CLIENTS_MAX_FILE (64 * 1024)

static gboolean
oidc_value_ok(
	const gchar *text,
	gsize        max
){
	gsize i;

	if (text == NULL || *text == '\0' || strlen(text) > max)
		return FALSE;
	for (i = 0; text[i] != '\0'; i++)
		if (!g_ascii_isgraph(text[i]))
			return FALSE;
	return TRUE;
}

/*
 * parse_oidc_clients:
 *
 * The registrations in @text (the file; NULL when there is none) into
 * self->oidc_clients.  The file is untrusted input: size-capped, UTF-8,
 * entries checked, at most OIDC_CLIENTS_MAX kept; a broken file is
 * ignored (lattice registers again).
 */
static void
parse_oidc_clients(
	LatticeAccountManager *self,
	const gchar           *text,
	gsize                  len
){
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlNode *node;
	YamlSequence *list;
	guint i;

	if (text == NULL || len > OIDC_CLIENTS_MAX_FILE || memchr(text, '\0', len) != NULL ||
	    !g_utf8_validate(text, len, NULL))
		return;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)len, NULL))
		return;
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return;
	node = yaml_mapping_get_member(yaml_node_get_mapping(root), "clients");
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return;
	list = yaml_node_get_sequence(node);
	for (i = 0; i < yaml_sequence_get_length(list) && g_hash_table_size(self->oidc_clients) < OIDC_CLIENTS_MAX; i++)
	{
		YamlNode *entry = yaml_sequence_get_element(list, i);
		const gchar *issuer;
		const gchar *client_id;

		if (entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
			continue;
		issuer = mapping_scalar(yaml_node_get_mapping(entry), "issuer");
		client_id = mapping_scalar(yaml_node_get_mapping(entry), "client_id");
		if (oidc_value_ok(issuer, 1024) && oidc_value_ok(client_id, 256) &&
		    !g_hash_table_contains(self->oidc_clients, issuer))
			g_hash_table_replace(self->oidc_clients, g_strdup(issuer), g_strdup(client_id));
	}
}

/* the registrations as known so far (no disk access) */
static GHashTable *
oidc_clients(
	LatticeAccountManager *self
){
	if (self->oidc_clients == NULL)
		self->oidc_clients = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return self->oidc_clients;
}

static void
read_oidc_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	gchar *text = NULL;
	gsize len = 0;

	(void)source;
	(void)cancellable;
	if (!g_file_get_contents(data, &text, &len, NULL))
	{
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	g_task_return_pointer(task, g_bytes_new_take(text, len), (GDestroyNotify)g_bytes_unref);
}

static void
on_oidc_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccountManager *self = LATTICE_ACCOUNT_MANAGER(source);
	g_autoptr(GTask) task = user_data;
	g_autoptr(GBytes) bytes = NULL;

	bytes = g_task_propagate_pointer(G_TASK(result), NULL);
	if (!self->oidc_read)
	{
		gsize len = 0;
		const gchar *text = bytes != NULL ? g_bytes_get_data(bytes, &len) : NULL;

		/* what this session learned meanwhile stays; the file fills in */
		(void)oidc_clients(self);
		parse_oidc_clients(self, text, len);
		self->oidc_read = TRUE;
	}
	g_task_return_boolean(task, TRUE);
}

/*
 * lattice_account_manager_load_oidc_clients_async_internal:
 *
 * Reads oidc-clients.yaml on lattice's I/O thread (once); @callback runs
 * when lattice_account_manager_get_oidc_client_internal() knows them.
 */
void
lattice_account_manager_load_oidc_clients_async_internal(
	LatticeAccountManager *self,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) read = NULL;

	task = g_task_new(self, NULL, callback, user_data);
	if (self->oidc_read)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	read = g_task_new(self, NULL, on_oidc_read, g_object_ref(task));
	g_task_set_task_data(read, g_build_filename(self->data_dir, OIDC_CLIENTS_FILE, NULL), g_free);
	lattice_io_run_in_thread(read, read_oidc_thread);
}

/*
 * lattice_account_manager_get_oidc_client_internal:
 *
 * The client id lattice registered with @issuer before, or NULL.
 */
const gchar *
lattice_account_manager_get_oidc_client_internal(
	LatticeAccountManager *self,
	const gchar           *issuer
){
	if (issuer == NULL)
		return NULL;
	return g_hash_table_lookup(oidc_clients(self), issuer);
}

static void
on_oidc_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	if (!lattice_file_write_finish(result, &error))
		g_message("could not save the OAuth 2.0 client registration: %s", error->message);
}

/*
 * lattice_account_manager_remember_oidc_client_internal:
 *
 * Keeps @client_id for @issuer (NULL forgets it) in oidc-clients.yaml:
 * atomic, 0600, in the 0700 data directory.  A public client has no
 * secret: the issuer and the client id are all there is.
 */
void
lattice_account_manager_remember_oidc_client_internal(
	LatticeAccountManager *self,
	const gchar           *issuer,
	const gchar           *client_id
){
	GHashTable *clients;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	g_autoptr(GString) out = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GBytes) bytes = NULL;

	if (!oidc_value_ok(issuer, 1024) || (client_id != NULL && !oidc_value_ok(client_id, 256)))
		return;
	clients = oidc_clients(self);
	if (g_strcmp0(g_hash_table_lookup(clients, issuer), client_id) == 0)
		return;
	if (client_id == NULL)
		g_hash_table_remove(clients, issuer);
	else if (g_hash_table_size(clients) < OIDC_CLIENTS_MAX || g_hash_table_contains(clients, issuer))
		g_hash_table_replace(clients, g_strdup(issuer), g_strdup(client_id));
	out = g_string_new("# lattice: OAuth 2.0 client registrations (public clients, nothing secret)\nclients:\n");
	g_hash_table_iter_init(&iter, clients);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		g_string_append(out, "  - issuer: ");
		yaml_quote(out, key);
		g_string_append(out, "\n    client_id: ");
		yaml_quote(out, value);
		g_string_append_c(out, '\n');
	}
	/* written on the I/O thread (after the read, which was queued first);
	 * before the file was read it would lose entries, so it waits */
	if (!self->oidc_read)
		return;
	path = g_build_filename(self->data_dir, OIDC_CLIENTS_FILE, NULL);
	bytes = g_bytes_new(out->str, out->len);
	lattice_file_write_async(path, bytes, 0600, NULL, on_oidc_written, NULL);
}

static gchar *
accounts_path(
	LatticeAccountManager *self
){
	return g_build_filename(self->data_dir, LATTICE_ACCOUNTS_FILE, NULL);
}

/* A double-quoted YAML scalar (the values are ids and URLs; escape anyway). */
static void
yaml_quote(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	g_string_append_c(out, '"');
	for (p = text; *p != '\0'; p++)
	{
		guchar c = (guchar)*p;

		if (c == '\\' || c == '"')
			g_string_append_printf(out, "\\%c", c);
		else if (c < 0x20 || c == 0x7f)
			g_string_append_printf(out, "\\x%02x", c);
		else
			g_string_append_c(out, (gchar)c);
	}
	g_string_append_c(out, '"');
}

/**
 * lattice_account_manager_save:
 * @self: a #LatticeAccountManager
 * @error: return location for a #GError
 *
 * Writes accounts.yaml: each signed-in account's user id and homeserver,
 * and the active one.  Atomic, mode 0600, directory 0700.  It holds no
 * secret.  This blocks on the disk (tests, tools); the manager itself
 * saves on lattice's I/O thread after every change.
 *
 * Returns: %TRUE when written
 */
/* accounts.yaml's text: the signed-in accounts and the active one */
static GString *
serialize_list(
	LatticeAccountManager *self
){
	GString *out;
	guint i;
	guint n;
	guint written;

	out = g_string_new("# lattice accounts: user ids and homeservers only.\n"
	                   "# Tokens and keys live in the secret store (security.secret_backend), never here.\n");
	if (self->active != NULL && lattice_account_get_user_id(self->active) != NULL)
	{
		g_string_append(out, "active: ");
		yaml_quote(out, lattice_account_get_user_id(self->active));
		g_string_append_c(out, '\n');
	}
	g_string_append(out, "accounts:\n");
	n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	written = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		if (lattice_account_get_user_id(account) == NULL)
			continue;
		g_string_append(out, "  - user_id: ");
		yaml_quote(out, lattice_account_get_user_id(account));
		g_string_append(out, "\n    homeserver: ");
		yaml_quote(out, lattice_account_get_homeserver(account));
		g_string_append_c(out, '\n');
		written++;
	}
	if (written == 0)
		g_string_append(out, "  []\n");
	return out;
}

/*
 * write_list:
 *
 * Any thread.  Writes @text as the account list.  A file that could not be
 * read, or had entries that were not taken, is renamed first: it may be the
 * only record of accounts whose data is still here.  When that fails
 * nothing is written, and the next save tries again.
 */
static gboolean
write_list(
	LatticeAccountManager  *self,
	const gchar            *path,
	const gchar            *text,
	gsize                   len,
	GError                **error
){
	if (g_atomic_int_get(&self->list_damaged))
	{
		g_autofree gchar *aside = g_strdup_printf("%s.damaged-%" G_GINT64_FORMAT, path,
		                                          g_get_real_time() / G_USEC_PER_SEC);

		if (g_rename(path, aside) == 0)
			g_message("accounts: what was in %s is kept in %s", path, aside);
		else if (errno != ENOENT)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
			            "%s could not be read and not be put aside (%s); the list is not saved", path,
			            g_strerror(errno));
			return FALSE;
		}
		g_atomic_int_set(&self->list_damaged, FALSE);
	}
	return lattice_file_write_atomic(path, text, (gssize)len, 0600, error);
}

gboolean
lattice_account_manager_save(
	LatticeAccountManager  *self,
	GError                **error
){
	g_autoptr(GString) out = NULL;
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), FALSE);
	if (self->daemon != NULL)
		return TRUE;
	out = serialize_list(self);
	path = accounts_path(self);
	if (g_mkdir_with_parents(self->data_dir, 0700) != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "could not create %s", self->data_dir);
		return FALSE;
	}
	return write_list(self, path, out->str, out->len, error);
}

/* the I/O thread */
static void
save_list_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autofree gchar *path = accounts_path(source);
	const gchar *text;
	gsize len;
	GError *error = NULL;

	(void)cancellable;
	text = g_bytes_get_data(data, &len);
	if (write_list(source, path, text, len, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/* Saves, logging (not failing) on error: the list is a convenience. */
static void
on_list_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_warning("accounts: %s", error->message);
}

/* Saves on lattice's I/O thread, logging (not failing) on error: the
 * list is a convenience.  Saves stay in order there. */
static void
save_quietly(
	LatticeAccountManager *self
){
	g_autoptr(GString) out = NULL;
	g_autoptr(GTask) task = NULL;

	/* the list is the daemon's */
	if (self->daemon != NULL)
		return;
	if (self->loading)
		return;
	out = serialize_list(self);
	task = g_task_new(self, NULL, on_list_saved, NULL);
	g_task_set_task_data(task, g_bytes_new(out->str, out->len), (GDestroyNotify)g_bytes_unref);
	lattice_io_run_in_thread(task, save_list_thread);
}

static const gchar *
mapping_scalar(
	YamlMapping *mapping,
	const gchar *key
){
	YamlNode *node;

	node = yaml_mapping_get_member(mapping, key);
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

/*
 * parse_list:
 *
 * Parses accounts.yaml into new (signed-out) accounts.  Entries with an
 * invalid user id or a homeserver URL the transport policy refuses are
 * skipped with a warning; a damaged file is an error and is left alone.
 * Either is remembered: the next save puts the file aside first.
 */
static gboolean
parse_list(
	LatticeAccountManager  *self,
	const gchar            *path,
	const gchar            *text,
	gsize                   len,
	gchar                 **active,
	GError                **error
){
	g_autoptr(GError) local = NULL;
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlNode *node;
	YamlSequence *list;
	guint i;
	guint n;

	if (text == NULL)
		return TRUE;
	if (len > ACCOUNTS_MAX_FILE || memchr(text, '\0', len) != NULL || !g_utf8_validate(text, len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is too large or not UTF-8 text", path);
		return FALSE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is not valid YAML", path);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_atomic_int_set(&self->list_damaged, TRUE);
		return TRUE;
	}
	if (active != NULL)
		*active = g_strdup(mapping_scalar(yaml_node_get_mapping(root), "active"));
	node = yaml_mapping_get_member(yaml_node_get_mapping(root), "accounts");
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return TRUE;
	list = yaml_node_get_sequence(node);
	n = MIN(yaml_sequence_get_length(list), LATTICE_ACCOUNTS_MAX);
	if (n < yaml_sequence_get_length(list))
		g_atomic_int_set(&self->list_damaged, TRUE);
	for (i = 0; i < n; i++)
	{
		YamlNode *entry;
		const gchar *user_id;
		const gchar *homeserver;
		g_autoptr(LatticeAccount) account = NULL;

		entry = yaml_sequence_get_element(list, i);
		if (entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
		{
			g_atomic_int_set(&self->list_damaged, TRUE);
			continue;
		}
		user_id = mapping_scalar(yaml_node_get_mapping(entry), "user_id");
		homeserver = mapping_scalar(yaml_node_get_mapping(entry), "homeserver");
		if (user_id == NULL || !matrix_id_is_valid_user_id(user_id) || homeserver == NULL ||
		    !matrix_http_check_url(homeserver, TRUE, NULL))
		{
			g_warning("accounts: skipping an invalid entry in %s", path);
			g_atomic_int_set(&self->list_damaged, TRUE);
			continue;
		}
		if (lattice_account_manager_lookup(self, user_id) != NULL)
			continue;
		account = lattice_account_new_internal(self, homeserver, user_id);
		g_list_store_append(self->accounts, account);
	}
	return TRUE;
}

/* the file's text (NULL when there is none): the I/O thread */
static void
read_list_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	gchar *text = NULL;
	gsize len = 0;
	GError *error = NULL;
	GBytes *bytes;

	(void)source;
	(void)cancellable;
	if (!g_file_test(data, G_FILE_TEST_EXISTS))
	{
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	if (!g_file_get_contents(data, &text, &len, &error))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot read %s: %s", (const gchar *)data,
		                        error->message);
		g_error_free(error);
		return;
	}
	bytes = g_bytes_new_take(text, len);
	g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
}

/* ── loading ─────────────────────────────────────────────────────────── */

typedef struct
{
	guint  pending;
	gchar *active;
} LoadData;

static void
load_data_free(
	gpointer data
){
	LoadData *load;

	load = data;
	g_free(load->active);
	g_free(load);
}

static void
load_step_done(
	GTask *task
){
	LatticeAccountManager *self;
	LoadData *load;

	self = g_task_get_source_object(task);
	load = g_task_get_task_data(task);
	if (--load->pending > 0)
		return;
	self->loading = FALSE;
	if (load->active == NULL || !lattice_account_manager_set_active(self, load->active, NULL))
	{
		if (self->active == NULL && g_list_model_get_n_items(G_LIST_MODEL(self->accounts)) > 0)
		{
			g_autoptr(LatticeAccount) first = g_list_model_get_item(G_LIST_MODEL(self->accounts), 0);

			lattice_account_manager_set_active(self, lattice_account_get_user_id(first), NULL);
		}
	}
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_account_restored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_account_restore_finish(LATTICE_ACCOUNT(source), result, &error))
		g_message("account not restored: %s", error->message);
	load_step_done(G_TASK(user_data));
}

static void
on_account_opened_offline(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_account_open_offline_finish_internal(LATTICE_ACCOUNT(source), result, &error))
		g_message("account not opened: %s", error->message);
	load_step_done(G_TASK(user_data));
}

static void
on_load_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccountManager *self;
	LoadData *load;
	GError *error;
	guint i;
	guint n;

	task = G_TASK(user_data);
	self = LATTICE_ACCOUNT_MANAGER(source);
	load = g_task_get_task_data(task);
	error = NULL;
	if (!lattice_account_manager_unlock_finish(self, result, &error))
	{
		self->loading = FALSE;
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	load->pending = 1;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		if (lattice_account_get_signed_in(account))
			continue;
		load->pending++;
		if (self->offline)
			lattice_account_open_offline_async_internal(account, g_task_get_cancellable(task),
			                                            on_account_opened_offline, task);
		else
			lattice_account_restore_async(account, g_task_get_cancellable(task), on_account_restored, task);
	}
	load_step_done(task);
}

/**
 * lattice_account_manager_set_offline:
 * @self: a #LatticeAccountManager
 * @offline: whether lattice_account_manager_load_async() opens accounts
 *   read-only
 *
 * Offline, loading opens each account's store and room lists without
 * signing in: no sync, no network (`lattice --query` reads the search
 * index this way while the app may be running elsewhere).
 */
void
lattice_account_manager_set_offline(
	LatticeAccountManager *self,
	gboolean               offline
){
	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	self->offline = offline != FALSE;
}

/* accounts.yaml is in: parsed here, then the secret store is unlocked */
static void
on_list_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeAccountManager *self = LATTICE_ACCOUNT_MANAGER(source);
	GTask *task = user_data;
	LoadData *load = g_task_get_task_data(task);
	g_autoptr(GBytes) bytes = NULL;
	const gchar *path = g_task_get_task_data(G_TASK(result));
	GError *error = NULL;

	bytes = g_task_propagate_pointer(G_TASK(result), &error);
	if (error == NULL)
	{
		gsize len = 0;
		const gchar *text = bytes != NULL ? g_bytes_get_data(bytes, &len) : NULL;

		(void)parse_list(self, path, text, len, &load->active, &error);
	}
	if (error != NULL)
	{
		/* whatever it was, the file's accounts are not in the list */
		g_atomic_int_set(&self->list_damaged, TRUE);
		self->loading = FALSE;
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->accounts)) == 0)
	{
		/* nothing to restore: no need to touch the keyring yet */
		self->loading = FALSE;
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	lattice_account_manager_unlock_async(self, g_task_get_cancellable(task), on_load_unlocked, task);
}

/**
 * lattice_account_manager_load_async:
 * @self: a #LatticeAccountManager
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_manager_load_finish()
 * @user_data: data for @callback
 *
 * Reads accounts.yaml, unlocks the secret store and restores every
 * account (each starts syncing; one that cannot be restored stays listed,
 * signed out, with its error).  Fails only when the list is unreadable or
 * the secret store stays locked.
 */
void
lattice_account_manager_load_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	LoadData *load;
	GError *error;

	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_manager_load_async);
	if (self->daemon != NULL)
	{
		lattice_daemon_client_load_async_internal(self->daemon, task);
		return;
	}
	load = g_new0(LoadData, 1);
	g_task_set_task_data(task, load, load_data_free);
	(void)error;
	self->loading = TRUE;
	/* accounts.yaml is read on lattice's I/O thread */
	{
		g_autoptr(GTask) read = g_task_new(self, cancellable, on_list_read, task);

		g_task_set_task_data(read, accounts_path(self), g_free);
		lattice_io_run_in_thread(read, read_list_thread);
	}
}

/**
 * lattice_account_manager_load_finish:
 * @self: a #LatticeAccountManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the list was read and the store unlocked
 */
gboolean
lattice_account_manager_load_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── probing a homeserver ────────────────────────────────────────────── */

typedef struct
{
	gchar       *server_name;
	gchar       *base_url;
	MatrixHttp  *http;
	gchar      **flows;
	GListModel  *idps;
	MatrixLoginOidc *oidc;
} ProbeData;

static void
probe_data_free(
	gpointer data
){
	ProbeData *probe;

	probe = data;
	g_free(probe->server_name);
	g_free(probe->base_url);
	g_clear_object(&probe->http);
	g_strfreev(probe->flows);
	g_clear_object(&probe->idps);
	g_clear_object(&probe->oidc);
	g_free(probe);
}

static void
probe_complete(
	GTask    *task,
	gboolean  oidc
){
	ProbeData *probe;
	LatticeHomeserver *server;

	probe = g_task_get_task_data(task);
	server = lattice_homeserver_new_internal(probe->base_url, probe->server_name,
	                                         (const gchar * const *)probe->flows, oidc,
	                                         oidc ? matrix_login_oidc_get_account_management_uri(probe->oidc) : NULL,
	                                         probe->idps);
	/* sign in with QR (MSC4108) needs the device authorization grant */
	lattice_homeserver_set_qr_login_internal(server,
	                                         oidc && matrix_login_oidc_supports_device_authorization(probe->oidc));
	g_task_return_pointer(task, server, g_object_unref);
	g_object_unref(task);
}

static void
on_probe_oidc(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	/* no metadata (or none usable with PKCE S256): no OIDC button */
	probe_complete(G_TASK(user_data),
	               matrix_login_oidc_discover_finish(MATRIX_LOGIN_OIDC(source), result, &error));
}

static void
probe_oidc(
	GTask *task
){
	ProbeData *probe;

	probe = g_task_get_task_data(task);
	probe->oidc = matrix_login_oidc_new("http://127.0.0.1/", "lattice", "https://gitlab.com/zachpodbielniak/lattice");
	matrix_login_oidc_discover_async(probe->oidc, probe->http, g_task_get_cancellable(task), on_probe_oidc, task);
}

/*
 * on_probe_flows:
 *
 * GET /login through matrix-glib: the flow types and, for m.login.sso,
 * the identity providers (validated by matrix-glib, then by lattice's own
 * rules for what reaches a button).
 */
static void
on_probe_flows(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	ProbeData *probe;
	g_autoptr(GListModel) idps = NULL;
	GError *error;

	(void)source;
	task = G_TASK(user_data);
	probe = g_task_get_task_data(task);
	error = NULL;
	idps = matrix_login_flows_fetch_finish(result, &probe->flows, &error);
	if (idps == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (probe->flows == NULL)
		probe->flows = g_new0(gchar *, 1);
	probe->idps = lattice_identity_providers_from_matrix_internal(idps);
	probe_oidc(task);
}

/* The base URL is known: check it speaks Matrix, then read its flows. */
static void
probe_base_url(
	GTask *task
){
	LatticeAccountManager *self;
	ProbeData *probe;
	GError *error;

	self = g_task_get_source_object(task);
	probe = g_task_get_task_data(task);
	error = NULL;
	probe->http = matrix_http_new(probe->base_url,
	                              lattice_config_get_boolean(self->config, "matrix.allow_insecure_loopback"), &error);
	if (probe->http != NULL && !lattice_transport_configure_internal(probe->http, self->config, &error))
		g_clear_object(&probe->http);
	if (probe->http == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_login_flows_fetch_async(probe->http, g_task_get_cancellable(task), on_probe_flows, task);
}

static void
on_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	ProbeData *probe;
	g_autoptr(MatrixServerInfo) info = NULL;
	GError *error;

	(void)source;
	task = G_TASK(user_data);
	probe = g_task_get_task_data(task);
	error = NULL;
	info = matrix_discovery_resolve_finish(result, &error);
	if (info == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	probe->base_url = g_strdup(matrix_server_info_get_base_url(info));
	probe_base_url(task);
}

/**
 * lattice_account_manager_probe_async:
 * @self: a #LatticeAccountManager
 * @server: a server name (`example.org`), a user id
 *   (`@alice:example.org`) or a base URL (`https://matrix.example.org`)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_manager_probe_finish()
 * @user_data: data for @callback
 *
 * What the login screen needs to know: the homeserver behind @server
 * (`.well-known` discovery for names, validated against the transport
 * policy) and the ways it offers to sign in.  Plain `http://` is accepted
 * only for loopback hosts with `matrix.allow_insecure_loopback`.
 */
void
lattice_account_manager_probe_async(
	LatticeAccountManager *self,
	const gchar           *server,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	GTask *task;
	ProbeData *probe;
	g_autofree gchar *trimmed = NULL;
	g_autoptr(MatrixHttp) settings = NULL;
	gboolean insecure;
	GError *error;

	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_manager_probe_async);
	probe = g_new0(ProbeData, 1);
	g_task_set_task_data(task, probe, probe_data_free);
	error = NULL;

	trimmed = g_strstrip(g_strdup(server != NULL ? server : ""));
	if (*trimmed == '\0' || strlen(trimmed) > 1024 || !g_utf8_validate(trimmed, -1, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "enter a homeserver");
		g_object_unref(task);
		return;
	}
	insecure = lattice_config_get_boolean(self->config, "matrix.allow_insecure_loopback");
	probe->server_name = g_strdup(trimmed);
	if (g_str_has_prefix(trimmed, "https://") || g_str_has_prefix(trimmed, "http://"))
	{
		gsize len;

		if (!matrix_http_check_url(trimmed, insecure, &error))
		{
			g_task_return_error(task, error);
			g_object_unref(task);
			return;
		}
		probe->base_url = g_strdup(trimmed);
		len = strlen(probe->base_url);
		while (len > 0 && probe->base_url[len - 1] == '/')
			probe->base_url[--len] = '\0';
		probe_base_url(task);
		return;
	}
	/* discovery goes through the same proxy and timeout as everything else */
	settings = matrix_http_new("https://localhost", FALSE, NULL);
	if (settings == NULL || !lattice_transport_configure_internal(settings, self->config, &error))
	{
		g_task_return_error(task, error != NULL ? error
		                    : g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "no transport"));
		g_object_unref(task);
		return;
	}
	matrix_discovery_resolve_with_http_async(trimmed, insecure, settings, cancellable, on_discovered, task);
}

/**
 * lattice_account_manager_probe_finish:
 * @self: a #LatticeAccountManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the homeserver and its login flows
 */
LatticeHomeserver *
lattice_account_manager_probe_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── the list ────────────────────────────────────────────────────────── */

/**
 * lattice_account_manager_new_account:
 * @self: a #LatticeAccountManager
 * @homeserver: the base URL (from lattice_homeserver_get_base_url())
 * @error: return location for a #GError
 *
 * An account to sign in with (lattice_account_login_password_async() and
 * friends).  It joins the list only once signed in.
 *
 * Returns: (transfer full) (nullable): the new account
 */
LatticeAccount *
lattice_account_manager_new_account(
	LatticeAccountManager  *self,
	const gchar            *homeserver,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	if (homeserver == NULL ||
	    !matrix_http_check_url(homeserver, lattice_config_get_boolean(self->config, "matrix.allow_insecure_loopback"),
	                           error))
	{
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no homeserver");
		return NULL;
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->accounts)) >= LATTICE_ACCOUNTS_MAX)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "too many accounts");
		return NULL;
	}
	if (self->drafts != NULL)
		lattice_draft_store_remember_internal(self->drafts);
	return lattice_account_new_internal(self, homeserver, NULL);
}

void
lattice_account_manager_set_drafts_internal(
	LatticeAccountManager *self,
	LatticeDraftStore     *drafts
){
	g_set_object(&self->drafts, drafts);
}

/*
 * lattice_account_manager_forget_drafts_internal:
 *
 * The drafts file is one for all accounts.  The account's own drafts go.
 * One from before drafts named their account (0.61 and older) goes with a
 * room that no other listed account is in; one of a room nobody here is in
 * any more cannot be told apart from another account's, unless there is no
 * other account.
 */
void
lattice_account_manager_forget_drafts_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account,
	const gchar * const   *rooms
){
	g_autoptr(LatticeDraftStore) drafts = NULL;
	g_autoptr(GPtrArray) gone = g_ptr_array_new();
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	guint others = 0;
	guint i;
	guint k;

	for (k = 0; rooms != NULL && rooms[k] != NULL; k++)
		g_ptr_array_add(gone, (gpointer)rooms[k]);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) other = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);
		LatticeRoomListModel *list;

		if (other == account || g_strcmp0(lattice_account_get_user_id(other), lattice_account_get_user_id(account)) == 0)
			continue;
		others++;
		list = lattice_account_get_rooms(other);
		for (k = gone->len; list != NULL && k > 0; k--)
			if (lattice_room_list_model_lookup(list, gone->pdata[k - 1]) != NULL)
				g_ptr_array_remove_index_fast(gone, k - 1);
	}
	g_ptr_array_add(gone, NULL);
	/* a program that has not read the drafts still has the file */
	drafts = self->drafts != NULL ? g_object_ref(self->drafts) : lattice_draft_store_new(NULL);
	lattice_draft_store_forget_internal(drafts, lattice_account_get_user_id(account), (const gchar * const *)gone->pdata, others == 0);
}

/* A sign-in finished: list the account, make it active, save. */
void
lattice_account_manager_account_signed_in_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account
){
	LatticeAccount *previous;
	guint position;

	/* a signed-out entry for the same user (an expired session) gives
	 * way to the account that just signed in, in the same place */
	previous = lattice_account_manager_lookup(self, lattice_account_get_user_id(account));
	if (previous != NULL && previous != account && g_list_store_find(self->accounts, previous, &position))
	{
		g_list_store_splice(self->accounts, position, 1, (gpointer *)&account, 1);
	}
	else if (!g_list_store_find(self->accounts, account, &position))
		g_list_store_append(self->accounts, account);
	g_set_object(&self->active, account);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
	save_quietly(self);
}

/* A sign-out finished: unlist the account, pick another active, save. */
void
lattice_account_manager_account_signed_out_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account
){
	guint position;
	g_autoptr(LatticeAccount) keep = g_object_ref(account);

	if (g_list_store_find(self->accounts, account, &position))
		g_list_store_remove(self->accounts, position);
	if (self->active == account)
	{
		g_clear_object(&self->active);
		if (g_list_model_get_n_items(G_LIST_MODEL(self->accounts)) > 0)
			self->active = g_list_model_get_item(G_LIST_MODEL(self->accounts), 0);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
	}
	save_quietly(self);
}

/**
 * lattice_account_manager_get_accounts:
 * @self: a #LatticeAccountManager
 *
 * Returns: (transfer none): a #GListModel of #LatticeAccount
 */
GListModel *
lattice_account_manager_get_accounts(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return G_LIST_MODEL(self->accounts);
}

/**
 * lattice_account_manager_lookup:
 * @self: a #LatticeAccountManager
 * @user_id: a user id
 *
 * Returns: (transfer none) (nullable): the listed account with @user_id
 */
LatticeAccount *
lattice_account_manager_lookup(
	LatticeAccountManager *self,
	const gchar           *user_id
){
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	if (user_id == NULL)
		return NULL;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		if (g_strcmp0(lattice_account_get_user_id(account), user_id) == 0)
			return account;   /* the store keeps a reference */
	}
	return NULL;
}

/**
 * lattice_account_manager_get_active:
 * @self: a #LatticeAccountManager
 *
 * Returns: (transfer none) (nullable): the active account
 */
LatticeAccount *
lattice_account_manager_get_active(
	LatticeAccountManager *self
){
	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	return self->active;
}

/**
 * lattice_account_manager_set_active:
 * @self: a #LatticeAccountManager
 * @user_id: a listed account
 * @error: return location for a #GError
 *
 * Switches the account the frontends show, and remembers it.
 *
 * Returns: %TRUE if @user_id is listed
 */
gboolean
lattice_account_manager_set_active(
	LatticeAccountManager  *self,
	const gchar            *user_id,
	GError                **error
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), FALSE);
	account = lattice_account_manager_lookup(self, user_id);
	if (account == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such account");
		return FALSE;
	}
	if (self->active != account)
	{
		g_set_object(&self->active, account);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
		if (lattice_account_get_remote_internal(account) != NULL)
			lattice_remote_account_tell(lattice_account_get_remote_internal(account), "account.activate", NULL);
		else
			save_quietly(self);
	}
	return TRUE;
}

/**
 * lattice_account_manager_find_room_account:
 * @self: a #LatticeAccountManager
 * @room_id: a room id
 *
 * The account that has @room_id: the active one first, then the others
 * in list order.
 *
 * Returns: (transfer none) (nullable): the account
 */
LatticeAccount *
lattice_account_manager_find_room_account(
	LatticeAccountManager *self,
	const gchar           *room_id
){
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self), NULL);
	if (room_id == NULL)
		return NULL;
	if (self->active != NULL && lattice_account_get_room(self->active, room_id) != NULL)
		return self->active;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		if (lattice_account_get_room(account, room_id) != NULL)
			return account;
	}
	return NULL;
}

/**
 * lattice_account_manager_stop_all:
 * @self: a #LatticeAccountManager
 *
 * Stops every account's sync loop (at exit).
 */
void
lattice_account_manager_stop_all(
	LatticeAccountManager *self
){
	guint i;
	guint n;

	g_return_if_fail(LATTICE_IS_ACCOUNT_MANAGER(self));
	n = g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		lattice_account_stop_sync(account);
	}
}

/* ── the daemon's accounts (src/ipc/) ────────────────────────────────── */

void
lattice_account_manager_set_daemon_client_internal(
	LatticeAccountManager *self,
	LatticeDaemonClient   *client
){
	g_set_object(&self->daemon, client);
	if (client != NULL)
		g_signal_emit(self, gate_signal, 0, "close");
	/* the app lock may be closed from the start */
	if (client != NULL)
		lattice_daemon_client_set_locked_internal(client, self->content_locked);
}

LatticeDaemonClient *
lattice_account_manager_get_daemon_client_internal(
	LatticeAccountManager *self
){
	return self->daemon;
}

void
lattice_account_manager_apply_accounts_internal(
	LatticeAccountManager *self,
	JsonArray             *accounts,
	const gchar           *active
){
	g_autoptr(GPtrArray) wanted = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeAccount *show;
	gboolean same;
	guint i;

	for (i = 0; i < MIN(json_array_get_length(accounts), LATTICE_ACCOUNTS_MAX); i++)
	{
		JsonNode *node = json_array_get_element(accounts, i);
		JsonObject *state = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *user_id = lattice_ipc_get_string(state, "user_id");
		LatticeAccount *account;

		if (user_id == NULL)
			continue;
		account = lattice_account_manager_lookup(self, user_id);
		if (account == NULL && self->drafts != NULL)
			lattice_draft_store_remember_internal(self->drafts);
		account = account != NULL ? g_object_ref(account)
			: lattice_account_new_internal(self, lattice_ipc_get_string(state, "homeserver"), user_id);
		lattice_account_set_remote_internal(account, self->daemon);
		lattice_account_apply_state_internal(account, state);
		g_ptr_array_add(wanted, account);
	}
	same = wanted->len == g_list_model_get_n_items(G_LIST_MODEL(self->accounts));
	for (i = 0; same && i < wanted->len; i++)
	{
		g_autoptr(GObject) at = g_list_model_get_item(G_LIST_MODEL(self->accounts), i);

		same = at == wanted->pdata[i];
	}
	if (!same)
		g_list_store_splice(self->accounts, 0, g_list_model_get_n_items(G_LIST_MODEL(self->accounts)), wanted->pdata,
		                    wanted->len);
	/* the one on screen stays; another only when there is none, or it went */
	show = self->active != NULL ? lattice_account_manager_lookup(self, lattice_account_get_user_id(self->active)) : NULL;
	if (show == NULL)
		show = lattice_account_manager_lookup(self, active);
	if (show == NULL && wanted->len > 0)
		show = wanted->pdata[0];
	if (show != self->active)
	{
		g_set_object(&self->active, show);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE]);
	}
}

/**
 * lattice_account_manager_wait_closed:
 * @timeout_ms: how long to wait at most, in milliseconds
 *
 * Waits until the stores of accounts that are gone have written what was
 * queued and are closed (their own threads do that).  The last thing
 * main() does, once the #LatticeApp is freed: a program that ends earlier
 * loses those writes, and newer SQLCipher crashes in its exit handler.
 *
 * Returns: %TRUE when they are closed, %FALSE when the time was up
 */
gboolean
lattice_account_manager_wait_closed(
	guint timeout_ms
){
	return matrix_store_sql_wait_all_closed(timeout_ms);
}
