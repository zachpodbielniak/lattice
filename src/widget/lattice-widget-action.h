/* lattice-widget-action.h - what activating a widget row does
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_ACTION_H
#define LATTICE_WIDGET_ACTION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* the longest URI a widget action may carry */
#define LATTICE_WIDGET_ACTION_URI_MAX (2048)

/* the longest command line or plugin payload a widget action may carry */
#define LATTICE_WIDGET_ACTION_TEXT_MAX (1024)

/**
 * LatticeWidgetActionKind:
 * @LATTICE_WIDGET_ACTION_OPEN_ROOM: open a room
 * @LATTICE_WIDGET_ACTION_OPEN_EVENT: open a room at a message
 * @LATTICE_WIDGET_ACTION_OPEN_URI: open a link in the desktop's handler;
 *   the frontend always asks the user first
 * @LATTICE_WIDGET_ACTION_RUN_COMMAND: run a lattice command line (built-in
 *   widgets only: data from a plugin can never carry one)
 * @LATTICE_WIDGET_ACTION_PLUGIN: hand the action back to the plugin that
 *   drew the widget (its `widget_action` hook)
 *
 * What activating a widget's row (or the widget itself) does.  Values are
 * append-only.
 */
typedef enum
{
	LATTICE_WIDGET_ACTION_OPEN_ROOM,
	LATTICE_WIDGET_ACTION_OPEN_EVENT,
	LATTICE_WIDGET_ACTION_OPEN_URI,
	LATTICE_WIDGET_ACTION_RUN_COMMAND,
	LATTICE_WIDGET_ACTION_PLUGIN
} LatticeWidgetActionKind;

GType
lattice_widget_action_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_WIDGET_ACTION_KIND (lattice_widget_action_kind_get_type ())

#define LATTICE_TYPE_WIDGET_ACTION (lattice_widget_action_get_type ())

typedef struct _LatticeWidgetAction LatticeWidgetAction;

GType
lattice_widget_action_get_type(void) G_GNUC_CONST;

LatticeWidgetAction *
lattice_widget_action_new_open_room(
	const gchar  *room_id,
	GError      **error
);

LatticeWidgetAction *
lattice_widget_action_new_open_event(
	const gchar  *room_id,
	const gchar  *event_id,
	GError      **error
);

LatticeWidgetAction *
lattice_widget_action_new_open_uri(
	const gchar  *uri,
	GError      **error
);

LatticeWidgetAction *
lattice_widget_action_new_run_command(
	const gchar  *line,
	GError      **error
);

LatticeWidgetAction *
lattice_widget_action_new_plugin(
	const gchar  *id,
	const gchar  *payload,
	GError      **error
);

LatticeWidgetAction *
lattice_widget_action_ref(
	LatticeWidgetAction *self
);

void
lattice_widget_action_unref(
	LatticeWidgetAction *self
);

LatticeWidgetActionKind
lattice_widget_action_get_kind(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_room_id(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_event_id(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_uri(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_command(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_id(
	LatticeWidgetAction *self
);

const gchar *
lattice_widget_action_get_payload(
	LatticeWidgetAction *self
);

gboolean
lattice_widget_action_needs_confirmation(
	LatticeWidgetAction *self
);

gchar *
lattice_widget_action_describe(
	LatticeWidgetAction *self
);

gchar *
lattice_widget_expand_matrix_url(
	const gchar  *url_template,
	GHashTable   *values,
	GError      **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeWidgetAction, lattice_widget_action_unref)

G_END_DECLS

#endif /* LATTICE_WIDGET_ACTION_H */
