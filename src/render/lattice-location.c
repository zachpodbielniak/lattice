/* lattice-location.c - a shared location: coordinates, links, parsing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeLocation is what both frontends draw for an m.location message
 * and a live-location share, and what the "share location" input
 * produces:
 *
 *   - from a geo: URI (RFC 5870), validated by matrix-glib's strict
 *     parser (matrix_geo_uri_parse(): WGS-84 only, ranges checked);
 *   - from what a person types: "lat,lon", "lat, lon", "lat lon" or a
 *     geo: URI, with range checks;
 *   - to text: "52.52000° N, 13.40500° E" (locale independent), the
 *     geo: URI and an https OpenStreetMap link.
 *
 * Privacy: lattice never fetches a map.  The links are only opened when
 * the user clicks them (docs/security/index.org); nothing here touches
 * the network.  The description comes from the sender and is untrusted:
 * it is made valid UTF-8, stripped of control and bidi characters and
 * cut to one bounded line.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"
#include "matrix-glib.h"

#include <math.h>
#include <string.h>

/* Longest description kept, in characters. */
#define LOCATION_DESCRIPTION_MAX (200)

/**
 * LatticeLocation:
 *
 * An immutable point on the map with an optional description.
 */
struct _LatticeLocation
{
	GObject  parent_instance;

	gdouble  latitude;
	gdouble  longitude;
	gdouble  uncertainty;  /* metres, or -1 */
	gchar   *description;  /* cleaned, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeLocation, lattice_location, G_TYPE_OBJECT)

static void
lattice_location_finalize(
	GObject *object
){
	g_free(LATTICE_LOCATION(object)->description);
	G_OBJECT_CLASS(lattice_location_parent_class)->finalize(object);
}

static void
lattice_location_class_init(
	LatticeLocationClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_location_finalize;
}

static void
lattice_location_init(
	LatticeLocation *self
){
	self->uncertainty = -1.0;
}

/*
 * clean_description:
 *
 * Untrusted text to one bounded plain line: valid UTF-8, no controls or
 * bidi overrides, first line only, at most LOCATION_DESCRIPTION_MAX
 * characters.  Empty becomes NULL.
 */
static gchar *
clean_description(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *clean = NULL;
	gchar *nl;
	gchar *cut;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	nl = strchr(valid, '\n');
	if (nl != NULL)
		*nl = '\0';
	clean = lattice_rich_strip_controls(valid, -1);
	g_strstrip(clean);
	if (*clean == '\0')
		return NULL;
	if (g_utf8_strlen(clean, -1) <= LOCATION_DESCRIPTION_MAX)
		return g_steal_pointer(&clean);
	cut = g_utf8_substring(clean, 0, LOCATION_DESCRIPTION_MAX);
	return cut;
}

/* Whether the coordinates are finite and on the globe. */
static gboolean
in_range(
	gdouble latitude,
	gdouble longitude
){
	return isfinite(latitude) && isfinite(longitude) && latitude >= -90.0 && latitude <= 90.0 &&
	       longitude >= -180.0 && longitude <= 180.0;
}

/**
 * lattice_location_new:
 * @latitude: degrees north, -90..90
 * @longitude: degrees east, -180..180
 * @uncertainty: radius in metres, or a negative value for none
 * @description: (nullable): what the place is (untrusted: cleaned)
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the location, or %NULL with
 *   %LATTICE_ERROR_INVALID for coordinates off the globe
 */
LatticeLocation *
lattice_location_new(
	gdouble       latitude,
	gdouble       longitude,
	gdouble       uncertainty,
	const gchar  *description,
	GError      **error
){
	LatticeLocation *self;

	if (!in_range(latitude, longitude))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "Latitude must be between -90 and 90 and longitude between -180 and 180");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_LOCATION, NULL);
	self->latitude = latitude;
	self->longitude = longitude;
	self->uncertainty = (isfinite(uncertainty) && uncertainty >= 0.0) ? uncertainty : -1.0;
	self->description = clean_description(description);
	return self;
}

/**
 * lattice_location_new_from_geo_uri:
 * @geo_uri: a `geo:` URI (untrusted)
 * @description: (nullable): what the place is (untrusted: cleaned)
 * @error: return location for a #GError
 *
 * Parses @geo_uri strictly (RFC 5870, WGS-84 only, ranges checked).
 *
 * Returns: (transfer full) (nullable): the location, or %NULL with
 *   %LATTICE_ERROR_INVALID
 */
