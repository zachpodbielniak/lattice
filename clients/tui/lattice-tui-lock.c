/* lattice-tui-lock.c - the app lock in the terminal frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: LatticeAppLock (liblattice) keeps the idle clock,
 * decides when to lock and checks the secret.  Every key restarts the
 * clock (lattice-tui-backend.c reports it; a mouse event does too).
 * While locked the whole screen is a lock page with one masked field: no
 * room, message, draft or image is drawn (images are cleared), every key
 * goes to the field and every mouse event is dropped.  Nothing is marked
 * read while locked; unlocking marks the open room read if it is at its
 * bottom.  A lock closed at start-up is drawn from the first frame (every
 * draw asks the lock first) and holds the start page back.  /lockpin
 * opens the same kind of page to set the app-lock PIN or passphrase
 * (typed twice); /lock locks at once.  Typed secrets are wiped from
 * memory as soon as the library has a copy.
 */

#include "lattice-tui-private.h"

#include <string.h>

#define LOCK_FIELD_MAX (1024)

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

static void
lock_set_error(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->lock_error);
	self->lock_error = g_strdup(text);
}

static void
on_locked_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);

	lattice_tui_wipe_string(self->lock_buf);
	lattice_tui_wipe_string(self->lock_buf2);
	g_clear_pointer(&self->lock_error, g_free);
	lattice_tui_queue_redraw(self);
	/* unlocked: the read marker and the start page catch up */
	if (!lattice_app_lock_get_locked(LATTICE_APP_LOCK(object)))
		lattice_tui_content_shown(self);
}

/*
 * lattice_tui_lock_hides:
 *
 * Whether no room is in view: the app lock is closed, or the external
 * editor has the terminal.  Nothing is marked read then.
 */
gboolean
lattice_tui_lock_hides(
	LatticeTuiBackend *self
){
	return self->terminal_lent || lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app));
}

/*
 * lattice_tui_lock_mouse:
 *
 * A mouse event (KEY_MOUSE).  While locked, or while the PIN page is
 * up, it is read and dropped: no click or wheel reaches the room list or
 * the timeline behind the page.  Otherwise it restarts the idle clock and
 * is left for the caller.  Returns TRUE when the event was consumed.
 */
gboolean
lattice_tui_lock_mouse(
	LatticeTuiBackend *self
){
	LatticeAppLock *lock;
	MEVENT ignored;

	lock = lattice_app_get_app_lock(self->app);
	if (!lattice_app_lock_get_locked(lock) && !self->lock_setting)
	{
		lattice_app_lock_report_activity(lock);
		/* the first event after a suspend may have closed the lock */
		if (!lattice_app_lock_get_locked(lock))
			return FALSE;
	}
	(void)getmouse(&ignored);
	return TRUE;
}

/*
 * lattice_tui_lock_attach:
 *
 * Follows the app lock's #LatticeAppLock:locked for redraws.
 */
void
lattice_tui_lock_attach(
	LatticeTuiBackend *self
){
	g_signal_connect_object(lattice_app_get_app_lock(self->app), "notify::locked", G_CALLBACK(on_locked_notify),
	                        self, 0);
}

/* A masked field: one bullet per character, the cursor at the end. */
static void
draw_masked(
	gint         y,
	gint         x,
	gint         w,
	const gchar *label,
	GString     *value,
	gboolean     focused
){
	g_autoptr(GString) shown = g_string_new(NULL);
	glong n;
	glong i;

	lattice_tui_draw_text(y, x, 14, label, focused ? A_BOLD : A_NORMAL, PAIR_POPUP);
	n = g_utf8_strlen(value->str, (gssize)value->len);
	for (i = 0; i < n && i < w - 16; i++)
		g_string_append(shown, "\xe2\x80\xa2");
	if (focused)
		g_string_append_c(shown, '_');
	lattice_tui_fill(y, x + 14, 1, w - 14, focused ? PAIR_POPUP_SEL : PAIR_COMPOSER);
	lattice_tui_draw_text(y, x + 15, w - 15, shown->str, A_NORMAL, focused ? PAIR_POPUP_SEL : PAIR_COMPOSER);
}

/*
 * lattice_tui_lock_draw:
 *
 * Draws the lock page (locked) or the PIN page (/lockpin) over a blank
 * screen.  Returns FALSE when neither is up: draw the client.
 */
