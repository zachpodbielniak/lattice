/* lattice-room-addresses.c - a room's addresses and its place in the directory
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two lists that are easy to mix up:
 *
 *   local       the aliases the account's own homeserver keeps for the
 *               room (`/directory/room`).  They work as soon as they exist,
 *               but nobody is told of them.
 *   published   what the room says of itself (`m.room.canonical_alias`): one
 *               main address and any others.  The server refuses one that
 *               does not lead to the room, so a local one is made first.
 *
 * And a switch: whether the homeserver lists the room in its public
 * directory.  That is no right to join (LatticeJoinRule).
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"

#include <matrix-glib.h>
#include <string.h>

/**
 * lattice_room_get_address_server:
 * @self: a #LatticeRoom
 *
 * The server whose addresses the account can add: its own homeserver's
 * name, what follows the ':' of such an address.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL while unknown
 *
 * Since: 0.67.7
 */
gchar *
lattice_room_get_address_server(
	LatticeRoom *self
){
	LatticeAccount *account;
	const gchar *user_id;
	const gchar *colon;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	account = lattice_room_get_account_internal(self);
	user_id = account != NULL ? lattice_account_get_user_id(account) : NULL;
	colon = user_id != NULL ? strchr(user_id, ':') : NULL;
	return colon != NULL && matrix_id_is_valid_server_name(colon + 1) ? g_strdup(colon + 1) : NULL;
}

/**
 * lattice_room_normalize_address:
 * @self: a #LatticeRoom
 * @text: what the user typed: `my-room`, `#my-room` or `#my-room:server`
 * @error: return location for a #GError
 *
 * The address @text means, on the account's own server unless it names
 * one.  Nothing is asked of a server.
 *
 * Returns: (transfer full) (nullable): the address, or %NULL with
 *   %LATTICE_ERROR_INVALID
 *
 * Since: 0.67.7
 */
gchar *
lattice_room_normalize_address(
	LatticeRoom  *self,
	const gchar  *text,
	GError      **error
){
	g_autofree gchar *word = NULL;
	g_autofree gchar *address = NULL;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	g_return_val_if_fail(text != NULL, NULL);
	word = g_strstrip(g_strdup(text));
	if (strchr(word, ':') != NULL)
		address = g_strconcat(*word == '#' ? "" : "#", word, NULL);
	else
	{
		g_autofree gchar *server = lattice_room_get_address_server(self);

		address = g_strconcat(*word == '#' ? "" : "#", word, ":", server != NULL ? server : "", NULL);
	}
	if (word[0] == '\0' || strcmp(word, "#") == 0 || strpbrk(word, " \t\r\n") != NULL ||
	    !matrix_id_is_valid_room_alias(address))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "not an address: letters, digits, '-', '_' and '.', like my-room");
		return NULL;
	}
	return g_steal_pointer(&address);
}

/* ── changing them ───────────────────────────────────────────────────── */

typedef gboolean (*AddressFinish)(MatrixRoom *room, GAsyncResult *result, GError **error);

