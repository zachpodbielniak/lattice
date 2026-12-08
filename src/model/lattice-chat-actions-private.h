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
lattice_chat_controller_run_end_poll_command_internal(
	LatticeChatController  *self,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error
);

G_END_DECLS

#endif /* LATTICE_CHAT_ACTIONS_PRIVATE_H */
