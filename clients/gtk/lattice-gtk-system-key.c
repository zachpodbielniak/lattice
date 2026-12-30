/* lattice-gtk-system-key.c - the fingerprint on Android, and what to do
 * when nothing opened lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Android has no keyring, so lattice's tokens and keys are in its
 * passphrase store.  The passphrase is one nobody types: a key in the
 * Android Keystore seals it, and Android asks for the fingerprint or the
 * screen lock before it uses that key (libredroid-device-key.h).  When it
 * is used is decided in liblattice (LatticeSystemKey,
 * lattice-account-manager.c); here are the calls, and the dialog that
 * offers another try, or a new start when Android destroyed the key.
 *
 * iOS has the same with its Keychain and Face ID, shared with the web
 * frontend (clients/ios/lattice-ios-key.m).
 *
 * Elsewhere lattice_gtk_system_key_new() returns NULL and nothing changes.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_GTK_IOS
#include "../ios/lattice-ios.h"
#endif

#ifdef __ANDROID__

#include <string.h>
#include <libredroid-device-key.h>

/* the key's name in the Keystore: never changes, or sealed files are lost */
#define KEY_ALIAS "lattice.passphrase"
/* how long the window may take to come to the front before Android is asked
 * anyway (its prompt needs an app in front) */
#define ACTIVE_TIMEOUT_MS (5000)

#define LATTICE_TYPE_GTK_SYSTEM_KEY (lattice_gtk_system_key_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkSystemKey, lattice_gtk_system_key, LATTICE, GTK_SYSTEM_KEY, GObject)

struct _LatticeGtkSystemKey
{
	GObject    parent_instance;
	GtkWidget *window;  /* weak */
};

static void lattice_gtk_system_key_iface_init(LatticeSystemKeyInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkSystemKey, lattice_gtk_system_key, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SYSTEM_KEY, lattice_gtk_system_key_iface_init))

/* One question to Android, waiting for the window. */
typedef struct
{
	GtkWindow *window;    /* ref */
	GObject   *surface;   /* ref: its state tells when Android gives the focus */
	GBytes    *input;     /* the passphrase or the sealed one */
	gboolean   seal;
	gboolean   outdated;  /* the answer's */
	gulong     active_id;
	guint      timeout_id;
} Ask;

static void
ask_free(
	gpointer data
){
	Ask *ask = data;

	if (ask->active_id != 0)
		g_signal_handler_disconnect(ask->surface, ask->active_id);
	g_clear_object(&ask->surface);
	g_clear_handle_id(&ask->timeout_id, g_source_remove);
	g_clear_pointer(&ask->input, g_bytes_unref);
	g_object_unref(ask->window);
	g_free(ask);
}

static void
on_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Ask *ask = g_task_get_task_data(task);
	GError *error = NULL;
	GBytes *bytes;

	bytes = libredroid_device_key_finish(GTK_WINDOW(source), result, &ask->outdated, &error);
	if (bytes != NULL)
	{
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
		return;
	}
	/* liblattice knows a lost key by its own error */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s", error->message);
		g_error_free(error);
		return;
	}
	g_task_return_error(task, error);
}

static void
ask_now(
	GTask *task
){
	Ask *ask = g_task_get_task_data(task);

	if (ask->active_id != 0)
	{
		g_signal_handler_disconnect(ask->surface, ask->active_id);
		ask->active_id = 0;
	}
	g_clear_handle_id(&ask->timeout_id, g_source_remove);
	if (ask->seal)
		libredroid_device_key_seal_async(ask->window, KEY_ALIAS, "Unlock lattice without a password",
		                                 ask->input, NULL, on_answered, task);
	else
		libredroid_device_key_open_async(ask->window, KEY_ALIAS, "Unlock lattice", ask->input, NULL,
		                                 on_answered, task);
}

static void
on_surface_state(
	GObject    *surface,
	GParamSpec *pspec,
	gpointer    user_data
){
	Ask *ask = g_task_get_task_data(user_data);

	(void)surface;
	(void)pspec;
	if (lattice_gtk_window_in_front(GTK_WIDGET(ask->window)))
		ask_now(user_data);
}

