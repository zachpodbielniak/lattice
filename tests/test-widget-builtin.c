/* test-widget-builtin.c - the built-in LQL and Matrix widgets
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On the offline demo, through the app's registry:
 *
 *   - the built-in types are there, with their contexts;
 *   - lql.query: the default query, every display, here() as the room in
 *     a room's sidebar and NULL on a dashboard (and here() reaching the
 *     same rows as the room's id written out), a query that does not
 *     parse becoming the widget's error;
 *   - lql.saved: by name, and an unknown name;
 *   - matrix.inbox / mentions / invites / stats / calls agreeing with the
 *     room list; marking a room read redraws a visible inbox by itself
 *     (the provider's ::invalidated), while a hidden one stays as it was;
 *   - matrix.polls: the showcase room's polls, newest first, opening the
 *     poll; matrix.files; matrix.room-widgets (none in the demo);
 *   - the default dashboard drawn with real data;
 *   - lattice_widget_expand_matrix_url(): variables escaped, unknown ones
 *     kept, the longest name, refused results.
 */

#include <lattice.h>
#include <string.h>

/* runs the main loop until @w leaves LOADING / IDLE (or 10 s) */
static void
settle(
	LatticeWidgetInstance *w
){
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while ((lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_LOADING ||
	        lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_IDLE) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

static void
spin(
	guint ms
){
	gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
}

/* a widget of @type for @room_id (NULL: a dashboard), drawn once */
static LatticeWidgetInstance *
draw(
	LatticeApp  *app,
	const gchar *type,
	const gchar *room_id,
	const gchar *key,
	const gchar *value,
	const gchar *key2,
	const gchar *value2
){
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *w;

	if (key != NULL)
		g_hash_table_insert(config, (gpointer)key, (gpointer)value);
	if (key2 != NULL)
		g_hash_table_insert(config, (gpointer)key2, (gpointer)value2);
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(app), type, room_id, config, &error);
	g_assert_no_error(error);
	lattice_widget_instance_refresh(w);
	settle(w);
	return w;
}

static LatticeApp *
demo_app(
	LatticeConfig *config
){
	LatticeApp *app = lattice_app_new(config);

	lattice_app_activate_demo(app);
	return app;
}

static void
test_types(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	LatticeWidgetRegistry *registry = lattice_app_get_widget_registry(app);
	static const gchar * const dashboard[] = { "lql.query", "lql.saved", "matrix.inbox", "matrix.mentions",
	                                           "matrix.invites", "matrix.stats", "matrix.calls", "matrix.files",
	                                           NULL };
	static const gchar * const room_only[] = { "matrix.polls", "matrix.room-widgets", NULL };
	guint i;

	g_assert_true(lattice_app_get_widget_registry(app) == registry);
	for (i = 0; dashboard[i] != NULL; i++)
	{
		LatticeWidgetType *type = lattice_widget_registry_lookup_type(registry, dashboard[i]);

		g_assert_nonnull(type);
		g_assert_true(lattice_widget_type_get_contexts(type) & LATTICE_WIDGET_CONTEXT_DASHBOARD);
		g_assert_cmpstr(lattice_widget_type_get_source(type), ==, "Built in");
		g_assert_nonnull(lattice_widget_type_get_icon(type));
	}
	for (i = 0; room_only[i] != NULL; i++)
		g_assert_cmpint(lattice_widget_type_get_contexts(lattice_widget_registry_lookup_type(registry, room_only[i])),
		                ==, LATTICE_WIDGET_CONTEXT_ROOM);
	/* LQL and files work in a room too */
	g_assert_true(lattice_widget_type_get_contexts(lattice_widget_registry_lookup_type(registry, "lql.query")) &
	              LATTICE_WIDGET_CONTEXT_ROOM);
	g_assert_true(lattice_widget_type_get_contexts(lattice_widget_registry_lookup_type(registry, "matrix.files")) &
	              LATTICE_WIDGET_CONTEXT_ROOM);
}

/* ── LQL ─────────────────────────────────────────────────────────────── */

static void
test_lql(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	g_autoptr(LatticeWidgetInstance) def = NULL;
	g_autoptr(LatticeWidgetInstance) in_room = NULL;
	g_autoptr(LatticeWidgetInstance) by_id = NULL;
	g_autoptr(LatticeWidgetInstance) nowhere = NULL;
	g_autoptr(LatticeWidgetInstance) chart = NULL;
	g_autoptr(LatticeWidgetInstance) list = NULL;
	g_autoptr(LatticeWidgetInstance) bad = NULL;
	g_autofree gchar *literal = g_strdup_printf("messages | filter room_id == \"%s\" | summarize n = count()",
	                                           LATTICE_DEMO_ROOM_ID);
	LatticeWidgetData *data;

	/* the default query: a table of unread rooms (or nothing) */
	def = draw(app, "lql.query", NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(def), ==, LATTICE_WIDGET_STATE_READY);
	data = lattice_widget_instance_get_data(def);
	g_assert_true(lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_TABLE ||
	              lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_EMPTY);

	/* here(): the room in a sidebar, the same rows as its id written out */
	in_room = draw(app, "lql.query", LATTICE_DEMO_ROOM_ID, "query",
	               "messages | filter room_id == here() | summarize n = count()", NULL, NULL);
	by_id = draw(app, "lql.query", NULL, "query", literal, NULL, NULL);
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(in_room)), ==,
	                LATTICE_WIDGET_DATA_STAT);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(in_room)), ==,
	                lattice_widget_data_get_text(lattice_widget_instance_get_data(by_id)));
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(in_room)), !=, "0");
	/* on a dashboard here() is NULL: nothing matches */
	nowhere = draw(app, "lql.query", NULL, "query", "messages | filter room_id == here() | summarize n = count()",
	               NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(nowhere), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_true(lattice_widget_data_get_kind(lattice_widget_instance_get_data(nowhere)) == LATTICE_WIDGET_DATA_EMPTY ||
	              g_strcmp0(lattice_widget_data_get_text(lattice_widget_instance_get_data(nowhere)), "0") == 0);

	/* displays */
	chart = draw(app, "lql.query", LATTICE_DEMO_ROOM_ID, "query",
	             "messages | filter room_id == here() | summarize n = count(), by: {sender_name} | sort n DESC"
	             " | chart hbar, x: sender_name, y: n", "display", "auto");
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(chart)), ==,
	                LATTICE_WIDGET_DATA_CHART);
	list = draw(app, "lql.query", NULL, "query", "rooms | fields name, topic", "display", "list");
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(list)), ==,
	                LATTICE_WIDGET_DATA_LIST);

	/* a query that does not parse: the widget's error, never a crash */
	bad = draw(app, "lql.query", NULL, "query", "messages | filter (", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(bad), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_nonnull(lattice_widget_instance_get_error(bad));
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(bad)), ==, LATTICE_WIDGET_DATA_ERROR);
}

