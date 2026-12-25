/* lattice-commands-private.h - what lattice-commands-ai.c shares with lattice-commands.c
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_COMMANDS_PRIVATE_H
#define LATTICE_COMMANDS_PRIVATE_H

#include "keys/lattice-commands.h"
#include "ai/lattice-ai.h"

G_BEGIN_DECLS

/* lattice-commands.c, for lattice-commands-ai.c */
LatticeApp *lattice_commands_get_app_internal(LatticeCommands *self);
void        lattice_commands_say_internal(LatticeCommands *self, const gchar *text);
gboolean    lattice_commands_emit_ai_confirm_internal(LatticeCommands *self, LatticeAiConfirmation *confirmation);
gboolean    lattice_commands_emit_ai_result_internal(LatticeCommands *self, LatticeAiResult *result);
void        lattice_commands_emit_show_text_internal(LatticeCommands *self, const gchar *title, const gchar *text);
void        lattice_commands_emit_open_query_internal(LatticeCommands *self, const gchar *query);
gboolean    lattice_commands_emit_propose_query_internal(LatticeCommands *self, const gchar *query);
GPtrArray  *lattice_commands_recent_messages_internal(LatticeCommands *self, guint max);
void        lattice_commands_emit_ai_started_internal(LatticeCommands *self, LatticeAiRequest *request,
                                                      const gchar *destination);
void        lattice_commands_emit_ai_delta_internal(LatticeCommands *self, const gchar *text);
void        lattice_commands_emit_ai_failed_internal(LatticeCommands *self, const gchar *message);

/* lattice-commands-ai.c, for lattice-commands.c */
void     lattice_commands_register_ai_internal(LatticeCommands *self);
void     lattice_commands_ai_add_actions_internal(LatticeCommands *self, const gchar *room_id,
                                                  LatticeTimelineItem *item, GPtrArray *choices);
gboolean lattice_commands_ai_run_action_internal(LatticeCommands *self, const gchar *room_id,
                                                 const gchar *event_id, const gchar *value);
gboolean lattice_commands_ai_run_slash_internal(LatticeCommands *self, const gchar *command,
                                                const gchar *argument);
gboolean lattice_commands_ai_cancel_internal(LatticeCommands *self);

G_END_DECLS

#endif /* LATTICE_COMMANDS_PRIVATE_H */