LatticeLocation *
lattice_location_new_from_geo_uri(
	const gchar  *geo_uri,
	const gchar  *description,
	GError      **error
){
	gdouble lat;
	gdouble lon;
	gdouble u;

	if (geo_uri == NULL || strlen(geo_uri) > LATTICE_LOCATION_MAX_INPUT ||
	    !matrix_geo_uri_parse(geo_uri, &lat, &lon, NULL, &u, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid geo: location");
		return NULL;
	}
	return lattice_location_new(lat, lon, isnan(u) ? -1.0 : u, description, error);
}

/*
 * parse_number:
 *
 * One decimal number (ASCII, locale independent) spanning the whole of
 * @text after trimming.  Infinity and NaN are refused.
 */
static gboolean
parse_number(
	const gchar *text,
	gdouble     *value
){
	g_autofree gchar *copy = NULL;
	gchar *end;
	const gchar *p;

	copy = g_strstrip(g_strdup(text));
	if (*copy == '\0')
		return FALSE;
	/* digits, one sign, one point: g_ascii_strtod alone accepts "inf", hex, exponents */
	for (p = copy; *p != '\0'; p++)
	{
		if (!g_ascii_isdigit(*p) && *p != '.' && !((*p == '-' || *p == '+') && p == copy))
			return FALSE;
	}
	*value = g_ascii_strtod(copy, &end);
	return end != copy && *end == '\0' && isfinite(*value);
}

/**
 * lattice_location_parse_coordinates:
 * @text: what the user typed: "lat,lon", "lat, lon", "lat lon" or a
 *   `geo:` URI
 * @description: (nullable): what the place is
 * @error: return location for a #GError
 *
 * The share-location input, parsed and range-checked.  Numbers use a
 * decimal point whatever the locale.
 *
 * Returns: (transfer full) (nullable): the location, or %NULL with
 *   %LATTICE_ERROR_INVALID and a message the frontend can show
 */
LatticeLocation *
lattice_location_parse_coordinates(
	const gchar  *text,
	const gchar  *description,
	GError      **error
){
	g_autofree gchar *copy = NULL;
	g_auto(GStrv) parts = NULL;
	gdouble lat;
	gdouble lon;

	if (text == NULL || strlen(text) > LATTICE_LOCATION_MAX_INPUT || !g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Enter coordinates as latitude, longitude");
		return NULL;
	}
	copy = g_strstrip(g_strdup(text));
	if (g_ascii_strncasecmp(copy, "geo:", 4) == 0)
		return lattice_location_new_from_geo_uri(copy, description, error);

	/* "lat,lon" (exactly one comma) or "lat lon": exactly two numbers */
	if (strchr(copy, ',') != NULL)
	{
		parts = g_strsplit(copy, ",", -1);
		if (g_strv_length(parts) != 2)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "Enter coordinates as latitude, longitude (for example 52.52, 13.405)");
			return NULL;
		}
	}
	else
		parts = g_strsplit_set(copy, " \t", -1);
	{
		g_autoptr(GPtrArray) fields = g_ptr_array_new();
		guint i;

		for (i = 0; parts[i] != NULL; i++)
		{
			g_strstrip(parts[i]);
			if (*parts[i] != '\0')
				g_ptr_array_add(fields, parts[i]);
		}
		if (fields->len != 2 || !parse_number(fields->pdata[0], &lat) || !parse_number(fields->pdata[1], &lon))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "Enter coordinates as latitude, longitude (for example 52.52, 13.405)");
			return NULL;
		}
	}
	return lattice_location_new(lat, lon, -1.0, description, error);
}

/**
 * lattice_location_get_latitude:
 * @self: a #LatticeLocation
 *
 * Returns: degrees north
 */
gdouble
lattice_location_get_latitude(
	LatticeLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LOCATION(self), 0.0);
	return self->latitude;
}

/**
 * lattice_location_get_longitude:
 * @self: a #LatticeLocation
 *
 * Returns: degrees east
 */
gdouble
lattice_location_get_longitude(
	LatticeLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LOCATION(self), 0.0);
	return self->longitude;
}

/**
 * lattice_location_get_uncertainty:
 * @self: a #LatticeLocation
 *
 * Returns: the accuracy radius in metres, or -1 when unknown
 */