static gboolean
on_active_timeout(
	gpointer user_data
){
	GTask *task = user_data;

	((Ask *)g_task_get_task_data(task))->timeout_id = 0;
	ask_now(task);
	return G_SOURCE_REMOVE;
}

/* Asks Android once the window is in front: at start-up it is not yet.
 * GTK's own "is-active" would wait for the first touch. */
static void
ask_start(
	LatticeSystemKey    *key,
	GBytes              *input,
	gboolean             seal,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeGtkSystemKey *self = LATTICE_GTK_SYSTEM_KEY(key);
	GTask *task = g_task_new(key, cancellable, callback, user_data);
	Ask *ask;

	if (self->window == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the window is gone");
		g_object_unref(task);
		return;
	}
	ask = g_new0(Ask, 1);
	ask->window = g_object_ref(GTK_WINDOW(self->window));
	ask->input = g_bytes_ref(input);
	ask->seal = seal;
	g_task_set_task_data(task, ask, ask_free);
	if (lattice_gtk_window_in_front(self->window))
	{
		ask_now(task);
		return;
	}
	if (gtk_native_get_surface(GTK_NATIVE(ask->window)) != NULL)
	{
		ask->surface = g_object_ref(G_OBJECT(gtk_native_get_surface(GTK_NATIVE(ask->window))));
		ask->active_id = g_signal_connect(ask->surface, "notify::state", G_CALLBACK(on_surface_state), task);
	}
	ask->timeout_id = g_timeout_add(ACTIVE_TIMEOUT_MS, on_active_timeout, task);
}

static void
key_seal_async(
	LatticeSystemKey    *key,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	gchar *copy = g_strdup(secret);
	/* its own copy, wiped with the last reference */
	g_autoptr(GBytes) input = g_bytes_new_with_free_func(copy, strlen(copy), (GDestroyNotify)lattice_secret_free,
	                                                     copy);

	ask_start(key, input, TRUE, cancellable, callback, user_data);
}

static GBytes *
key_seal_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	GError           **error
){
	(void)key;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
key_open_async(
	LatticeSystemKey    *key,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ask_start(key, sealed, FALSE, cancellable, callback, user_data);
}

static gchar *
key_open_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	gboolean          *outdated,
	GError           **error
){
	g_autoptr(GBytes) secret = g_task_propagate_pointer(G_TASK(result), error);

	(void)key;
	if (secret == NULL)
		return NULL;
	*outdated = ((Ask *)g_task_get_task_data(G_TASK(result)))->outdated;
	return g_strndup(g_bytes_get_data(secret, NULL), g_bytes_get_size(secret));
}

static void
lattice_gtk_system_key_iface_init(
	LatticeSystemKeyInterface *iface
){
	iface->seal_async = key_seal_async;
	iface->seal_finish = key_seal_finish;
	iface->open_async = key_open_async;
	iface->open_finish = key_open_finish;
}

static void
lattice_gtk_system_key_dispose(
	GObject *object
){
	g_clear_weak_pointer(&LATTICE_GTK_SYSTEM_KEY(object)->window);
	G_OBJECT_CLASS(lattice_gtk_system_key_parent_class)->dispose(object);
}

static void
lattice_gtk_system_key_class_init(
	LatticeGtkSystemKeyClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_system_key_dispose;
}

static void
lattice_gtk_system_key_init(
	LatticeGtkSystemKey *self
){
	(void)self;
}

#endif /* __ANDROID__ */

#ifdef LATTICE_GTK_IOS
/* The app left the screen: its rooms do not wait there for anybody. */
static void
on_left(
	LatticeIosKey *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->window != NULL && !self->closing && !self->accounts_loading && lattice_ios_key_get_asks(key) &&
	    lattice_account_manager_get_secret_store(lattice_app_get_accounts(self->app)) != NULL)
		lattice_app_lock_lock(lattice_app_get_app_lock(self->app), NULL);
}

/* It is back: iOS asks at once, without a touch on the button. */
static void
on_returned(
	LatticeIosKey *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->window != NULL && !self->closing && lattice_ios_key_get_asks(key))
		lattice_gtk_lock_ask_system(self);
}
#endif

