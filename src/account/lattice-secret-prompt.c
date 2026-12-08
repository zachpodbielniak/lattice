/* lattice-secret-prompt.c - asking the user for the secret-store passphrase
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With `security.secret_backend: passphrase` the tokens and store keys
 * live in matrix-glib's passphrase-encrypted files, and the passphrase
 * comes from the user at start-up.  liblattice cannot draw a prompt, so
 * the frontend implements this interface (a GTK dialog, a TUI password
 * line) and liblattice asks through it.
 */

#include "lattice.h"

#include <string.h>

#include "matrix-glib.h"

G_DEFINE_INTERFACE(LatticeSecretPrompt, lattice_secret_prompt, G_TYPE_OBJECT)

static void
lattice_secret_prompt_default_init(
	LatticeSecretPromptInterface *iface
){
	(void)iface;
}

/**
 * lattice_secret_prompt_ask_passphrase_async:
 * @self: a #LatticeSecretPrompt
 * @title: one line saying what is asked ("Unlock lattice")
 * @description: (nullable): why, in a sentence
 * @create: %TRUE when the passphrase protects a new store (confirm it)
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Asks the user for the passphrase.  A frontend without the vfuncs fails
 * with %LATTICE_ERROR_NOT_SUPPORTED.
 */
void
lattice_secret_prompt_ask_passphrase_async(
	LatticeSecretPrompt *self,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeSecretPromptInterface *iface;

	g_return_if_fail(LATTICE_IS_SECRET_PROMPT(self));
	iface = LATTICE_SECRET_PROMPT_GET_IFACE(self);
	if (iface->ask_passphrase_async == NULL || iface->ask_passphrase_finish == NULL)
	{
		g_task_report_new_error(self, callback, user_data, lattice_secret_prompt_ask_passphrase_async,
		                        LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "this frontend cannot ask for a passphrase");
		return;
	}
	iface->ask_passphrase_async(self, title, description, create, cancellable, callback, user_data);
}

/**
 * lattice_secret_prompt_ask_passphrase_finish:
 * @self: a #LatticeSecretPrompt
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the passphrase; free it with
 *   lattice_secret_free()
 */
gchar *
lattice_secret_prompt_ask_passphrase_finish(
	LatticeSecretPrompt  *self,
	GAsyncResult         *result,
	GError              **error
){
	LatticeSecretPromptInterface *iface;

	g_return_val_if_fail(LATTICE_IS_SECRET_PROMPT(self), NULL);
	if (g_async_result_is_tagged(result, lattice_secret_prompt_ask_passphrase_async))
		return g_task_propagate_pointer(G_TASK(result), error);
	iface = LATTICE_SECRET_PROMPT_GET_IFACE(self);
	return iface->ask_passphrase_finish(self, result, error);
}

/**
 * lattice_secret_free:
 * @secret: (nullable) (transfer full): a passphrase or other secret string
 *
 * Overwrites @secret (in a way the optimiser cannot remove) and frees it.
 */
void
lattice_secret_free(
	gchar *secret
){
	if (secret == NULL)
		return;
	matrix_secure_wipe(secret, strlen(secret));
	g_free(secret);
}