static void
test_lql_saved(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	g_autoptr(LatticeWidgetInstance) saved = NULL;
	g_autoptr(LatticeWidgetInstance) missing = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_query_engine_save(lattice_app_get_query_engine(app), "room count",
	                                        "rooms | summarize n = count()", &error));
	g_assert_no_error(error);
	saved = draw(app, "lql.saved", NULL, "name", "room count", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(saved), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(saved)), ==,
	                LATTICE_WIDGET_DATA_STAT);
	missing = draw(app, "lql.saved", NULL, "name", "nope", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(missing), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_nonnull(strstr(lattice_widget_instance_get_error(missing), "nope"));
}

/* ── the room list ───────────────────────────────────────────────────── */

/* rooms (not spaces) of the list that satisfy @what */
static guint
count_rooms(
	LatticeApp *app,
	gint        what
){
	GListModel *rooms = G_LIST_MODEL(lattice_app_get_rooms(app));
	guint n = g_list_model_get_n_items(rooms);
	guint count = 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(GObject) object = g_list_model_get_item(rooms, i);
		LatticeRoomListItem *room;
		LatticeRoomFlags flags;

		if (!LATTICE_IS_ROOM_LIST_ITEM(object))
			continue;
		room = LATTICE_ROOM_LIST_ITEM(object);
		flags = lattice_room_list_item_get_flags(room);
		if ((flags & LATTICE_ROOM_FLAGS_SPACE) != 0)
			continue;
		if (what == 0 && (flags & LATTICE_ROOM_FLAGS_INVITE) == 0 && lattice_room_list_item_get_unread_count(room) > 0)
			count++;
		else if (what == 1 && (flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
			count++;
		else if (what == 2 && (flags & LATTICE_ROOM_FLAGS_INVITE) == 0 &&
		         lattice_room_list_item_get_highlight_count(room) > 0)
			count++;
	}
	return count;
}

static void
test_room_list_widgets(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	g_autoptr(LatticeWidgetInstance) inbox = NULL;
	g_autoptr(LatticeWidgetInstance) hidden = NULL;
	g_autoptr(LatticeWidgetInstance) invites = NULL;
	g_autoptr(LatticeWidgetInstance) mentions = NULL;
	g_autoptr(LatticeWidgetInstance) stats = NULL;
	g_autoptr(LatticeWidgetInstance) calls = NULL;
	LatticeWidgetData *data;
	LatticeWidgetItem *first;
	guint unread = count_rooms(app, 0);
	guint n_invites = count_rooms(app, 1);
	guint n_mentions = count_rooms(app, 2);
	guint n;
	gint64 until;

	g_assert_cmpuint(unread, >, 0);
	inbox = draw(app, "matrix.inbox", NULL, "limit", "50", NULL, NULL);
	data = lattice_widget_instance_get_data(inbox);
	g_assert_cmpint(lattice_widget_data_get_kind(data), ==, LATTICE_WIDGET_DATA_LIST);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, unread);
	first = lattice_widget_data_get_item(data, 0);
	g_assert_nonnull(lattice_widget_item_get_badge(first));
	g_assert_cmpint(lattice_widget_action_get_kind(lattice_widget_item_get_action(first)), ==,
	                LATTICE_WIDGET_ACTION_OPEN_ROOM);
	/* a limit cuts, and says how many more */
	if (unread > 1)
	{
		g_autoptr(LatticeWidgetInstance) one = draw(app, "matrix.inbox", NULL, "limit", "1", NULL, NULL);

		g_assert_cmpuint(lattice_widget_data_get_n_items(lattice_widget_instance_get_data(one)), ==, 1);
		g_assert_nonnull(lattice_widget_data_get_footer(lattice_widget_instance_get_data(one)));
	}

	invites = draw(app, "matrix.invites", NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpuint(n_invites == 0 ? 0 : lattice_widget_data_get_n_items(lattice_widget_instance_get_data(invites)),
	                 ==, n_invites);
	mentions = draw(app, "matrix.mentions", NULL, NULL, NULL, NULL, NULL);
	if (n_mentions == 0)
		g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(mentions)), ==,
		                LATTICE_WIDGET_DATA_EMPTY);
	stats = draw(app, "matrix.stats", NULL, NULL, NULL, NULL, NULL);
	data = lattice_widget_instance_get_data(stats);
	g_assert_cmpint(lattice_widget_data_get_kind(data), ==, LATTICE_WIDGET_DATA_KEY_VALUE);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), ==, 6);
	{
		g_autofree gchar *want = g_strdup_printf("%u", unread);

		g_assert_cmpstr(lattice_widget_item_get_title(lattice_widget_data_get_item(data, 2)), ==, "Unread");
		g_assert_cmpstr(lattice_widget_item_get_value(lattice_widget_data_get_item(data, 2)), ==, want);
	}
	calls = draw(app, "matrix.calls", NULL, NULL, NULL, NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(calls), ==, LATTICE_WIDGET_STATE_READY);

	/* marking a room read: a visible inbox redraws by itself, a hidden one does not */
	hidden = draw(app, "matrix.inbox", NULL, "limit", "50", NULL, NULL);
	lattice_widget_instance_set_visible(inbox, TRUE);
	settle(inbox);
	n = lattice_widget_data_get_n_items(lattice_widget_instance_get_data(inbox));
	lattice_app_mark_read(app, lattice_widget_action_get_room_id(lattice_widget_item_get_action(
		lattice_widget_data_get_item(lattice_widget_instance_get_data(inbox), 0))));
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (lattice_widget_data_get_n_items(lattice_widget_instance_get_data(inbox)) == n &&
	       g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(lattice_widget_data_get_n_items(lattice_widget_instance_get_data(inbox)), ==, n - 1);
	spin(1500);
	g_assert_cmpuint(lattice_widget_data_get_n_items(lattice_widget_instance_get_data(hidden)), ==, n);
}

