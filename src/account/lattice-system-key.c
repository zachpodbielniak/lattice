/* lattice-system-key.c - a key the operating system keeps for lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The interface a frontend implements (Android: the Keystore behind the
 * fingerprint), and the file the sealed passphrase is kept in.  When it is
 * used, and what happens when the key is lost, is the account manager's
 * (lattice-account-manager.c, "the system's key").
 */

#include "lattice.h"

#include <string.h>

#include "account/lattice-account-private.h"

G_DEFINE_INTERFACE(LatticeSystemKey, lattice_system_key, G_TYPE_OBJECT)

static void
lattice_system_key_default_init(
	LatticeSystemKeyInterface *iface
){
	(void)iface;
}

/**
 * lattice_system_key_seal_async:
 * @self: a #LatticeSystemKey
 * @secret: what to seal; the caller wipes its own copy
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_system_key_seal_finish()
 * @user_data: data for @callback
 *
 * Encrypts @secret with the system's key.  The system may ask for the user.
 */
void
lattice_system_key_seal_async(
	LatticeSystemKey    *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_SYSTEM_KEY(self));
	g_return_if_fail(secret != NULL);
	LATTICE_SYSTEM_KEY_GET_IFACE(self)->seal_async(self, secret, cancellable, callback, user_data);
}

/**
 * lattice_system_key_seal_finish:
 * @self: a #LatticeSystemKey
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the sealed bytes, or %NULL
 */
GBytes *
lattice_system_key_seal_finish(
	LatticeSystemKey  *self,
	GAsyncResult      *result,
	GError           **error
){
	g_return_val_if_fail(LATTICE_IS_SYSTEM_KEY(self), NULL);
	return LATTICE_SYSTEM_KEY_GET_IFACE(self)->seal_finish(self, result, error);
}

/**
 * lattice_system_key_open_async:
 * @self: a #LatticeSystemKey
 * @sealed: what lattice_system_key_seal_finish() returned
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_system_key_open_finish()
 * @user_data: data for @callback
 *
 * Decrypts @sealed.  The system may ask for the user.
 */
void
lattice_system_key_open_async(
	LatticeSystemKey    *self,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_SYSTEM_KEY(self));
	g_return_if_fail(sealed != NULL);
	LATTICE_SYSTEM_KEY_GET_IFACE(self)->open_async(self, sealed, cancellable, callback, user_data);
}

/**
 * lattice_system_key_open_for_user_async: (finish-func open_finish)
 * @self: a #LatticeSystemKey
 * @sealed: what lattice_system_key_seal_finish() returned
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_system_key_open_finish()
 * @user_data: data for @callback
 *
 * Decrypts @sealed for an app lock: the system asks for the user (the
 * fingerprint, the face, the screen lock) even where the key would open
 * without.  Only a device that has nothing to ask with opens it unasked.
 *
 * Since: 0.78.1
 */
void
lattice_system_key_open_for_user_async(
	LatticeSystemKey    *self,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeSystemKeyInterface *iface;

	g_return_if_fail(LATTICE_IS_SYSTEM_KEY(self));
	g_return_if_fail(sealed != NULL);
	iface = LATTICE_SYSTEM_KEY_GET_IFACE(self);
	if (iface->set_ask_user != NULL)
		iface->set_ask_user(self, TRUE);
	lattice_system_key_open_async(self, sealed, cancellable, callback, user_data);
	if (iface->set_ask_user != NULL)
		iface->set_ask_user(self, FALSE);
}

/**
 * lattice_system_key_open_finish:
 * @self: a #LatticeSystemKey
 * @result: the #GAsyncResult
 * @outdated: (out) (optional): whether the secret should be sealed again
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the secret, or %NULL; free it with
 *   lattice_secret_free()
 */
gchar *
lattice_system_key_open_finish(
	LatticeSystemKey  *self,
	GAsyncResult      *result,
	gboolean          *outdated,
	GError           **error
){
	gboolean old = FALSE;
	gchar *secret;

	g_return_val_if_fail(LATTICE_IS_SYSTEM_KEY(self), NULL);
	secret = LATTICE_SYSTEM_KEY_GET_IFACE(self)->open_finish(self, result, &old, error);
	if (outdated != NULL)
		*outdated = old;
	return secret;
}

/* ── the file ────────────────────────────────────────────────────────── */

/* the first line; the second says whether the user knows the passphrase */
#define SEALED_FORMAT   "lattice system key 1"
#define SEALED_ONLY     "only"
#define SEALED_BESIDE   "beside"
#define SEALED_MAX_FILE (64 * 1024)

/* The file's text for @sealed.  @only: the passphrase was made up by
 * lattice, so nobody can type it. */
GBytes *
lattice_system_key_file_new_internal(
	GBytes   *sealed,
	gboolean  only
){
	gsize size = 0;
	const guchar *data = g_bytes_get_data(sealed, &size);
	g_autofree gchar *base64 = g_base64_encode(data, size);
	gchar *text = g_strdup_printf(SEALED_FORMAT "\n%s\n%s\n", only ? SEALED_ONLY : SEALED_BESIDE, base64);

	return g_bytes_new_take(text, strlen(text));
}

/* The sealed bytes in the file at @path, or NULL: none, or not one of ours
 * (reads the disk). */
GBytes *
lattice_system_key_file_read_internal(
	const gchar *path,
	gboolean    *only
){
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	guchar *data;
	gsize size = 0;

	if (!g_file_get_contents(path, &text, &size, NULL) || size > SEALED_MAX_FILE)
		return NULL;
	lines = g_strsplit(text, "\n", 4);
	if (g_strv_length(lines) < 3 || strcmp(lines[0], SEALED_FORMAT) != 0 ||
	    (strcmp(lines[1], SEALED_ONLY) != 0 && strcmp(lines[1], SEALED_BESIDE) != 0) || *lines[2] == '\0')
		return NULL;
	data = g_base64_decode(lines[2], &size);
	if (size == 0)
	{
		g_free(data);
		return NULL;
	}
	*only = strcmp(lines[1], SEALED_ONLY) == 0;
	return g_bytes_new_take(data, size);
}
