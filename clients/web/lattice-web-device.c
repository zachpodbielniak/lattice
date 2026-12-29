/* lattice-web-device.c - opening lattice with the device's own key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On iOS the Keychain has the passphrase of the secret store
 * (LatticeWebDeviceKey, lattice-web-device-key.m), so lattice opens
 * without a question, or after Face ID when the user asked for that.  Then
 * the app lock closes, too, each time the app leaves the screen.  When it
 * is used is decided in liblattice (LatticeSystemKey); here are the calls
 * and the routes of the gate and of Security & Privacy.
 *
 * Elsewhere lattice_web_device_key_new() returns NULL, and nothing changes;
 * nor is there a notification (lattice-web-notify.m).
 */

#include "lattice-web-private.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#if !(defined(__APPLE__) && TARGET_OS_IPHONE)

void
lattice_web_notify_prepare(void)
{
}

void
lattice_web_notify_show(
	const gchar *id,
	const gchar *title,
	const gchar *body
){
	(void)id;
	(void)title;
	(void)body;
}

void
lattice_web_notify_remove(
	const gchar *id
){
	(void)id;
}

LatticeWebDeviceKey *
lattice_web_device_key_new(void)
{
	return NULL;
}

gboolean
lattice_web_device_key_get_asks(
	LatticeWebDeviceKey *self
){
	(void)self;
	return FALSE;
}

const gchar *
lattice_web_device_key_get_method(
	LatticeWebDeviceKey *self
){
	(void)self;
	return "";
}

void
lattice_web_device_key_set_asks_async(
	LatticeWebDeviceKey *self,
	gboolean             asks,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	(void)asks;
	g_task_report_new_error(self, callback, user_data, lattice_web_device_key_set_asks_async,
	                        LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this system keeps no key for lattice");
}

gboolean
lattice_web_device_key_set_asks_finish(
	LatticeWebDeviceKey  *self,
	GAsyncResult         *result,
	GError              **error
){
	(void)self;
	return g_task_propagate_boolean(G_TASK(result), error);
}

#endif

static void
redraw(
	LatticeWebBackend *self
){
	self->rooms_dirty = TRUE;
	self->security_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* ── the app lock ────────────────────────────────────────────────────── */

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	self->unlock_busy = FALSE;
	g_clear_pointer(&self->unlock_error, g_free);
	/* a closed prompt is no failure: the button is still there */
	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		self->unlock_error = g_strdup(error->message);
	if (self->app != NULL)
		redraw(self);
	g_object_unref(self);
}

static void
unlock(
	LatticeWebBackend *self
){
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);

	if (self->unlock_busy || lock == NULL || !lattice_app_lock_get_locked(lock))
		return;
	self->unlock_busy = TRUE;
	lattice_app_lock_unlock_with_system_key_async(lock, NULL, on_unlocked, g_object_ref(self));
}

/* The app left the screen: its rooms do not wait there for anybody. */
static void
on_left(
	LatticeWebDeviceKey *key,
	gpointer             user_data
){
	LatticeWebBackend *self = user_data;
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);

	/* nothing to hide while the store is still closed */
	if (!self->loaded || self->locked_out != LATTICE_WEB_LOCKED_OUT_NO || lock == NULL ||
	    !lattice_web_device_key_get_asks(key) || !lattice_app_lock_lock(lock, NULL))
		return;
	redraw(self);
}

static void
on_returned(
	LatticeWebDeviceKey *key,
	gpointer             user_data
){
	LatticeWebBackend *self = user_data;

	if (!lattice_web_device_key_get_asks(key))
		return;
	if (self->locked_out == LATTICE_WEB_LOCKED_OUT_CLOSED)
		lattice_web_accounts_load(self);
	else
		unlock(self);
}

/* ── the store ───────────────────────────────────────────────────────── */

/* Before the accounts load: lattice's store opens with the device's key. */
void
lattice_web_device_start(
	LatticeWebBackend *self
){
	self->device_key = lattice_web_device_key_new();
	if (self->device_key == NULL)
		return;
	g_signal_connect(self->device_key, "left", G_CALLBACK(on_left), self);
	g_signal_connect(self->device_key, "returned", G_CALLBACK(on_returned), self);
	lattice_account_manager_set_system_key(lattice_app_get_accounts(self->app),
	                                       (LatticeSystemKey *)self->device_key);
}

