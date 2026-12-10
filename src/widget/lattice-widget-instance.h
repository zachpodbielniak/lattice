/* lattice-widget-instance.h - one placed widget
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_INSTANCE_H
#define LATTICE_WIDGET_INSTANCE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "widget/lattice-widget-action.h"
#include "widget/lattice-widget-data.h"
#include "widget/lattice-widget-type.h"

G_BEGIN_DECLS

/* the longest instance id, in bytes */
#define LATTICE_WIDGET_INSTANCE_ID_MAX (64)

/* the longest title the user may give a widget, in bytes */
#define LATTICE_WIDGET_TITLE_MAX (128)

/**
 * LatticeWidgetState:
 * @LATTICE_WIDGET_STATE_IDLE: placed, not drawn yet
 * @LATTICE_WIDGET_STATE_LOADING: a refresh is running (the last data, if
 *   any, is still there to show)
 * @LATTICE_WIDGET_STATE_READY: the data is fresh
 * @LATTICE_WIDGET_STATE_STALE: the last refresh failed; the data shown is
 *   from before (see lattice_widget_instance_get_error())
 * @LATTICE_WIDGET_STATE_ERROR: it failed and there is no data; the data
 *   is an error message
 * @LATTICE_WIDGET_STATE_UNAVAILABLE: its type is gone (a plugin that is
 *   off, not installed, or not granted `widgets`); its settings are kept
 *   until it comes back
 *
 * Where a placed widget is.  Values are append-only.
 */
typedef enum
{
	LATTICE_WIDGET_STATE_IDLE,
	LATTICE_WIDGET_STATE_LOADING,
	LATTICE_WIDGET_STATE_READY,
	LATTICE_WIDGET_STATE_STALE,
	LATTICE_WIDGET_STATE_ERROR,
	LATTICE_WIDGET_STATE_UNAVAILABLE
} LatticeWidgetState;

GType
lattice_widget_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_WIDGET_STATE (lattice_widget_state_get_type ())

#define LATTICE_TYPE_WIDGET_INSTANCE (lattice_widget_instance_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWidgetInstance, lattice_widget_instance, LATTICE, WIDGET_INSTANCE, GObject)

gboolean
lattice_widget_instance_validate_id(
	const gchar  *id,
	GError      **error
);

const gchar *
lattice_widget_instance_get_id(
	LatticeWidgetInstance *self
);

const gchar *
lattice_widget_instance_get_type_id(
	LatticeWidgetInstance *self
);

LatticeWidgetType *
lattice_widget_instance_get_widget_type(
	LatticeWidgetInstance *self
);

const gchar *
lattice_widget_instance_get_room_id(
	LatticeWidgetInstance *self
);

const gchar *
lattice_widget_instance_get_title(
	LatticeWidgetInstance *self
);

const gchar *
lattice_widget_instance_get_custom_title(
	LatticeWidgetInstance *self
);

gboolean
lattice_widget_instance_set_title(
	LatticeWidgetInstance  *self,
	const gchar            *title,
	GError                **error
);

const gchar *
lattice_widget_instance_get_config(
	LatticeWidgetInstance *self,
	const gchar           *key
);

GHashTable *
lattice_widget_instance_dup_config(
	LatticeWidgetInstance *self
);

gboolean
lattice_widget_instance_set_config(
	LatticeWidgetInstance  *self,
	GHashTable             *config,
	GError                **error
);

guint
lattice_widget_instance_get_refresh(
	LatticeWidgetInstance *self
);

gboolean
lattice_widget_instance_set_refresh(
	LatticeWidgetInstance  *self,
	guint                   seconds,
	GError                **error
);

LatticeWidgetState
lattice_widget_instance_get_state(
	LatticeWidgetInstance *self
);

LatticeWidgetData *
lattice_widget_instance_get_data(
	LatticeWidgetInstance *self
);

const gchar *
lattice_widget_instance_get_error(
	LatticeWidgetInstance *self
);

gint64
lattice_widget_instance_get_updated(
	LatticeWidgetInstance *self
);

void
lattice_widget_instance_refresh(
	LatticeWidgetInstance *self
);

void
lattice_widget_instance_set_visible(
	LatticeWidgetInstance *self,
	gboolean               visible
);

gboolean
lattice_widget_instance_get_visible(
	LatticeWidgetInstance *self
);

void
lattice_widget_instance_get_geometry(
	LatticeWidgetInstance *self,
	guint                 *column,
	guint                 *row,
	guint                 *width,
	guint                 *height
);

void
lattice_widget_instance_set_geometry(
	LatticeWidgetInstance *self,
	guint                  column,
	guint                  row,
	guint                  width,
	guint                  height
);

gboolean
lattice_widget_instance_activate(
	LatticeWidgetInstance  *self,
	LatticeWidgetAction    *action,
	GError                **error
);

G_END_DECLS

#endif /* LATTICE_WIDGET_INSTANCE_H */
