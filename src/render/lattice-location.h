/* lattice-location.h - a shared location: coordinates, links, parsing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_LOCATION_H
#define LATTICE_LOCATION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_LOCATION_MAX_INPUT:
 *
 * The longest coordinate text or geo: URI lattice parses, in bytes.
 */
#define LATTICE_LOCATION_MAX_INPUT (256)

/**
 * LATTICE_LOCATION_MAP_ZOOM:
 *
 * The zoom level of the OpenStreetMap link.
 */
#define LATTICE_LOCATION_MAP_ZOOM (16)

#define LATTICE_TYPE_LOCATION (lattice_location_get_type ())

G_DECLARE_FINAL_TYPE(LatticeLocation, lattice_location, LATTICE, LOCATION, GObject)

LatticeLocation *
lattice_location_new(
	gdouble       latitude,
	gdouble       longitude,
	gdouble       uncertainty,
	const gchar  *description,
	GError      **error
);

LatticeLocation *
lattice_location_new_from_geo_uri(
	const gchar  *geo_uri,
	const gchar  *description,
	GError      **error
);

LatticeLocation *
lattice_location_parse_coordinates(
	const gchar  *text,
	const gchar  *description,
	GError      **error
);

gdouble
lattice_location_get_latitude(
	LatticeLocation *self
);

gdouble
lattice_location_get_longitude(
	LatticeLocation *self
);

gdouble
lattice_location_get_uncertainty(
	LatticeLocation *self
);

const gchar *
lattice_location_get_description(
	LatticeLocation *self
);

gchar *
lattice_location_dup_geo_uri(
	LatticeLocation *self
);

gchar *
lattice_location_dup_map_url(
	LatticeLocation *self
);

gchar *
lattice_location_format_coordinates(
	LatticeLocation *self
);

gchar *
lattice_location_describe(
	LatticeLocation *self
);

/**
 * LATTICE_LIVE_LOCATION_MAX_MS:
 *
 * The longest live-location share, in milliseconds (24 hours).
 */
#define LATTICE_LIVE_LOCATION_MAX_MS (24 * 60 * 60 * 1000)

/**
 * LatticeLocationAction:
 * @LATTICE_LOCATION_ACTION_SHARE: send a location message (a pin)
 * @LATTICE_LOCATION_ACTION_START_LIVE: start sharing the live location
 * @LATTICE_LOCATION_ACTION_UPDATE_LIVE: send a position of the running
 *   share
 * @LATTICE_LOCATION_ACTION_STOP_LIVE: stop sharing
 *
 * What #LatticeChatController::location asks the account to send.
 * Append-only.
 */
typedef enum
{
	LATTICE_LOCATION_ACTION_SHARE,
	LATTICE_LOCATION_ACTION_START_LIVE,
	LATTICE_LOCATION_ACTION_UPDATE_LIVE,
	LATTICE_LOCATION_ACTION_STOP_LIVE
} LatticeLocationAction;

GType
lattice_location_action_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_LOCATION_ACTION (lattice_location_action_get_type ())

/* ── LatticeLiveLocation ─────────────────────────────────────────────── */

#define LATTICE_TYPE_LIVE_LOCATION (lattice_live_location_get_type ())

G_DECLARE_FINAL_TYPE(LatticeLiveLocation, lattice_live_location, LATTICE, LIVE_LOCATION, GObject)

LatticeLiveLocation *
lattice_live_location_new(
	const gchar *share_id,
	const gchar *user_id,
	const gchar *display_name,
	const gchar *description,
	gint64       started_ms,
	gint64       duration_ms,
	gboolean     own
);

const gchar *
lattice_live_location_get_share_id(
	LatticeLiveLocation *self
);

const gchar *
lattice_live_location_get_user_id(
	LatticeLiveLocation *self
);

const gchar *
lattice_live_location_get_display_name(
	LatticeLiveLocation *self
);

const gchar *
lattice_live_location_get_description(
	LatticeLiveLocation *self
);

gint64
lattice_live_location_get_started(
	LatticeLiveLocation *self
);

gint64
lattice_live_location_get_expires(
	LatticeLiveLocation *self
);

gboolean
lattice_live_location_get_own(
	LatticeLiveLocation *self
);

LatticeLocation *
lattice_live_location_get_location(
	LatticeLiveLocation *self
);

gint64
lattice_live_location_get_updated(
	LatticeLiveLocation *self
);

void
lattice_live_location_set_position(
	LatticeLiveLocation *self,
	LatticeLocation     *location,
	gint64               updated_ms
);

gboolean
lattice_live_location_is_live_at(
	LatticeLiveLocation *self,
	gint64               now_ms
);

gchar *
lattice_live_location_describe(
	LatticeLiveLocation *self,
	gint64               now_ms
);

G_END_DECLS

#endif /* LATTICE_LOCATION_H */