gdouble
lattice_location_get_uncertainty(
	LatticeLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LOCATION(self), -1.0);
	return self->uncertainty;
}

/**
 * lattice_location_get_description:
 * @self: a #LatticeLocation
 *
 * Returns: (nullable): the cleaned description (plain text), or %NULL
 */
const gchar *
lattice_location_get_description(
	LatticeLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LOCATION(self), NULL);
	return self->description;
}

/**
 * lattice_location_dup_geo_uri:
 * @self: a #LatticeLocation
 *
 * Returns: (transfer full): `geo:lat,lon[;u=n]`
 */
gchar *
lattice_location_dup_geo_uri(
	LatticeLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LOCATION(self), NULL);
	return matrix_geo_uri_build(self->latitude, self->longitude, self->uncertainty);
}

/* A coordinate with five decimals and a point, whatever the locale. */
static gchar *
fmt_coord(
	gdouble value
){
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

	return g_strdup(g_ascii_formatd(buf, sizeof buf, "%.5f", value));
}

/**
 * lattice_location_dup_map_url:
 * @self: a #LatticeLocation
 *
 * The OpenStreetMap page for the point (https).  lattice never fetches
 * it; frontends open it only when the user asks.
 *
 * Returns: (transfer full): the address
 */
gchar *
lattice_location_dup_map_url(
	LatticeLocation *self
){
	g_autofree gchar *lat = NULL;
	g_autofree gchar *lon = NULL;

	g_return_val_if_fail(LATTICE_IS_LOCATION(self), NULL);
	lat = fmt_coord(self->latitude);
	lon = fmt_coord(self->longitude);
	return g_strdup_printf("https://www.openstreetmap.org/?mlat=%s&mlon=%s#map=%d/%s/%s", lat, lon,
	                       LATTICE_LOCATION_MAP_ZOOM, lat, lon);
}

/**
 * lattice_location_format_coordinates:
 * @self: a #LatticeLocation
 *
 * Returns: (transfer full): e.g. "52.52000° N, 13.40500° E"
 */
gchar *
lattice_location_format_coordinates(
	LatticeLocation *self
){
	g_autofree gchar *lat = NULL;
	g_autofree gchar *lon = NULL;

	g_return_val_if_fail(LATTICE_IS_LOCATION(self), NULL);
	lat = fmt_coord(fabs(self->latitude));
	lon = fmt_coord(fabs(self->longitude));
	return g_strdup_printf("%s° %s, %s° %s", lat, self->latitude < 0.0 ? "S" : "N", lon,
	                       self->longitude < 0.0 ? "W" : "E");
}

/**
 * lattice_location_describe:
 * @self: a #LatticeLocation
 *
 * One line for a row or a notification: the description and the
 * coordinates ("Brandenburg Gate · 52.51628° N, 13.37770° E"), with the
 * accuracy when known.
 *
 * Returns: (transfer full): plain text
 */
gchar *
lattice_location_describe(
	LatticeLocation *self
){
	g_autofree gchar *coords = NULL;
	g_autofree gchar *accuracy = NULL;

	g_return_val_if_fail(LATTICE_IS_LOCATION(self), NULL);
	coords = lattice_location_format_coordinates(self);
	if (self->uncertainty >= 0.0)
		accuracy = g_strdup_printf(" (±%.0f m)", self->uncertainty);
	if (self->description != NULL)
		return g_strdup_printf("%s · %s%s", self->description, coords, accuracy != NULL ? accuracy : "");
	return g_strdup_printf("%s%s", coords, accuracy != NULL ? accuracy : "");
}

GType
lattice_location_action_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_LOCATION_ACTION_SHARE, "LATTICE_LOCATION_ACTION_SHARE", "share" },
		{ LATTICE_LOCATION_ACTION_START_LIVE, "LATTICE_LOCATION_ACTION_START_LIVE", "start-live" },
		{ LATTICE_LOCATION_ACTION_UPDATE_LIVE, "LATTICE_LOCATION_ACTION_UPDATE_LIVE", "update-live" },
		{ LATTICE_LOCATION_ACTION_STOP_LIVE, "LATTICE_LOCATION_ACTION_STOP_LIVE", "stop-live" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id,
		                  g_enum_register_static(g_intern_static_string("LatticeLocationAction"), values));
	return type_id;
}

/* ── LatticeLiveLocation ─────────────────────────────────────────────── */

