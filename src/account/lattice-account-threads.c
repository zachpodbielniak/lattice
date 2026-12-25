/* lattice-account-threads.c - an account's threads (m.thread)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The account's half of threads: thin wrappers over the sync bridge's
 * per-room LatticeBridgeThreads (src/bridge/lattice-bridge-threads.c).
 * Frontends normally go through LatticeApp (lattice_app_get_threads()
 * and friends), which also serves the offline demo.  Thread replies are
 * sent by a LatticeChatController whose thread-root is set
 * (lattice_app_get_thread_controller()).
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-bridge-threads-private.h"
#include "ipc/lattice-remote-private.h"

/* The bridge's threads of @room_id, or NULL (signed out, unknown room). */
static LatticeBridgeThreads *
threads_of(
	LatticeAccount *self,
	const gchar    *room_id
){
	LatticeMatrixBridge *bridge;

	if (room_id == NULL)
		return NULL;
	bridge = lattice_account_get_bridge_internal(self);
	return (bridge != NULL) ? lattice_matrix_bridge_get_threads_internal(bridge, room_id) : NULL;
}

/**
 * lattice_account_get_threads:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * The room's threads, newest activity first, kept up to date by sync
 * (replies, bundled summaries, unread counts).  Call
 * lattice_account_refresh_threads() to ask the server for threads the
 * loaded history does not show.
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeThread,
 *   or %NULL for a room the account does not know
 */
GListModel *
lattice_account_get_threads(
	LatticeAccount *self,
	const gchar    *room_id
){
	LatticeBridgeThreads *threads;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (lattice_account_get_remote_internal(self) != NULL)
		return lattice_remote_account_get_threads(lattice_account_get_remote_internal(self), room_id);
	threads = threads_of(self, room_id);
	return (threads != NULL) ? lattice_bridge_threads_get_list(threads) : NULL;
}

/**
 * lattice_account_get_thread:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @root_id: a thread root event id
 *
 * Returns: (transfer none) (nullable): the thread, or %NULL when the room
 *   has none with that root yet
 */
LatticeThread *
lattice_account_get_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeBridgeThreads *threads;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (lattice_account_get_remote_internal(self) != NULL)
		return lattice_remote_account_get_thread(lattice_account_get_remote_internal(self), room_id, root_id);
	threads = threads_of(self, room_id);
	return (threads != NULL) ? lattice_bridge_threads_lookup(threads, root_id) : NULL;
}

/**
 * lattice_account_get_thread_timeline:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @root_id: a thread root event id (any message can start a thread)
 *
 * The thread view: the root message, then its replies oldest first,
 * kept in step with sync (new replies, edits, reactions, redactions).
 * Made on first use and kept.
 *
 * Returns: (transfer none) (nullable): the thread's timeline, or %NULL
 *   for an unknown room or an invalid root id
 */
LatticeTimelineModel *
lattice_account_get_thread_timeline(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeBridgeThreads *threads;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), NULL);
	if (lattice_account_get_remote_internal(self) != NULL)
		return root_id != NULL && matrix_id_is_valid_event_id(root_id) ? lattice_remote_account_get_timeline(lattice_account_get_remote_internal(self), room_id, root_id) : NULL;
	threads = threads_of(self, room_id);
	return (threads != NULL) ? lattice_bridge_threads_get_timeline(threads, root_id) : NULL;
}

/**
 * lattice_account_refresh_threads:
 * @self: a #LatticeAccount
 * @room_id: a room id
 *
 * Asks the server for the room's threads (GET /threads); the list of
 * lattice_account_get_threads() grows as they arrive.
 */
void
lattice_account_refresh_threads(
	LatticeAccount *self,
	const gchar    *room_id
){
	LatticeBridgeThreads *threads;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_remote_account_tell(lattice_account_get_remote_internal(self), "threads.refresh", params);
		return;
	}
	threads = threads_of(self, room_id);
	if (threads != NULL)
		lattice_bridge_threads_refresh(threads);
}

/**
 * lattice_account_can_load_older_thread:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @root_id: a thread root event id
 *
 * Returns: whether the thread has older replies to load
 */
gboolean
lattice_account_can_load_older_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeBridgeThreads *threads;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
		return root_id != NULL && lattice_remote_account_can_load_older(lattice_account_get_remote_internal(self), room_id, root_id);
	threads = threads_of(self, room_id);
	return threads != NULL && lattice_bridge_threads_can_paginate(threads, root_id);
}

/**
 * lattice_account_load_older_thread:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @root_id: a thread root event id
 *
 * Loads older replies into the thread view (GET /relations/{root}/m.thread).
 */
void
lattice_account_load_older_thread(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeBridgeThreads *threads;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		if (root_id != NULL)
			lattice_remote_account_load_older(lattice_account_get_remote_internal(self), room_id, root_id, 0, NULL);
		return;
	}
	threads = threads_of(self, room_id);
	if (threads != NULL)
		lattice_bridge_threads_paginate(threads, root_id, NULL);
}

void
lattice_account_load_older_thread_async_internal(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *root_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	LatticeBridgeThreads *threads = threads_of(self, room_id);

	g_task_set_source_tag(task, lattice_account_load_older_thread_async_internal);
	if (threads != NULL)
	{
		lattice_bridge_threads_paginate(threads, root_id, task);
		return;
	}
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the account is not in this room");
	g_object_unref(task);
}

gboolean
lattice_account_load_older_thread_finish_internal(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	(void)self;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_account_mark_thread_read:
 * @self: a #LatticeAccount
 * @room_id: a room id
 * @root_id: a thread root event id
 *
 * The thread is on screen: a threaded read receipt on its newest reply
 * (m.read, or m.read.private when security.send_read_receipts is off).
 */
void
lattice_account_mark_thread_read(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeBridgeThreads *threads;
	LatticeMatrixBridge *bridge;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "room", room_id);
		lattice_ipc_set_string(params, "thread", root_id);
		lattice_remote_account_tell(lattice_account_get_remote_internal(self), "room.mark_read", params);
		return;
	}
	threads = threads_of(self, room_id);
	bridge = lattice_account_get_bridge_internal(self);
	if (threads != NULL)
		lattice_bridge_threads_mark_read(threads, root_id,
		                                 lattice_matrix_bridge_config_bool_internal(bridge,
		                                                                            "security.send_read_receipts"));
}