gboolean
lattice_tui_lock_draw(
	LatticeTuiBackend *self
){
	LatticeAppLock *lock;
	gint y;
	gint x;
	gint h;
	gint w;

	lock = lattice_app_get_app_lock(self->app);
	if (!lattice_app_lock_get_locked(lock) && !self->lock_setting)
		return FALSE;
	erase();
	lattice_tui_fill(0, 0, self->rows, self->cols, PAIR_VIEW);
	w = 72;
	h = self->lock_setting ? 12 : 10;
	if (lattice_app_lock_get_locked(lock))
	{
		lattice_tui_draw_box(self, &y, &x, &h, &w, "lattice is locked");
		lattice_tui_draw_text(y + 3, x + 2, w - 4,
		                      lattice_app_lock_get_method(lock) == LATTICE_APP_LOCK_METHOD_PASSPHRASE
		                      ? "Enter your passphrase to continue."
		                      : "Enter your app-lock PIN or passphrase to continue.",
		                      A_NORMAL, PAIR_POPUP_DIM);
		draw_masked(y + 5, x + 2, w - 4, "PIN", self->lock_buf, TRUE);
		if (self->lock_error != NULL)
			lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->lock_error, A_BOLD, PAIR_ERROR);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Enter unlock \xc2\xb7 Ctrl+C quit", A_NORMAL,
		                      PAIR_POPUP_DIM);
	}
	else
	{
		lattice_tui_draw_box(self, &y, &x, &h, &w, "App lock");
		lattice_tui_draw_text(y + 3, x + 2, w - 4,
		                      "Only a salted hash is kept, in your keyring. At least 4 characters.",
		                      A_NORMAL, PAIR_POPUP_DIM);
		draw_masked(y + 5, x + 2, w - 4, "New PIN", self->lock_buf, self->lock_focus == 0);
		draw_masked(y + 7, x + 2, w - 4, "Again", self->lock_buf2, self->lock_focus == 1);
		if (self->lock_error != NULL)
			lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->lock_error, A_BOLD, PAIR_ERROR);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Enter next/set \xc2\xb7 Tab switch \xc2\xb7 Esc cancel",
		                      A_NORMAL, PAIR_POPUP_DIM);
	}
	curs_set(0);
	return TRUE;
}

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	self->lock_busy = FALSE;
	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
		lock_set_error(self, error->message);
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	self->lock_busy = FALSE;
	if (!lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error))
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_set_status(self, "The app-lock PIN is set");
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

/* Enter on the PIN page: next field, then set (both must match). */
static void
setting_enter(
	LatticeTuiBackend *self
){
	g_autofree gchar *pin = NULL;

	if (self->lock_focus == 0)
	{
		self->lock_focus = 1;
		return;
	}
	if (self->lock_buf->len != self->lock_buf2->len ||
	    memcmp(self->lock_buf->str, self->lock_buf2->str, self->lock_buf->len) != 0)
	{
		lock_set_error(self, "the two entries differ");
		lattice_tui_wipe_string(self->lock_buf2);
		return;
	}
	pin = g_strndup(self->lock_buf->str, self->lock_buf->len);
	lattice_tui_wipe_string(self->lock_buf);
	lattice_tui_wipe_string(self->lock_buf2);
	self->lock_setting = FALSE;
	self->lock_busy = TRUE;
	lattice_app_lock_set_secret_async(lattice_app_get_app_lock(self->app), pin, NULL, on_secret_set,
	                                  g_object_ref(self));
	lattice_secret_free(g_steal_pointer(&pin));
}

/*
 * lattice_tui_lock_key:
 *
 * Every key while locked or setting a PIN.  Returns FALSE when the lock
 * has nothing to do with it.
 */
gboolean
lattice_tui_lock_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeAppLock *lock;

	lock = lattice_app_get_app_lock(self->app);
	if (!lattice_app_lock_get_locked(lock))
	{
		if (!self->lock_setting)
		{
			lattice_app_lock_report_activity(lock);
			/* closed by the first key after a suspend: the key goes nowhere */
			return lattice_app_lock_get_locked(lock);
		}
		if (!function_key && ch == 27)
		{
			self->lock_setting = FALSE;
			lattice_tui_wipe_string(self->lock_buf);
			lattice_tui_wipe_string(self->lock_buf2);
			return TRUE;
		}
		if ((!function_key && ch == '\t') || (function_key && (ch == KEY_DOWN || ch == KEY_UP)))
			self->lock_focus = 1 - self->lock_focus;
		else if (is_enter(ch, function_key))
			setting_enter(self);
		else
			lattice_tui_field_key(self->lock_focus == 0 ? self->lock_buf : self->lock_buf2, ch, function_key,
			                      LOCK_FIELD_MAX);
		return TRUE;
	}

	/* locked: everything goes to the field */
	if (self->lock_busy)
		return TRUE;
	if (is_enter(ch, function_key))
	{
		g_autofree gchar *secret = NULL;

		if (self->lock_buf->len == 0)
			return TRUE;
		secret = g_strndup(self->lock_buf->str, self->lock_buf->len);
		lattice_tui_wipe_string(self->lock_buf);
		lock_set_error(self, "Checking\xe2\x80\xa6");
		self->lock_busy = TRUE;
		lattice_app_lock_unlock_async(lock, secret, NULL, on_unlocked, g_object_ref(self));
		lattice_secret_free(g_steal_pointer(&secret));
		return TRUE;
	}
	if (!function_key && ch == 27)
	{
		lattice_tui_wipe_string(self->lock_buf);
		return TRUE;
	}
	lattice_tui_field_key(self->lock_buf, ch, function_key, LOCK_FIELD_MAX);
	return TRUE;
}

/*
 * lattice_tui_lock_command:
 *
 * /lock and /lockpin.  Returns FALSE for any other command.
 */
gboolean
lattice_tui_lock_command(
	LatticeTuiBackend *self,
	const gchar       *command
){
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(command, "lock") == 0)
	{
		if (!lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
			lattice_tui_set_status(self, error->message);
		return TRUE;
	}
	if (g_strcmp0(command, "lockpin") == 0)
	{
		lattice_tui_wipe_string(self->lock_buf);
		lattice_tui_wipe_string(self->lock_buf2);
		g_clear_pointer(&self->lock_error, g_free);
		self->lock_focus = 0;
		self->lock_setting = TRUE;
		return TRUE;
	}
	return FALSE;
}
