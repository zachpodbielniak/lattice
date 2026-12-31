/* lattice-account-manager.h - every signed-in account, and the active one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ACCOUNT_MANAGER_H
#define LATTICE_ACCOUNT_MANAGER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "config/lattice-config.h"
#include "plugin/lattice-plugin-manager.h"
#include "account/lattice-account.h"
#include "account/lattice-homeserver.h"
#include "account/lattice-notifier.h"
#include "account/lattice-secret-prompt.h"
#include "account/lattice-system-key.h"

G_BEGIN_DECLS

/**
 * LATTICE_ACCOUNTS_FILE:
 *
 * The account list's file name under `$XDG_DATA_HOME/lattice/`: user ids
 * and homeservers only, never a token.
 */
#define LATTICE_ACCOUNTS_FILE "accounts.yaml"

/**
 * LATTICE_ACCOUNTS_MAX:
 *
 * The most accounts one lattice holds.
 */
#define LATTICE_ACCOUNTS_MAX (32)

#define LATTICE_TYPE_ACCOUNT_MANAGER (lattice_account_manager_get_type ())

G_DECLARE_FINAL_TYPE(LatticeAccountManager, lattice_account_manager, LATTICE, ACCOUNT_MANAGER, GObject)

LatticeAccountManager *
lattice_account_manager_new(
	LatticeConfig *config
);

LatticeConfig *
lattice_account_manager_get_config(
	LatticeAccountManager *self
);

void
lattice_account_manager_set_data_dir(
	LatticeAccountManager *self,
	const gchar           *dir
);

const gchar *
lattice_account_manager_get_data_dir(
	LatticeAccountManager *self
);

void
lattice_account_manager_set_plugins(
	LatticeAccountManager *self,
	LatticePluginManager  *plugins
);

void
lattice_account_manager_set_notifier(
	LatticeAccountManager *self,
	LatticeNotifier       *notifier
);

LatticeNotifier *
lattice_account_manager_get_notifier(
	LatticeAccountManager *self
);

void
lattice_account_manager_set_secret_prompt(
	LatticeAccountManager *self,
	LatticeSecretPrompt   *prompt
);

void
lattice_account_manager_use_memory_secrets(
	LatticeAccountManager *self
);

GObject *
lattice_account_manager_get_secret_store(
	LatticeAccountManager *self
);

gboolean
lattice_account_manager_set_secret_store(
	LatticeAccountManager  *self,
	GObject                *store,
	GError                **error
);

void
lattice_account_manager_unlock_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_account_manager_unlock_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
);

void
lattice_account_manager_set_offline(
	LatticeAccountManager *self,
	gboolean               offline
);

void
lattice_account_manager_load_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_account_manager_load_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
);

void
lattice_account_manager_probe_async(
	LatticeAccountManager *self,
	const gchar           *server,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

LatticeHomeserver *
lattice_account_manager_probe_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
);

LatticeAccount *
lattice_account_manager_new_account(
	LatticeAccountManager  *self,
	const gchar            *homeserver,
	GError                **error
);

GListModel *
lattice_account_manager_get_accounts(
	LatticeAccountManager *self
);

LatticeAccount *
lattice_account_manager_lookup(
	LatticeAccountManager *self,
	const gchar           *user_id
);

LatticeAccount *
lattice_account_manager_get_active(
	LatticeAccountManager *self
);

gboolean
lattice_account_manager_set_active(
	LatticeAccountManager  *self,
	const gchar            *user_id,
	GError                **error
);

LatticeAccount *
lattice_account_manager_find_room_account(
	LatticeAccountManager *self,
	const gchar           *room_id
);

gboolean
lattice_account_manager_save(
	LatticeAccountManager  *self,
	GError                **error
);

void
lattice_account_manager_set_system_key(
	LatticeAccountManager *self,
	LatticeSystemKey      *key
);

gboolean
lattice_account_manager_get_system_key_opens(
	LatticeAccountManager *self
);

gboolean
lattice_account_manager_get_passphrase_known(
	LatticeAccountManager *self
);

void
lattice_account_manager_start_over_async(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_account_manager_start_over_finish(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
);

void
lattice_account_manager_stop_all(
	LatticeAccountManager *self
);

gboolean
lattice_account_manager_wait_closed(
	guint timeout_ms
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_MANAGER_H */
