/* lattice-system-key.h - a key the operating system keeps for lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SYSTEM_KEY_H
#define LATTICE_SYSTEM_KEY_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_SYSTEM_KEY (lattice_system_key_get_type ())

G_DECLARE_INTERFACE(LatticeSystemKey, lattice_system_key, LATTICE, SYSTEM_KEY, GObject)

/**
 * LatticeSystemKeyInterface:
 * @parent_iface: the parent interface
 * @seal_async: encrypt a secret with the system's key
 * @seal_finish: the sealed bytes, which go into a file
 * @open_async: decrypt what @seal_async made
 * @open_finish: the secret; @outdated is set to %TRUE when it should be
 *   sealed again (the system can ask for the user now, and could not when
 *   it was sealed)
 * @set_ask_user: (nullable): whether an @open_async that starts from now
 *   on must have the system ask for the user, whatever the key's own
 *   protection is.  %NULL: it does so wherever the system can.
 *   Since: 0.78.1
 *
 * What a frontend implements where the operating system has a key store
 * that asks for the user itself (Android: the fingerprint or the screen
 * lock), so that the passphrase store needs no typed passphrase.
 *
 * Errors: %G_IO_ERROR_CANCELLED when the user closed the system's prompt;
 * %LATTICE_ERROR_NOT_FOUND when the key is gone and nothing opens the
 * bytes again; anything else may work the next time.
 */
struct _LatticeSystemKeyInterface
{
	GTypeInterface parent_iface;

	void    (*seal_async)(LatticeSystemKey *self, const gchar *secret, GCancellable *cancellable,
	                      GAsyncReadyCallback callback, gpointer user_data);
	GBytes *(*seal_finish)(LatticeSystemKey *self, GAsyncResult *result, GError **error);
	void    (*open_async)(LatticeSystemKey *self, GBytes *sealed, GCancellable *cancellable,
	                      GAsyncReadyCallback callback, gpointer user_data);
	gchar  *(*open_finish)(LatticeSystemKey *self, GAsyncResult *result, gboolean *outdated, GError **error);
	void    (*set_ask_user)(LatticeSystemKey *self, gboolean ask);
};

void
lattice_system_key_seal_async(
	LatticeSystemKey    *self,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_system_key_seal_finish(
	LatticeSystemKey  *self,
	GAsyncResult      *result,
	GError           **error
);

void
lattice_system_key_open_async(
	LatticeSystemKey    *self,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_system_key_open_for_user_async(
	LatticeSystemKey    *self,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_system_key_open_finish(
	LatticeSystemKey  *self,
	GAsyncResult      *result,
	gboolean          *outdated,
	GError           **error
);

G_END_DECLS

#endif /* LATTICE_SYSTEM_KEY_H */