void
lattice_web_device_stop(
	LatticeWebBackend *self
){
	if (self->device_key == NULL)
		return;
	g_signal_handlers_disconnect_by_data(self->device_key, self);
	lattice_account_manager_set_system_key(lattice_app_get_accounts(self->app), NULL);
	g_clear_object(&self->device_key);
}

/*
 * lattice_web_device_load_failed:
 *
 * The accounts did not load: when that is because the device's key did not
 * open the store, the gate offers another try, or a new start when the key
 * is gone, instead of a sign-in.
 *
 * Returns: %TRUE when lattice loads again already
 */
gboolean
lattice_web_device_load_failed(
	LatticeWebBackend *self,
	const GError      *error
){
	LatticeAccountManager *manager = lattice_app_get_accounts(self->app);

	if (self->device_key == NULL || lattice_account_manager_get_secret_store(manager) != NULL)
		return FALSE;
	if (self->device_again)
	{
		lattice_web_accounts_load(self);
		return TRUE;
	}
	self->locked_out = g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND)
	                   ? LATTICE_WEB_LOCKED_OUT_LOST : LATTICE_WEB_LOCKED_OUT_CLOSED;
	return FALSE;
}

/* ── the routes ──────────────────────────────────────────────────────── */

/* POST /device/unlock: asks iOS once more, whatever is closed. */
static HtmxResponse *
handle_unlock(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)request;
	(void)params;
	if (self->device_key == NULL)
		return lattice_web_not_found();
	if (self->locked_out == LATTICE_WEB_LOCKED_OUT_CLOSED)
		lattice_web_accounts_load(self);
	else if (self->pass_task != NULL && !self->loaded)
	{
		/* the typed passphrase was asked for instead: back to the key */
		self->device_again = TRUE;
		lattice_web_passphrase_cancel(self);
	}
	else
		unlock(self);
	return lattice_web_see_page();
}

static void
on_started_over(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	self->unlock_busy = FALSE;
	if (self->app != NULL)
	{
		if (lattice_account_manager_start_over_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
			lattice_web_accounts_load(self);
		else
			lattice_web_set_status(self, error->message);
	}
	g_object_unref(self);
}

/* POST /device/start-over: only after iOS lost the key. */
static HtmxResponse *
handle_start_over(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)request;
	(void)params;
	if (self->locked_out != LATTICE_WEB_LOCKED_OUT_LOST || self->unlock_busy)
		return lattice_web_see_page();
	self->unlock_busy = TRUE;
	lattice_account_manager_start_over_async(lattice_app_get_accounts(self->app), NULL, on_started_over,
	                                         g_object_ref(self));
	return lattice_web_see_page();
}

static void
on_asks_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean set;

	set = lattice_web_device_key_set_asks_finish((LatticeWebDeviceKey *)source, result, &error);
	self->device_busy = FALSE;
	if (self->app != NULL)
	{
		if (!set && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_web_set_status(self, error->message);
		redraw(self);
	}
	g_object_unref(self);
}

/* POST /device/ask (key=on|off): whether iOS asks for the user.  iOS has
 * them confirm it first, so a page alone cannot turn it off. */
static HtmxResponse *
handle_ask(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (self->device_key == NULL)
		return lattice_web_not_found();
	if (!self->device_busy)
	{
		self->device_busy = TRUE;
		lattice_web_device_key_set_asks_async(self->device_key,
		                                      g_strcmp0(lattice_web_param(request, "key"), "on") == 0,
		                                      on_asks_set, g_object_ref(self));
	}
	return lattice_web_html(lattice_web_render_security(self, FALSE));
}

void
lattice_web_device_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_post(router, "/device/unlock", handle_unlock, self);
	htmx_router_post(router, "/device/start-over", handle_start_over, self);
	htmx_router_post(router, "/device/ask", handle_ask, self);
}
