/* lattice-dashboard.h - dashboards and room sidebar widgets, synced
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DASHBOARD_H
#define LATTICE_DASHBOARD_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "widget/lattice-widget-registry.h"

G_BEGIN_DECLS

/* the account-data event type the layout is stored under */
#define LATTICE_DASHBOARD_EVENT "org.lattice.dashboard"

/* the layout format this lattice writes (and the newest it reads) */
#define LATTICE_DASHBOARD_VERSION (1)

/* the most dashboards */
#define LATTICE_DASHBOARD_MAX_BOARDS (16)

/* the most widgets on one dashboard */
#define LATTICE_DASHBOARD_MAX_WIDGETS (64)

/* the most sidebar widgets for every room, and for one room */
#define LATTICE_DASHBOARD_MAX_ROOM_WIDGETS (16)

/* the most rooms with sidebar widgets of their own */
#define LATTICE_DASHBOARD_MAX_ROOMS (256)

/* the most grid columns a dashboard has */
#define LATTICE_DASHBOARD_MAX_COLUMNS (12)

/* the longest dashboard name, in bytes */
#define LATTICE_DASHBOARD_NAME_MAX (64)

/* the largest layout read or written, in bytes */
#define LATTICE_DASHBOARD_JSON_MAX (60 * 1024)

/* ── LatticeDashboardBoard ───────────────────────────────────────────── */

#define LATTICE_TYPE_DASHBOARD_BOARD (lattice_dashboard_board_get_type ())
G_DECLARE_FINAL_TYPE(LatticeDashboardBoard, lattice_dashboard_board, LATTICE, DASHBOARD_BOARD, GObject)

const gchar *
lattice_dashboard_board_get_id(
	LatticeDashboardBoard *self
);

const gchar *
lattice_dashboard_board_get_name(
	LatticeDashboardBoard *self
);

gboolean
lattice_dashboard_board_rename(
	LatticeDashboardBoard  *self,
	const gchar            *name,
	GError                **error
);

guint
lattice_dashboard_board_get_columns(
	LatticeDashboardBoard *self
);

void
lattice_dashboard_board_set_columns(
	LatticeDashboardBoard *self,
	guint                  columns
);

GListModel *
lattice_dashboard_board_get_widgets(
	LatticeDashboardBoard *self
);

LatticeWidgetInstance *
lattice_dashboard_board_lookup(
	LatticeDashboardBoard *self,
	const gchar           *widget_id
);

guint
lattice_dashboard_board_get_n_rows(
	LatticeDashboardBoard *self
);

gboolean
lattice_dashboard_board_add(
	LatticeDashboardBoard  *self,
	LatticeWidgetInstance  *widget,
	GError                **error
);

gboolean
lattice_dashboard_board_remove(
	LatticeDashboardBoard *self,
	const gchar           *widget_id
);

gboolean
lattice_dashboard_board_move(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	guint                  column,
	guint                  row
);

gboolean
lattice_dashboard_board_resize(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	guint                  width,
	guint                  height
);

LatticeWidgetInstance *
lattice_dashboard_board_find_neighbour(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	gint                   dx,
	gint                   dy
);

/* ── LatticeDashboard ────────────────────────────────────────────────── */

#define LATTICE_TYPE_DASHBOARD (lattice_dashboard_get_type ())
G_DECLARE_FINAL_TYPE(LatticeDashboard, lattice_dashboard, LATTICE, DASHBOARD, GObject)

LatticeDashboard *
lattice_app_get_dashboard(
	LatticeApp *self
);

LatticeDashboard *
lattice_dashboard_new(
	LatticeWidgetRegistry *registry
);

LatticeWidgetRegistry *
lattice_dashboard_get_registry(
	LatticeDashboard *self
);

GListModel *
lattice_dashboard_get_boards(
	LatticeDashboard *self
);

LatticeDashboardBoard *
lattice_dashboard_get_active(
	LatticeDashboard *self
);

gboolean
lattice_dashboard_set_active(
	LatticeDashboard *self,
	const gchar      *board_id
);

LatticeDashboardBoard *
lattice_dashboard_lookup_board(
	LatticeDashboard *self,
	const gchar      *board_id
);

LatticeDashboardBoard *
lattice_dashboard_add_board(
	LatticeDashboard  *self,
	const gchar       *name,
	GError           **error
);

gboolean
lattice_dashboard_remove_board(
	LatticeDashboard  *self,
	const gchar       *board_id,
	GError           **error
);

LatticeWidgetInstance *
lattice_dashboard_add_widget(
	LatticeDashboard       *self,
	LatticeDashboardBoard  *board,
	const gchar            *type_id,
	GHashTable             *config,
	GError                **error
);

LatticeWidgetInstance *
lattice_dashboard_pin_query(
	LatticeDashboard  *self,
	const gchar       *query,
	const gchar       *title,
	GError           **error
);

GListModel *
lattice_dashboard_get_room_widgets(
	LatticeDashboard *self,
	const gchar      *room_id
);

gboolean
lattice_dashboard_is_every_room_widget(
	LatticeDashboard      *self,
	LatticeWidgetInstance *widget
);

LatticeWidgetInstance *
lattice_dashboard_add_room_widget(
	LatticeDashboard  *self,
	const gchar       *room_id,
	gboolean           every_room,
	const gchar       *type_id,
	GHashTable        *config,
	GError           **error
);

gboolean
lattice_dashboard_remove_room_widget(
	LatticeDashboard *self,
	const gchar      *room_id,
	const gchar      *widget_id
);

gboolean
lattice_dashboard_load_json(
	LatticeDashboard  *self,
	const gchar       *json,
	GError           **error
);

gchar *
lattice_dashboard_to_json(
	LatticeDashboard *self
);

void
lattice_dashboard_reset(
	LatticeDashboard *self
);

gboolean
lattice_dashboard_get_synced(
	LatticeDashboard *self
);

gboolean
lattice_dashboard_get_dirty(
	LatticeDashboard *self
);

G_END_DECLS

#endif /* LATTICE_DASHBOARD_H */
