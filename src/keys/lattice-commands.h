/* lattice-commands.h - named commands: M-x, find-file, switch-room, save
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_COMMANDS_H
#define LATTICE_COMMANDS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

#include "core/lattice-app.h"
#include "keys/lattice-keymap.h"
#include "keys/lattice-minibuffer.h"
#include "query/lattice-search-reach.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_COMMANDS (lattice_commands_get_type())
G_DECLARE_FINAL_TYPE(LatticeCommands, lattice_commands, LATTICE, COMMANDS, GObject)

/**
 * LatticeCommandFunc:
 * @commands: the registry
 * @argument: (nullable): what followed the command's name ("M-x name
 *   arg"), or %NULL
 * @user_data: the command's data
 *
 * Runs a command.
 */
typedef void (*LatticeCommandFunc)(LatticeCommands *commands,
                                   const gchar     *argument,
                                   gpointer         user_data);

LatticeCommands *
lattice_commands_new(
	LatticeApp        *app,
	LatticeMinibuffer *minibuffer,
	LatticeKeymap     *keymap
);

LatticeCommands *
lattice_commands_new_headless(
	LatticeApp *app
);

gboolean
lattice_commands_get_headless(
	LatticeCommands *self
);

gboolean
lattice_commands_is_prompt_free(
	const gchar *line
);

gboolean
lattice_commands_run_headless(
	LatticeCommands  *self,
	const gchar      *line,
	GError          **error
);

void
lattice_commands_register(
	LatticeCommands    *self,
	const gchar        *name,
	const gchar        *description,
	LatticeCommandFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
);

gboolean
lattice_commands_has(
	LatticeCommands *self,
	const gchar     *name
);

gboolean
lattice_commands_run(
	LatticeCommands *self,
	const gchar     *line
);

gboolean
lattice_commands_run_slash(
	LatticeCommands *self,
	const gchar     *command,
	const gchar     *argument
);

GPtrArray *
lattice_commands_list(
	LatticeCommands *self
);

GPtrArray *
lattice_commands_search_keys(
	LatticeCommands *self,
	const gchar     *query
);

void
lattice_commands_set_room_id(
	LatticeCommands *self,
	const gchar     *room_id
);

const gchar *
lattice_commands_get_room_id(
	LatticeCommands *self
);

LatticeMinibuffer *
lattice_commands_get_minibuffer(
	LatticeCommands *self
);

LatticeKeymap *
lattice_commands_get_keymap(
	LatticeCommands *self
);

gboolean
lattice_commands_get_searching(
	LatticeCommands *self
);

LatticeSearchReach *
lattice_commands_get_search_reach(
	LatticeCommands *self
);

GPtrArray *
lattice_commands_room_candidates(
	LatticeCommands *self
);

GPtrArray *
lattice_commands_message_actions(
	LatticeCommands     *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
);

void
lattice_commands_save_attachment(
	LatticeCommands *self,
	const gchar     *mxc,
	const gchar     *name
);

void
lattice_commands_save_video(
	LatticeCommands *self,
	const gchar     *page_url
);

void
lattice_commands_ai_answer(
	LatticeCommands *self,
	gboolean         accepted
);

gboolean
lattice_commands_ai_stop(
	LatticeCommands *self
);

void
lattice_commands_ai_rephrase(
	LatticeCommands *self,
	const gchar     *draft
);

gboolean
lattice_commands_ai_parse_since(
	const gchar *text,
	gint64       now_ms,
	gint64      *since_ms
);

gboolean
lattice_commands_open_smart_folder(
	LatticeCommands *self,
	const gchar     *id
);

G_END_DECLS

#endif /* LATTICE_COMMANDS_H */
