/* lattice-secret-prompt.h - asking the user for the secret-store passphrase
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SECRET_PROMPT_H
#define LATTICE_SECRET_PROMPT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_SECRET_PROMPT (lattice_secret_prompt_get_type ())

G_DECLARE_INTERFACE(LatticeSecretPrompt, lattice_secret_prompt, LATTICE, SECRET_PROMPT, GObject)

/**
 * LatticeSecretPromptInterface:
 * @parent_iface: the parent interface
 * @ask_passphrase_async: ask for the passphrase; @create is %TRUE when no
 *   store exists yet (the frontend should ask twice to confirm)
 * @ask_passphrase_finish: the passphrase, or %NULL with an error
 *   (%G_IO_ERROR_CANCELLED when the user cancelled)
 *
 * What a frontend implements so liblattice can open the
 * `security.secret_backend: passphrase` store.  The passphrase is handed
 * straight to matrix-glib and wiped; it is never stored or logged.
 */
struct _LatticeSecretPromptInterface
{
	GTypeInterface parent_iface;

	void   (*ask_passphrase_async)(LatticeSecretPrompt *self, const gchar *title, const gchar *description,
	                               gboolean create, GCancellable *cancellable, GAsyncReadyCallback callback,
	                               gpointer user_data);
	gchar *(*ask_passphrase_finish)(LatticeSecretPrompt *self, GAsyncResult *result, GError **error);
};

void
lattice_secret_prompt_ask_passphrase_async(
	LatticeSecretPrompt *self,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_secret_prompt_ask_passphrase_finish(
	LatticeSecretPrompt  *self,
	GAsyncResult         *result,
	GError              **error
);

void
lattice_secret_free(
	gchar *secret
);

G_END_DECLS

#endif /* LATTICE_SECRET_PROMPT_H */