static void
on_address_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	AddressFinish finish = (AddressFinish)g_task_get_task_data(task);
	GError *error = NULL;

	if (finish(MATRIX_ROOM(source), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/* A task for a change that needs the room itself, or NULL: it failed. */
static GTask *
address_task(
	LatticeRoom         *self,
	AddressFinish        finish,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(self, cancellable, callback, user_data);

	/* the actions' own tag: lattice_room_action_finish() completes them */
	g_task_set_source_tag(task, lattice_room_action_finish);
	g_task_set_task_data(task, (gpointer)finish, NULL);
	if (lattice_room_get_matrix_room_internal(self) != NULL)
		return task;
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the offline demo cannot change rooms");
	g_object_unref(task);
	return NULL;
}

/* The one address a change is about, or NULL: @task failed and is gone. */
static gchar *
address_of(
	LatticeRoom *self,
	GTask       *task,
	const gchar *text
){
	GError *error = NULL;
	gchar *address = lattice_room_normalize_address(self, text != NULL ? text : "", &error);

	if (address == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
	}
	return address;
}

/**
 * lattice_room_publish_addresses_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @main_address: (nullable): the main address, or %NULL for none
 * @others: (nullable) (array zero-terminated=1): the other published ones
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Publishes the room's addresses, in place of those it has.  Everybody in
 * the room sees them.  The main one and doubles are left out of @others.
 * Refused with %LATTICE_ERROR_DENIED, before anything is sent, without the
 * power to (%LATTICE_ROOM_PERMISSION_SET_ADDRESSES).
 *
 * Since: 0.67.7
 */
void
lattice_room_publish_addresses_async(
	LatticeRoom         *self,
	const gchar         *main_address,
	const gchar * const *others,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GPtrArray) rest = NULL;
	g_autofree gchar *first = NULL;
	GTask *task;
	guint i;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL,
	                                cancellable, callback, user_data, "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "publish_addresses",
	                                "text", 's', main_address,
	                                "others", 'v', others, NULL))
		return;
	task = address_task(self, matrix_room_set_canonical_alias_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!lattice_room_can(self, LATTICE_ROOM_PERMISSION_SET_ADDRESSES))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "you may not change the addresses of this room");
		g_object_unref(task);
		return;
	}
	if (main_address != NULL && *main_address != '\0' && (first = address_of(self, task, main_address)) == NULL)
		return;
	rest = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; others != NULL && others[i] != NULL; i++)
	{
		gchar *one = address_of(self, task, others[i]);

		if (one == NULL)
			return;
		if (g_strcmp0(one, first) == 0 || g_ptr_array_find_with_equal_func(rest, one, g_str_equal, NULL))
			g_free(one);
		else
			g_ptr_array_add(rest, one);
	}
	g_ptr_array_add(rest, NULL);
	matrix_room_set_canonical_alias_async(lattice_room_get_matrix_room_internal(self), first,
	                                      (const gchar * const *)rest->pdata, cancellable, on_address_done, task);
}

/**
 * lattice_room_add_local_address_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @address: the address (lattice_room_normalize_address())
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Makes @address lead to the room, on the account's own homeserver, which
 * refuses one that is taken.  It is not published by this.
 *
 * Since: 0.67.7
 */
void
lattice_room_add_local_address_async(
	LatticeRoom         *self,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autofree gchar *alias = NULL;
	g_autofree gchar *server = NULL;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL,
	                                cancellable, callback, user_data, "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "add_address",
	                                "text", 's', address, NULL))
		return;
	task = address_task(self, matrix_room_add_alias_finish, cancellable, callback, user_data);
	if (task == NULL || (alias = address_of(self, task, address)) == NULL)
		return;
	server = lattice_room_get_address_server(self);
	if (server == NULL || g_strcmp0(strchr(alias, ':') + 1, server) != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "a local address is on your own server (%s)", server != NULL ? server : "unknown");
		g_object_unref(task);
		return;
	}
	matrix_room_add_alias_async(lattice_room_get_matrix_room_internal(self), alias, cancellable, on_address_done, task);
}

/**
 * lattice_room_remove_local_address_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @address: the address (lattice_room_normalize_address())
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Takes a local address away: links to it stop working.
 *
 * Since: 0.67.7
 */
void
lattice_room_remove_local_address_async(
	LatticeRoom         *self,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autofree gchar *alias = NULL;
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL,
	                                cancellable, callback, user_data, "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "remove_address",
	                                "text", 's', address, NULL))
		return;
	task = address_task(self, matrix_room_remove_alias_finish, cancellable, callback, user_data);
	if (task == NULL || (alias = address_of(self, task, address)) == NULL)
		return;
	matrix_room_remove_alias_async(lattice_room_get_matrix_room_internal(self), alias, cancellable, on_address_done,
	                               task);
}

