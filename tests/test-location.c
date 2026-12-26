/* test-location.c - locations and live location: parsing, text, links, sends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeLocation parses geo: URIs strictly and what people type
 * ("lat,lon", "lat lon") with range checks, formats coordinates without
 * the locale, builds the geo: URI and the OpenStreetMap link (and never
 * touches the network), and cleans the sender's description.  Location
 * rows carry a LatticeLocation only for a valid URI.  The controller's
 * /location command and calls validate before anything leaves; against
 * the mock homeserver a synced location becomes a row, shares and live
 * shares leave as the right requests, and synced beacon_info state and
 * beacons become the room's live list.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define LOC_ROOM "!loc:mock.test"

/* ── parsing and text ────────────────────────────────────────────────── */

static void
test_geo_uri(void)
{
	g_autoptr(LatticeLocation) loc = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *coords = NULL;
	g_autofree gchar *map = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *huge = NULL;
	static const gchar *const bad[] = {
		"", "geo:", "geo:91,0", "geo:0,181", "geo:-90.0001,0", "geo:abc,def", "geo:1", "geo:1,2,3,4",
		"geo:1,2;crs=epsg:4326", "geo:1,2;u=-5", "http://example.org/1,2", "geo:nan,0", "geo:inf,0",
		"geo:1,2\n", "geo:1\x00,2", NULL
	};
	guint i;

	loc = lattice_location_new_from_geo_uri("geo:52.516275,13.377704;u=25", "Gate\x1b[31m \xe2\x80\xae\nsecond",
	                                        &error);
	g_assert_no_error(error);
	g_assert_cmpfloat_with_epsilon(lattice_location_get_latitude(loc), 52.516275, 1e-9);
	g_assert_cmpfloat_with_epsilon(lattice_location_get_longitude(loc), 13.377704, 1e-9);
	g_assert_cmpfloat_with_epsilon(lattice_location_get_uncertainty(loc), 25.0, 1e-9);
	/* the description: first line, no escapes or bidi overrides */
	g_assert_null(strchr(lattice_location_get_description(loc), '\x1b'));
	g_assert_null(strstr(lattice_location_get_description(loc), "\xe2\x80\xae"));
	g_assert_null(strstr(lattice_location_get_description(loc), "second"));
	coords = lattice_location_format_coordinates(loc);
	g_assert_cmpstr(coords, ==, "52.51628° N, 13.37770° E");
	map = lattice_location_dup_map_url(loc);
	g_assert_cmpstr(map, ==, "https://www.openstreetmap.org/?mlat=52.51628&mlon=13.37770#map=16/52.51628/13.37770");
	uri = lattice_location_dup_geo_uri(loc);
	g_assert_true(g_str_has_prefix(uri, "geo:52.516275,13.377704"));
	g_assert_nonnull(strstr(uri, "u=25"));
	line = lattice_location_describe(loc);
	g_assert_nonnull(strstr(line, "52.51628° N"));
	g_assert_nonnull(strstr(line, "±25 m"));
	g_clear_object(&loc);

	/* southern and western hemispheres, no accuracy, no description */
	loc = lattice_location_new_from_geo_uri("geo:-33.8568,-151.2153", NULL, &error);
	g_assert_no_error(error);
	g_clear_pointer(&coords, g_free);
	coords = lattice_location_format_coordinates(loc);
	g_assert_cmpstr(coords, ==, "33.85680° S, 151.21530° W");
	g_assert_cmpfloat(lattice_location_get_uncertainty(loc), <, 0.0);
	g_assert_null(lattice_location_get_description(loc));
	g_clear_object(&loc);

	for (i = 0; bad[i] != NULL; i++)
	{
		g_assert_null(lattice_location_new_from_geo_uri(bad[i], NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	g_assert_null(lattice_location_new_from_geo_uri(NULL, NULL, &error));
	g_clear_error(&error);
	huge = g_strdup_printf("geo:1,2;x=%0*d", LATTICE_LOCATION_MAX_INPUT, 0);
	g_assert_null(lattice_location_new_from_geo_uri(huge, NULL, &error));
	g_clear_error(&error);
}

static void
test_manual(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_text = g_strnfill(LATTICE_LOCATION_MAX_INPUT + 1, '1');
	static const gchar *const good[] = {
		"52.52,13.405", " 52.52 , 13.405 ", "52.52 13.405", "-33.8568,-151.2153", "+1.5,+2.5", "90,180",
		"geo:1,2", NULL
	};
	static const gchar *const bad[] = {
		"", "52.52", "52.52,", ",13", "1,2,3", "91,0", "0,181", "-90.5,0", "abc,def", "1e2,3", "0x10,3",
		"inf,0", "nan,0", "1,,2", "1;2", "1..2,3", "--1,2", "1,2 extra", "\xff,\xfe", NULL
	};
	guint i;

	for (i = 0; good[i] != NULL; i++)
	{
		g_autoptr(LatticeLocation) loc = lattice_location_parse_coordinates(good[i], NULL, &error);

		g_assert_no_error(error);
		g_assert_nonnull(loc);
	}
	{
		g_autoptr(LatticeLocation) loc = lattice_location_parse_coordinates("52.52, 13.405", "Berlin", &error);

		g_assert_cmpfloat_with_epsilon(lattice_location_get_latitude(loc), 52.52, 1e-9);
		g_assert_cmpfloat_with_epsilon(lattice_location_get_longitude(loc), 13.405, 1e-9);
		g_assert_cmpstr(lattice_location_get_description(loc), ==, "Berlin");
	}
	for (i = 0; bad[i] != NULL; i++)
	{
		g_assert_null(lattice_location_parse_coordinates(bad[i], NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}
	g_assert_null(lattice_location_parse_coordinates(NULL, NULL, &error));
	g_clear_error(&error);
	g_assert_null(lattice_location_parse_coordinates(long_text, NULL, &error));
	g_clear_error(&error);
	g_assert_null(lattice_location_new(0.0, 200.0, -1, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
}

static void
test_row_and_live_model(void)
{
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeEventData) good = NULL;
	g_autoptr(LatticeEventData) bad = NULL;
	g_autoptr(LatticeLiveLocation) share = NULL;
	g_autoptr(LatticeLocation) older = NULL;
	g_autoptr(LatticeLocation) newer = NULL;
	g_autofree gchar *line = NULL;
	LatticeTimelineItem *item;
	gint64 now;

	good = lattice_event_data_new("$l1", "@bob:mock.test", 1000, LATTICE_TIMELINE_ITEM_KIND_LOCATION);
	lattice_event_data_set_body(good, "Lunch here", NULL);
	lattice_event_data_set_geo_uri(good, "geo:48.8584,2.2945");
	lattice_timeline_model_append_event(timeline, good);
	bad = lattice_event_data_new("$l2", "@bob:mock.test", 2000, LATTICE_TIMELINE_ITEM_KIND_LOCATION);
	lattice_event_data_set_body(bad, "Broken", NULL);
	lattice_event_data_set_geo_uri(bad, "geo:999,999");
	lattice_timeline_model_append_event(timeline, bad);
	item = lattice_timeline_model_lookup(timeline, "$l1", NULL);
	g_assert_nonnull(lattice_timeline_item_get_location(item));
	g_assert_cmpstr(lattice_location_get_description(lattice_timeline_item_get_location(item)), ==, "Lunch here");
	item = lattice_timeline_model_lookup(timeline, "$l2", NULL);
	g_assert_null(lattice_timeline_item_get_location(item));

	/* a live share: positions newest-first, age and time left */
	now = 10 * 60 * 60 * 1000;
	share = lattice_live_location_new("$share", "@bob:mock.test", "Bob\x07", "Walking", now - 10 * 60 * 1000,
	                                  30 * 60 * 1000, FALSE);
	g_assert_cmpstr(lattice_live_location_get_display_name(share), ==, "Bob");
	line = lattice_live_location_describe(share, now);
	g_assert_cmpstr(line, ==, "Bob · Walking · no position yet · 20 min left");
	g_clear_pointer(&line, g_free);
	newer = lattice_location_new(1.0, 2.0, -1, NULL, NULL);
	older = lattice_location_new(3.0, 4.0, -1, NULL, NULL);
	lattice_live_location_set_position(share, newer, now - 3 * 60 * 1000);
	lattice_live_location_set_position(share, older, now - 5 * 60 * 1000);
	g_assert_true(lattice_live_location_get_location(share) == newer);
	line = lattice_live_location_describe(share, now);
	g_assert_cmpstr(line, ==, "Bob · Walking · updated 3 min ago · 20 min left");
	g_clear_pointer(&line, g_free);
	g_assert_true(lattice_live_location_is_live_at(share, now));
	g_assert_false(lattice_live_location_is_live_at(share, now + 21 * 60 * 1000));
	line = lattice_live_location_describe(share, now + 21 * 60 * 1000);
	g_assert_true(g_str_has_suffix(line, "ended"));
	g_assert_cmpint(lattice_live_location_get_expires(share), ==, now + 20 * 60 * 1000);
}

/* ── the controller ──────────────────────────────────────────────────── */

typedef struct
{
	guint                  calls;
	LatticeLocationAction  action;
	gdouble                lat;
	gchar                 *description;
	gint64                 duration;
	gboolean               had_location;
} LocSpy;

static gboolean
on_location_spy(
	LatticeChatController *controller,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms,
	gpointer               user_data
){
	LocSpy *spy;

	(void)controller;
	spy = user_data;
	spy->calls++;
	spy->action = action;
	spy->had_location = location != NULL;
	spy->lat = (location != NULL) ? lattice_location_get_latitude(location) : 0.0;
	g_free(spy->description);
	spy->description = g_strdup(description);
	spy->duration = duration_ms;
	return TRUE;
}

static void
test_controller(void)
{
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	LocSpy spy = { 0 };

	controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);
	g_assert_false(lattice_chat_controller_send_text(controller, "/location 1,2", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_signal_connect(controller, "location", G_CALLBACK(on_location_spy), &spy);

	g_assert_true(lattice_chat_controller_send_text(controller, "/location 52.52, 13.405 Brandenburg Gate", &feedback,
	                                                &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.action, ==, LATTICE_LOCATION_ACTION_SHARE);
	g_assert_cmpfloat_with_epsilon(spy.lat, 52.52, 1e-9);
	g_assert_cmpstr(spy.description, ==, "Brandenburg Gate");
	g_assert_true(lattice_chat_controller_send_text(controller, "/location geo:1,2;u=5", NULL, &error));
	g_assert_cmpfloat_with_epsilon(spy.lat, 1.0, 1e-9);
	g_assert_true(lattice_chat_controller_send_text(controller, "/location live 15 On my way", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.action, ==, LATTICE_LOCATION_ACTION_START_LIVE);
	g_assert_cmpint(spy.duration, ==, 15 * 60 * 1000);
	g_assert_cmpstr(spy.description, ==, "On my way");
	g_assert_true(lattice_chat_controller_send_text(controller, "/location update -1.5,2", NULL, &error));
	g_assert_cmpuint(spy.action, ==, LATTICE_LOCATION_ACTION_UPDATE_LIVE);
	g_assert_cmpfloat_with_epsilon(spy.lat, -1.5, 1e-9);
	g_assert_true(lattice_chat_controller_send_text(controller, "/location stop", NULL, &error));
	g_assert_cmpuint(spy.action, ==, LATTICE_LOCATION_ACTION_STOP_LIVE);
	g_assert_cmpuint(spy.calls, ==, 5);

	/* refused before anything leaves */
#define REFUSED(cmd) \
	G_STMT_START { \
		g_assert_false(lattice_chat_controller_send_text(controller, cmd, NULL, &error)); \
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID); \
		g_clear_error(&error); \
	} G_STMT_END
	REFUSED("/location");
	REFUSED("/location here");
	REFUSED("/location 91,0");
	REFUSED("/location 0,200 nowhere");
	REFUSED("/location live");
	REFUSED("/location live 0");
	REFUSED("/location live 99999");
	REFUSED("/location update");
	REFUSED("/location update 1");
#undef REFUSED
	g_assert_cmpuint(spy.calls, ==, 5);
	g_free(spy.description);
}

/* A position waits for the decision about unverified sessions like text;
 * ending a live share never does. */
static void
test_unverified(void)
{
	static const gchar *const refused[] = { "/location 1,2 Home", "/location live 15", "/location update 1,2" };
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	LocSpy spy = { 0 };
	guint i;

	controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);
	g_signal_connect(controller, "location", G_CALLBACK(on_location_spy), &spy);
	lattice_chat_controller_set_unverified(controller, "@bob|PHONE", "1 session is not verified");
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_assert_false(lattice_chat_controller_send_text(controller, refused[i], NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_clear_error(&error);
	}
	g_assert_cmpuint(spy.calls, ==, 0);
	g_assert_true(lattice_chat_controller_send_text(controller, "/location stop", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.calls, ==, 1);
	g_assert_cmpuint(spy.action, ==, LATTICE_LOCATION_ACTION_STOP_LIVE);

	lattice_chat_controller_accept_unverified(controller);
	g_assert_cmpuint(spy.calls, ==, 1);
	g_assert_true(lattice_chat_controller_send_text(controller, refused[0], NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.calls, ==, 2);
	g_assert_cmpstr(spy.description, ==, "Home");
	g_free(spy.description);
}

/* ── the bridge, against the mock homeserver ─────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

static gchar *
initial_sync(void)
{
	gint64 now;

	now = g_get_real_time() / 1000;
	return g_strdup_printf(
		"{\"next_batch\":\"s1\",\"rooms\":{\"join\":{\"" LOC_ROOM "\":{"
		"\"state\":{\"events\":["
		"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$c\","
		"\"origin_server_ts\":1,\"content\":{\"creator\":\"@bob:mock.test\",\"room_version\":\"11\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\","
		"\"event_id\":\"$m1\",\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}},"
		"{\"type\":\"m.room.member\",\"state_key\":\"@bob:mock.test\",\"sender\":\"@bob:mock.test\","
		"\"event_id\":\"$m2\",\"origin_server_ts\":3,\"content\":{\"membership\":\"join\",\"displayname\":\"Bob\"}}"
		"]},\"timeline\":{\"events\":["
		"{\"type\":\"m.room.message\",\"event_id\":\"$loc\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":10,"
		"\"content\":{\"msgtype\":\"m.location\",\"body\":\"Eiffel Tower\",\"geo_uri\":\"geo:48.8584,2.2945\"}},"
		"{\"type\":\"m.room.message\",\"event_id\":\"$badloc\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":11,"
		"\"content\":{\"msgtype\":\"m.location\",\"body\":\"Nowhere\",\"geo_uri\":\"https://evil.example/x\"}},"
		"{\"type\":\"m.beacon_info\",\"state_key\":\"@bob:mock.test\",\"event_id\":\"$bi\",\"sender\":"
		"\"@bob:mock.test\",\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":{\"description\":\"Bob walking\","
		"\"live\":true,\"timeout\":600000,\"m.ts\":%" G_GINT64_FORMAT ",\"m.asset\":{\"type\":\"m.self\"}}},"
		"{\"type\":\"m.beacon\",\"event_id\":\"$b1\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":%"
		G_GINT64_FORMAT ",\"content\":{\"m.relates_to\":{\"rel_type\":\"m.reference\",\"event_id\":\"$bi\"},"
		"\"m.location\":{\"uri\":\"geo:51.5,-0.12\"},\"m.ts\":%" G_GINT64_FORMAT "}}"
		"],\"limited\":false}}}}}", now - 1000, now - 1000, now - 500, now - 500);
}

static void
fixture_init(
	Fixture *f
){
	LatticeAccountManager *manager;
	g_autofree gchar *sync = initial_sync();

	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(f->th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
	th_settle(f->account);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

static void
test_bridge(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeChatController *controller;
	GListModel *live;
	g_autoptr(LatticeLiveLocation) share = NULL;
	g_autoptr(LatticeLocation) here = NULL;
	g_autoptr(GError) error = NULL;
	const MockRequest *request;
	guint before;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, LOC_ROOM);
	item = lattice_timeline_model_lookup(timeline, "$loc", NULL);
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_LOCATION);
	g_assert_nonnull(lattice_timeline_item_get_location(item));
	g_assert_cmpfloat_with_epsilon(lattice_location_get_latitude(lattice_timeline_item_get_location(item)), 48.8584,
	                               1e-9);
	/* an invalid URI draws no location (the body only) */
	item = lattice_timeline_model_lookup(timeline, "$badloc", NULL);
	if (item != NULL)
		g_assert_null(lattice_timeline_item_get_location(item));
	/* beacons are not rows */
	g_assert_null(lattice_timeline_model_lookup(timeline, "$b1", NULL));

	/* the live list: Bob's share with his last position */
	live = lattice_app_get_live_locations(f.app, LOC_ROOM);
	g_assert_nonnull(live);
	g_assert_cmpuint(g_list_model_get_n_items(live), ==, 1);
	share = g_list_model_get_item(live, 0);
	g_assert_cmpstr(lattice_live_location_get_user_id(share), ==, "@bob:mock.test");
	g_assert_cmpstr(lattice_live_location_get_description(share), ==, "Bob walking");
	g_assert_false(lattice_live_location_get_own(share));
	g_assert_nonnull(lattice_live_location_get_location(share));
	g_assert_cmpfloat_with_epsilon(lattice_location_get_latitude(lattice_live_location_get_location(share)), 51.5,
	                               1e-9);

	/* a later beacon moves it */
	{
		g_autofree gchar *body = g_strdup_printf(
			"{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" LOC_ROOM "\":{\"timeline\":{\"events\":["
			"{\"type\":\"m.beacon\",\"event_id\":\"$b2\",\"sender\":\"@bob:mock.test\",\"origin_server_ts\":%"
			G_GINT64_FORMAT ",\"content\":{\"m.relates_to\":{\"rel_type\":\"m.reference\",\"event_id\":\"$bi\"},"
			"\"m.location\":{\"uri\":\"geo:51.6,-0.12\"},\"m.ts\":%" G_GINT64_FORMAT "}}]}}}}}",
			g_get_real_time() / 1000, g_get_real_time() / 1000);

		th_push_sync(f.th, TH_ALICE_TOKEN, body);
		TH_WAIT_UNTIL(lattice_location_get_latitude(lattice_live_location_get_location(share)) > 51.55);
	}

	/* share a pin: an m.room.message m.location with the geo: URI */
	controller = lattice_app_get_chat_controller(f.app, LOC_ROOM);
	before = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/send/m.room.message/");
	g_assert_true(lattice_chat_controller_send_text(controller, "/location 52.52,13.405 Gate", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/send/m.room.message/") >
	              before);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/send/m.room.message/");
	g_assert_nonnull(strstr(request->body, "\"m.location\""));
	g_assert_nonnull(strstr(request->body, "geo:52.52"));
	g_assert_nonnull(strstr(request->body, "Gate"));

	/* start a live share with a first position, then stop it */
	here = lattice_location_new(10.0, 20.0, -1, NULL, NULL);
	g_assert_true(lattice_chat_controller_start_live_location(controller, "Mine", 60 * 60 * 1000, here, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/state/") >= 1);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/state/");
	g_assert_nonnull(strstr(request->path, "beacon_info"));
	g_assert_nonnull(strstr(request->path, "@alice:mock.test"));
	g_assert_nonnull(strstr(request->body, "\"live\":true"));
	g_assert_nonnull(strstr(request->body, "\"timeout\":3600000"));
	/* the first position goes out as a beacon referencing the share */
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/send/") > before + 1);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/send/");
	g_assert_nonnull(strstr(request->path, "beacon"));
	g_assert_nonnull(strstr(request->body, "geo:10"));
	/* the server echoes our share back; it shows as our own, then stops */
	{
		gint64 now = g_get_real_time() / 1000;
		g_autofree gchar *body = g_strdup_printf(
			"{\"next_batch\":\"s3\",\"rooms\":{\"join\":{\"" LOC_ROOM "\":{\"timeline\":{\"events\":["
			"{\"type\":\"org.matrix.msc3672.beacon_info\",\"state_key\":\"@alice:mock.test\",\"event_id\":"
			"\"$mine\",\"sender\":\"@alice:mock.test\",\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":"
			"{\"description\":\"Mine\",\"live\":true,\"timeout\":3600000,\"org.matrix.msc3488.ts\":%"
			G_GINT64_FORMAT "}}]}}}}}", now, now);

		th_push_sync(f.th, TH_ALICE_TOKEN, body);
		TH_WAIT_UNTIL(g_list_model_get_n_items(live) == 2);
	}
	g_assert_true(lattice_chat_controller_stop_live_location(controller, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/state/") >= 2);
	request = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" LOC_ROOM "/state/");
	g_assert_nonnull(strstr(request->body, "\"live\":false"));

	/* no map was ever fetched: nothing but the homeserver was asked */
	g_assert_null(th_last_prefix(f.th, "GET", "/tile"));
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/media"), ==, 0);
	fixture_clear(&f);
}

/* ── the demo ────────────────────────────────────────────────────────── */

static void
test_demo(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeTimelineItem *item;
	GListModel *live;
	g_autoptr(GError) error = NULL;
	guint n;

	lattice_app_activate_demo(app);
	timeline = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	item = lattice_timeline_model_lookup(timeline, "$dev-location", NULL);
	g_assert_nonnull(item);
	g_assert_nonnull(lattice_timeline_item_get_location(item));
	live = lattice_app_get_live_locations(app, LATTICE_DEMO_ROOM_ID);
	n = g_list_model_get_n_items(live);
	g_assert_cmpuint(n, >=, 1);
	controller = lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID);
	g_assert_true(lattice_chat_controller_send_text(controller, "/location live 30 Testing", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(live), ==, n + 1);
	g_assert_true(lattice_chat_controller_send_text(controller, "/location update 1,2", NULL, &error));
	g_assert_true(lattice_chat_controller_send_text(controller, "/location stop", NULL, &error));
	g_assert_cmpuint(g_list_model_get_n_items(live), ==, n);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/location/geo-uri", test_geo_uri);
	g_test_add_func("/location/manual", test_manual);
	g_test_add_func("/location/unverified", test_unverified);
	g_test_add_func("/location/row-and-live-model", test_row_and_live_model);
	g_test_add_func("/location/controller", test_controller);
	g_test_add_func("/location/bridge", test_bridge);
	g_test_add_func("/location/demo", test_demo);
	return g_test_run();
}