/* ── polls, files, room widgets ──────────────────────────────────────── */

static void
test_room_pages(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	g_autoptr(LatticeWidgetInstance) polls = NULL;
	g_autoptr(LatticeWidgetInstance) files = NULL;
	g_autoptr(LatticeWidgetInstance) all_files = NULL;
	g_autoptr(LatticeWidgetInstance) widgets = NULL;
	g_autoptr(LatticeRoomSidebar) sidebar = NULL;
	g_autoptr(LatticeWidgetInstance) page = NULL;
	LatticeWidgetData *data;
	LatticeWidgetAction *action;
	guint i;

	polls = draw(app, "matrix.polls", LATTICE_DEMO_ROOM_ID, NULL, NULL, NULL, NULL);
	data = lattice_widget_instance_get_data(polls);
	g_assert_cmpint(lattice_widget_data_get_kind(data), ==, LATTICE_WIDGET_DATA_LIST);
	g_assert_cmpuint(lattice_widget_data_get_n_items(data), >, 0);
	for (i = 0; i < lattice_widget_data_get_n_items(data); i++)
	{
		LatticeWidgetItem *row = lattice_widget_data_get_item(data, i);

		g_assert_true(g_strcmp0(lattice_widget_item_get_badge(row), "open") == 0 ||
		              g_strcmp0(lattice_widget_item_get_badge(row), "ended") == 0);
		if (i > 0)
			g_assert_cmpint(lattice_widget_item_get_time(row), <=,
			                lattice_widget_item_get_time(lattice_widget_data_get_item(data, i - 1)));
	}
	action = lattice_widget_item_get_action(lattice_widget_data_get_item(data, 0));
	g_assert_cmpint(lattice_widget_action_get_kind(action), ==, LATTICE_WIDGET_ACTION_OPEN_EVENT);
	g_assert_cmpstr(lattice_widget_action_get_room_id(action), ==, LATTICE_DEMO_ROOM_ID);

	files = draw(app, "matrix.files", LATTICE_DEMO_ROOM_ID, NULL, NULL, NULL, NULL);
	all_files = draw(app, "matrix.files", NULL, "limit", "50", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(files), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpint(lattice_widget_instance_get_state(all_files), ==, LATTICE_WIDGET_STATE_READY);
	data = lattice_widget_instance_get_data(all_files);
	if (lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_LIST)
	{
		/* the room's files are some of all files */
		g_assert_cmpuint(lattice_widget_data_get_n_items(data), >=,
		                 lattice_widget_data_get_kind(lattice_widget_instance_get_data(files)) == LATTICE_WIDGET_DATA_LIST
		                 ? lattice_widget_data_get_n_items(lattice_widget_instance_get_data(files)) : 0);
		g_assert_nonnull(lattice_widget_item_get_icon(lattice_widget_data_get_item(data, 0)));
	}

	/* the demo's rooms have no m.widget state */
	widgets = draw(app, "matrix.room-widgets", LATTICE_DEMO_ROOM_ID, NULL, NULL, NULL, NULL);
	g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(widgets)), ==,
	                LATTICE_WIDGET_DATA_EMPTY);

	/* the sidebar's pages are these widgets */
	sidebar = lattice_room_sidebar_new(app, LATTICE_DEMO_ROOM_ID);
	page = lattice_room_sidebar_create_page_widget(sidebar, LATTICE_ROOM_SIDEBAR_ENTRY_POLLS);
	g_assert_nonnull(page);
	g_assert_cmpstr(lattice_widget_instance_get_type_id(page), ==, "matrix.polls");
	g_assert_cmpstr(lattice_widget_instance_get_room_id(page), ==, LATTICE_DEMO_ROOM_ID);
}