/**
 * lattice_room_set_listed_async: (finish-func action_finish)
 * @self: a #LatticeRoom
 * @listed: whether the homeserver's public directory lists the room
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Lists the room in the directory, for everybody to find, or no longer.
 * Who may join stays as it is.
 *
 * Since: 0.67.7
 */
void
lattice_room_set_listed_async(
	LatticeRoom         *self,
	gboolean             listed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL,
	                                cancellable, callback, user_data, "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "set_listed",
	                                "on", 'b', listed, NULL))
		return;
	task = address_task(self, matrix_room_set_directory_listed_finish, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_room_set_directory_listed_async(lattice_room_get_matrix_room_internal(self), listed, cancellable,
	                                       on_address_done, task);
}

/* ── what the server has ─────────────────────────────────────────────── */

typedef struct
{
	gchar    **addresses;
	gboolean   listed;
} Loaded;

static void
loaded_free(
	gpointer data
){
	Loaded *l = data;

	g_strfreev(l->addresses);
	g_free(l);
}

static void
on_listed_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Loaded *l = g_task_get_task_data(task);
	Loaded *answer;
	GError *error = NULL;

	if (!matrix_room_load_directory_listed_finish(MATRIX_ROOM(source), result, &l->listed, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	answer = g_new0(Loaded, 1);
	answer->addresses = g_steal_pointer(&l->addresses);
	answer->listed = l->listed;
	g_task_return_pointer(task, answer, loaded_free);
}

static void
on_aliases_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	Loaded *l = g_task_get_task_data(task);
	GError *error = NULL;

	l->addresses = matrix_room_load_aliases_finish(MATRIX_ROOM(source), result, &error);
	if (l->addresses == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	matrix_room_load_directory_listed_async(MATRIX_ROOM(source), g_task_get_cancellable(task), on_listed_loaded, task);
}

/* A LatticeRemoteRead: the daemon's answer. */
static gpointer
read_loaded(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	Loaded *l = g_new0(Loaded, 1);

	(void)task;
	(void)error;
	l->addresses = lattice_ipc_get_strv(reply, "addresses");
	if (l->addresses == NULL)
		l->addresses = g_new0(gchar *, 1);
	l->listed = lattice_ipc_get_bool(reply, "listed");
	return l;
}

/**
 * lattice_room_load_local_addresses_async:
 * @self: a #LatticeRoom
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_load_local_addresses_finish()
 * @user_data: data for @callback
 *
 * Asks the account's homeserver which addresses it has for the room,
 * published or not, and whether its public directory lists the room.
 *
 * Since: 0.67.7
 */
void
lattice_room_load_local_addresses_async(
	LatticeRoom         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self,
	                                lattice_room_load_local_addresses_async, read_loaded, loaded_free, cancellable,
	                                callback, user_data, "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "load_addresses", NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_room_load_local_addresses_async);
	if (lattice_room_get_matrix_room_internal(self) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the offline demo has no server");
		g_object_unref(task);
		return;
	}
	g_task_set_task_data(task, g_new0(Loaded, 1), loaded_free);
	matrix_room_load_aliases_async(lattice_room_get_matrix_room_internal(self), cancellable, on_aliases_loaded, task);
}

/**
 * lattice_room_load_local_addresses_finish:
 * @self: a #LatticeRoom
 * @result: the #GAsyncResult
 * @listed: (out) (optional): whether the directory lists the room
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the
 *   addresses, or %NULL on error
 *
 * Since: 0.67.7
 */
gchar **
lattice_room_load_local_addresses_finish(
	LatticeRoom   *self,
	GAsyncResult  *result,
	gboolean      *listed,
	GError       **error
){
	Loaded *l;
	gchar **addresses;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	if (listed != NULL)
		*listed = FALSE;
	l = g_task_propagate_pointer(G_TASK(result), error);
	if (l == NULL)
		return NULL;
	if (listed != NULL)
		*listed = l->listed;
	addresses = g_steal_pointer(&l->addresses);
	loaded_free(l);
	return addresses;
}