/**
 * lattice_gtk_system_key_new:
 * @self: the backend, with its window
 *
 * Returns: (transfer full) (nullable): the key of this system, or %NULL
 *   where there is none
 */
LatticeSystemKey *
lattice_gtk_system_key_new(
	LatticeGtkBackend *self
){
#ifdef __ANDROID__
	LatticeGtkSystemKey *key = g_object_new(LATTICE_TYPE_GTK_SYSTEM_KEY, NULL);

	g_set_weak_pointer(&key->window, self->window);
	return LATTICE_SYSTEM_KEY(key);
#elif defined(LATTICE_GTK_IOS)
	LatticeIosKey *key = lattice_ios_key_new();

	g_signal_connect_object(key, "left", G_CALLBACK(on_left), self, 0);
	g_signal_connect_object(key, "returned", G_CALLBACK(on_returned), self, 0);
	return LATTICE_SYSTEM_KEY(key);
#else
	(void)self;
	return NULL;
#endif
}

/* ── nothing opened lattice ──────────────────────────────────────────── */

static void
on_started_over(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (self->window == NULL || self->closing)
		return;
	if (!lattice_account_manager_start_over_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	self->sign_in_again = TRUE;
	lattice_gtk_accounts_load(self);
}

static void
on_locked_out_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self = user_data;
	const GError *error = g_object_get_data(G_OBJECT(dialog), "lattice-error");

	if (self->window == NULL || self->closing)
		return;
	if (g_strcmp0(response, "unlock") == 0)
		lattice_gtk_accounts_load(self);
	else if (g_strcmp0(response, "reset") == 0)
		lattice_account_manager_start_over_async(lattice_app_get_accounts(self->app), NULL, on_started_over,
		                                         self);
	else
	{
		/* there is nothing behind it to go back to: lattice makes way,
		 * and asks again when it is opened */
		gtk_window_minimize(GTK_WINDOW(self->window));
		lattice_gtk_locked_out_show(self, error);
	}
}

/**
 * lattice_gtk_locked_out_show:
 * @self: the backend
 * @error: why the secret store is still closed
 *
 * "lattice is locked": another try, or, after Android destroyed the key
 * (%LATTICE_ERROR_NOT_FOUND), signing in again.  When there is a key that
 * does not open lattice's (%G_IO_ERROR_INVALID_DATA: damaged, or sealed with
 * a key that is gone), both: nothing can tell whether it ever opens.
 */
void
lattice_gtk_locked_out_show(
	LatticeGtkBackend *self,
	const GError      *error
){
	gboolean gone = g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	gboolean damaged = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
	AdwDialog *dialog;

	if (gone)
	{
		dialog = adw_alert_dialog_new("Sign in again",
		                              "Your phone deleted the key to lattice's data. It does that when the screen "
		                              "lock is turned off.\n\nSign in with your Matrix account. Your recovery key, or "
		                              "another device, brings back your encrypted messages.");
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "close", "Not now", "reset", "Sign in again",
		                               NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "reset", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "reset");
	}
	else
	{
		dialog = adw_alert_dialog_new("lattice is locked",
		                              g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)
		                              ? "Unlock it with " LATTICE_GTK_PHONE_KEY "."
		                              : damaged
		                              ? "Your phone's key does not open lattice's data. If it still does not after "
		                                "another try, sign in again with your Matrix account. Your recovery key, or "
		                                "another device, brings back your encrypted messages."
		                              : error->message);
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "close", "Not now", NULL);
		if (damaged)
			adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "reset", "Sign in again");
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "unlock", "Unlock");
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "unlock", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "unlock");
	}
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "close");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-error", g_error_copy(error), (GDestroyNotify)g_error_free);
	/* it shows nothing of a room: the app lock leaves it up */
	g_object_set_data(G_OBJECT(dialog), "lattice-lock-exempt", GINT_TO_POINTER(TRUE));
	g_signal_connect(dialog, "response", G_CALLBACK(on_locked_out_response), self);
	adw_dialog_present(dialog, self->window);
}