static void
test_pin_query(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	LatticeDashboard *dashboard = lattice_app_get_dashboard(app);
	LatticeDashboardBoard *board = lattice_dashboard_get_active(dashboard);
	guint before = g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board));
	g_autofree gchar *long_title = g_strnfill(LATTICE_WIDGET_TITLE_MAX + 1, 't');
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *w;

	w = lattice_dashboard_pin_query(dashboard, "  rooms | summarize n = count()\n", "Rooms", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_widget_instance_get_type_id(w), ==, "lql.query");
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "query"), ==, "rooms | summarize n = count()");
	g_assert_cmpstr(lattice_widget_instance_get_config(w, "display"), ==, "auto");
	g_assert_cmpstr(lattice_widget_instance_get_title(w), ==, "Rooms");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)), ==, before + 1);
	g_assert_true(lattice_dashboard_get_dirty(dashboard));
	/* nothing to pin; a title too long changes nothing */
	g_assert_null(lattice_dashboard_pin_query(dashboard, "   ", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_dashboard_pin_query(dashboard, "rooms", long_title, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)), ==, before + 1);
}

static void
test_default_dashboard(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = demo_app(config);
	LatticeDashboard *dashboard = lattice_app_get_dashboard(app);
	GListModel *widgets = lattice_dashboard_board_get_widgets(lattice_dashboard_get_active(dashboard));
	GListModel *sidebar = lattice_dashboard_get_room_widgets(dashboard, LATTICE_DEMO_ROOM_ID);
	guint n = g_list_model_get_n_items(widgets);
	guint i;

	g_assert_false(lattice_dashboard_get_synced(dashboard));
	/* every default widget has a type here, and draws */
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

		g_assert_nonnull(lattice_widget_instance_get_widget_type(w));
		lattice_widget_instance_set_visible(w, TRUE);
		settle(w);
		g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
		lattice_widget_instance_set_visible(w, FALSE);
	}
	/* the default sidebar widget: a chart of who talks here */
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(sidebar, 0);

		lattice_widget_instance_set_visible(w, TRUE);
		settle(w);
		g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
		g_assert_cmpint(lattice_widget_data_get_kind(lattice_widget_instance_get_data(w)), ==,
		                LATTICE_WIDGET_DATA_CHART);
		lattice_widget_instance_set_visible(w, FALSE);
	}
}