/**
 * LatticeLiveLocation:
 *
 * One running live-location share (MSC3489) of a room member: who, what,
 * until when, and the last position received.  The source (the sync
 * bridge, the demo) updates the position in place; "notify::location"
 * fires then.
 */
struct _LatticeLiveLocation
{
	GObject          parent_instance;

	gchar           *share_id;     /* the beacon_info event id */
	gchar           *user_id;
	gchar           *display_name;
	gchar           *description;
	gint64           started_ms;
	gint64           duration_ms;
	gboolean         own;
	LatticeLocation *location;     /* last position, or NULL */
	gint64           updated_ms;
};

G_DEFINE_FINAL_TYPE(LatticeLiveLocation, lattice_live_location, G_TYPE_OBJECT)

enum
{
	LIVE_PROP_0,
	LIVE_PROP_LOCATION,
	LIVE_N_PROPS
};

static GParamSpec *live_props[LIVE_N_PROPS];

static void
lattice_live_location_finalize(
	GObject *object
){
	LatticeLiveLocation *self;

	self = LATTICE_LIVE_LOCATION(object);
	g_free(self->share_id);
	g_free(self->user_id);
	g_free(self->display_name);
	g_free(self->description);
	g_clear_object(&self->location);
	G_OBJECT_CLASS(lattice_live_location_parent_class)->finalize(object);
}

static void
lattice_live_location_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	switch (prop_id)
	{
	case LIVE_PROP_LOCATION:
		g_value_set_object(value, LATTICE_LIVE_LOCATION(object)->location);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_live_location_class_init(
	LatticeLiveLocationClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_live_location_finalize;
	object_class->get_property = lattice_live_location_get_property;

	/**
	 * LatticeLiveLocation:location:
	 *
	 * The last position received, or %NULL before the first one.
	 */
	live_props[LIVE_PROP_LOCATION] = g_param_spec_object("location", NULL, NULL, LATTICE_TYPE_LOCATION,
	                                                     G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                                     G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, LIVE_N_PROPS, live_props);
}

static void
lattice_live_location_init(
	LatticeLiveLocation *self
){
	(void)self;
}

/**
 * lattice_live_location_new:
 * @share_id: the share's id (its `beacon_info` event id)
 * @user_id: who shares
 * @display_name: (nullable): their name (untrusted: cleaned)
 * @description: (nullable): what the share says (untrusted: cleaned)
 * @started_ms: when it started (ms since the epoch)
 * @duration_ms: how long it runs
 * @own: whether it is the own user's share
 *
 * Returns: (transfer full): the share, without a position yet
 */
LatticeLiveLocation *
lattice_live_location_new(
	const gchar *share_id,
	const gchar *user_id,
	const gchar *display_name,
	const gchar *description,
	gint64       started_ms,
	gint64       duration_ms,
	gboolean     own
){
	LatticeLiveLocation *self;

	self = g_object_new(LATTICE_TYPE_LIVE_LOCATION, NULL);
	self->share_id = g_strdup(share_id);
	self->user_id = g_strdup(user_id);
	self->display_name = clean_description(display_name);
	self->description = clean_description(description);
	self->started_ms = started_ms;
	self->duration_ms = CLAMP(duration_ms, 0, (gint64)LATTICE_LIVE_LOCATION_MAX_MS);
	self->own = own;
	return self;
}

/**
 * lattice_live_location_get_share_id:
 * @self: a #LatticeLiveLocation
 *
 * Returns: (nullable): the share's id
 */
const gchar *
lattice_live_location_get_share_id(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	return self->share_id;
}

/**
 * lattice_live_location_get_user_id:
 * @self: a #LatticeLiveLocation
 *
 * Returns: (nullable): who shares
 */
const gchar *
lattice_live_location_get_user_id(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	return self->user_id;
}

/**
 * lattice_live_location_get_display_name:
 * @self: a #LatticeLiveLocation
 *
 * Returns: (nullable): their display name (plain text)
 */
const gchar *
lattice_live_location_get_display_name(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	return self->display_name;
}

/**
 * lattice_live_location_get_description:
 * @self: a #LatticeLiveLocation
 *
 * Returns: (nullable): the share's description (plain text)
 */
const gchar *
lattice_live_location_get_description(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	return self->description;
}

/**
 * lattice_live_location_get_started:
 * @self: a #LatticeLiveLocation
 *
 * Returns: when the share started (ms since the epoch)
 */
gint64
lattice_live_location_get_started(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), 0);
	return self->started_ms;
}

