/* lattice-chat-actions-private.h - /poll and /location for the chat controller
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CHAT_ACTIONS_PRIVATE_H
#define LATTICE_CHAT_ACTIONS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-chat-actions-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

/*
 * lattice_chat_controller_get_unsent_internal:
 *
 * The message of @txn_id as it first left through ::outgoing, and the file
 * to upload, while the server does not have it; %NULL when this controller
 * did not send it.
 */
G_GNUC_INTERNAL const LatticeEventData *
lattice_chat_controller_get_unsent_internal(
	LatticeChatController  *self,
	const gchar            *txn_id,
	const gchar           **local_path
);

/* The unverified-session gate, for what is not a message of
 * queue_message()'s: %FALSE with %LATTICE_ERROR_NEEDS_CONFIRMATION while the
 * room holds sessions the user has not accepted. */
G_GNUC_INTERNAL gboolean
lattice_chat_controller_check_trust_internal(
	LatticeChatController  *self,
	GError                **error
);

/* A scheduled message's time came: queue the prepared @data like a typed
 * one (a new transaction id, the local echo, the unverified check). */
G_GNUC_INTERNAL gboolean
lattice_chat_controller_queue_prepared_internal(
	LatticeChatController  *self,
	LatticeEventData       *data,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_chat_controller_run_poll_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_chat_controller_run_location_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_chat_controller_run_vote_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_chat_controller_run_game_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_chat_controller_run_end_poll_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

/*
 * LatticeChatCommandHook:
 *
 * Runs a command the controller hands on (/group, /ungroup, /groups):
 * TRUE when done (with optional feedback), FALSE with an error.
 */
typedef gboolean (*LatticeChatCommandHook)(LatticeChatController  *controller,
                                           const gchar            *name,
                                           const gchar            *args,
                                           gchar                 **feedback,
                                           GError                **error,
                                           gpointer                data);

G_GNUC_INTERNAL void
lattice_chat_controller_set_command_hook_internal(
	LatticeChatController  *self,
	LatticeChatCommandHook  hook,
	gpointer                data,
	GDestroyNotify          destroy
);

/*
 * LatticeChatPeopleFunc:
 *
 * The people the user knows, for /invite and /dm (transfer none), or NULL.
 */
typedef GListModel *(*LatticeChatPeopleFunc)(gpointer data);

G_GNUC_INTERNAL void
lattice_chat_controller_set_people_func_internal(
	LatticeChatController *self,
	LatticeChatPeopleFunc  func,
	gpointer               data
);

G_END_DECLS

#endif /* LATTICE_CHAT_ACTIONS_PRIVATE_H */