/* ── m.widget URLs ───────────────────────────────────────────────────── */

static void
test_expand_url(void)
{
	g_autoptr(GHashTable) values = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *jitsi = NULL;
	g_autofree gchar *unknown = NULL;
	g_autofree gchar *longest = NULL;
	g_autofree gchar *hostile = NULL;

	g_hash_table_insert(values, "matrix_user_id", "@alice:example.org");
	g_hash_table_insert(values, "matrix_room_id", "!r:example.org");
	g_hash_table_insert(values, "matrix_user_id_x", "LONG");
	g_hash_table_insert(values, "conferenceId", "a/b?c#d");
	g_hash_table_insert(values, "host", "evil.example/x");

	jitsi = lattice_widget_expand_matrix_url("https://meet.example.org/$conferenceId?u=$matrix_user_id", values,
	                                         &error);
	g_assert_no_error(error);
	/* values are escaped: they add no path, query or fragment */
	g_assert_cmpstr(jitsi, ==, "https://meet.example.org/a%2Fb%3Fc%23d?u=%40alice%3Aexample.org");
	unknown = lattice_widget_expand_matrix_url("https://x.example/$nothing/$matrix_room_id", values, NULL);
	g_assert_cmpstr(unknown, ==, "https://x.example/$nothing/%21r%3Aexample.org");
	/* the longest known name */
	longest = lattice_widget_expand_matrix_url("https://x.example/?a=$matrix_user_id_x", values, NULL);
	g_assert_cmpstr(longest, ==, "https://x.example/?a=LONG");
	/* a value cannot move the host */
	hostile = lattice_widget_expand_matrix_url("https://good.example/$host", values, NULL);
	g_assert_true(g_str_has_prefix(hostile, "https://good.example/"));

	/* refused: not https, a variable as the host, control characters */
	g_assert_null(lattice_widget_expand_matrix_url("http://x.example/", values, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_expand_matrix_url("file:///etc/passwd", values, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_expand_matrix_url("$host", values, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_widget_expand_matrix_url("https://x.example/\n", values, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/widget/builtin/types", test_types);
	g_test_add_func("/widget/builtin/lql", test_lql);
	g_test_add_func("/widget/builtin/lql-saved", test_lql_saved);
	g_test_add_func("/widget/builtin/room-list", test_room_list_widgets);
	g_test_add_func("/widget/builtin/room-pages", test_room_pages);
	g_test_add_func("/widget/builtin/default-dashboard", test_default_dashboard);
	g_test_add_func("/widget/builtin/pin-query", test_pin_query);
	g_test_add_func("/widget/builtin/expand-url", test_expand_url);
	return g_test_run();
}