/**
 * lattice_live_location_get_expires:
 * @self: a #LatticeLiveLocation
 *
 * Returns: when the share stops on its own (ms since the epoch)
 */
gint64
lattice_live_location_get_expires(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), 0);
	return self->started_ms + self->duration_ms;
}

/**
 * lattice_live_location_get_own:
 * @self: a #LatticeLiveLocation
 *
 * Returns: whether it is the own user's share (which they may stop)
 */
gboolean
lattice_live_location_get_own(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), FALSE);
	return self->own;
}

/**
 * lattice_live_location_get_location:
 * @self: a #LatticeLiveLocation
 *
 * Returns: (transfer none) (nullable): the last position, or %NULL
 */
LatticeLocation *
lattice_live_location_get_location(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	return self->location;
}

/**
 * lattice_live_location_get_updated:
 * @self: a #LatticeLiveLocation
 *
 * Returns: when the last position was sent (ms since the epoch), or 0
 */
gint64
lattice_live_location_get_updated(
	LatticeLiveLocation *self
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), 0);
	return self->updated_ms;
}

/**
 * lattice_live_location_set_position:
 * @self: a #LatticeLiveLocation
 * @location: the new position
 * @updated_ms: when it was taken (ms since the epoch)
 *
 * For sources: a new position.  An older position than the one held is
 * ignored (beacons may arrive out of order).
 */
void
lattice_live_location_set_position(
	LatticeLiveLocation *self,
	LatticeLocation     *location,
	gint64               updated_ms
){
	g_return_if_fail(LATTICE_IS_LIVE_LOCATION(self));
	g_return_if_fail(LATTICE_IS_LOCATION(location));
	if (self->location != NULL && updated_ms < self->updated_ms)
		return;
	g_set_object(&self->location, location);
	self->updated_ms = updated_ms;
	g_object_notify_by_pspec(G_OBJECT(self), live_props[LIVE_PROP_LOCATION]);
}

/**
 * lattice_live_location_is_live_at:
 * @self: a #LatticeLiveLocation
 * @now_ms: the current time (ms since the epoch)
 *
 * Returns: whether the share still runs at @now_ms
 */
gboolean
lattice_live_location_is_live_at(
	LatticeLiveLocation *self,
	gint64               now_ms
){
	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), FALSE);
	return now_ms >= self->started_ms - 60000 && now_ms < self->started_ms + self->duration_ms;
}

/* "just now", "3 min", "2 h" */
static gchar *
span_text(
	gint64 ms
){
	gint64 minutes;

	minutes = ms / 60000;
	if (minutes < 1)
		return g_strdup("less than a minute");
	if (minutes < 60)
		return g_strdup_printf("%" G_GINT64_FORMAT " min", minutes);
	return g_strdup_printf("%" G_GINT64_FORMAT " h %" G_GINT64_FORMAT " min", minutes / 60, minutes % 60);
}

/**
 * lattice_live_location_describe:
 * @self: a #LatticeLiveLocation
 * @now_ms: the current time (ms since the epoch)
 *
 * The share as one line: "Alice Chen · Walking to the venue · updated 3
 * min ago · 12 min left", or "… · no position yet", or "… · ended".
 *
 * Returns: (transfer full): plain text
 */
gchar *
lattice_live_location_describe(
	LatticeLiveLocation *self,
	gint64               now_ms
){
	GString *s;

	g_return_val_if_fail(LATTICE_IS_LIVE_LOCATION(self), NULL);
	s = g_string_new(self->own ? "You" : (self->display_name != NULL ? self->display_name : self->user_id));
	if (self->description != NULL)
		g_string_append_printf(s, " · %s", self->description);
	if (self->location == NULL)
		g_string_append(s, " · no position yet");
	else if (now_ms - self->updated_ms < 60000)
		g_string_append(s, " · updated just now");
	else
	{
		g_autofree gchar *ago = span_text(now_ms - self->updated_ms);

		g_string_append_printf(s, " · updated %s ago", ago);
	}
	if (lattice_live_location_is_live_at(self, now_ms))
	{
		g_autofree gchar *left = span_text(self->started_ms + self->duration_ms - now_ms);

		g_string_append_printf(s, " · %s left", left);
	}
	else
		g_string_append(s, " · ended");
	return g_string_free(s, FALSE);
}
