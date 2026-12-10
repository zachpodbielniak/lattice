/* test-plugin-widgets.c - widgets drawn by plugins
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Manifests: a widgets: list needs the widgets capability and the widget
 * hook (and the other way round); ids, contexts, refresh, size and typed
 * settings are checked.
 *
 * Through the app's registry, with fixture plugins (Lua, and Tallow when
 * built with SUET=1):
 *
 *   - not granted: no type offered, no hook called; granted: the types,
 *     with the plugin's name as their source;
 *   - an answer in the hook (JSON), with the settings and the room the
 *     plugin was given;
 *   - an answer later (lattice.widget_update() from a timer);
 *   - a push with no refresh waiting (shown at once);
 *   - actions reaching on_widget_action;
 *   - refused data: not JSON, a command action, too many items (from a
 *     table), each the widget's error, never shown as data;
 *   - a plugin writing to another plugin's widget: ignored;
 *   - a plugin that crashes: unloaded, its widgets unavailable;
 *   - lattice.json_decode() and lattice.feed_parse() in Lua.
 */

#include "plugin-test-util.h"

/* ── manifests ───────────────────────────────────────────────────────── */

static void
assert_manifest_refused(
	const gchar *root,
	const gchar *id,
	const gchar *capabilities,
	const gchar *hooks,
	const gchar *extra,
	const gchar *needle
){
	g_autofree gchar *dir = write_plugin_extra(root, id, "lua", capabilities, hooks, extra, "-- nothing\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);

	g_assert_null(plugin);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	if (strstr(error->message, needle) == NULL)
		g_error("\"%s\" does not mention \"%s\"", error->message, needle);
}

static void
test_manifest(void)
{
	g_autofree gchar *root = test_plugin_root("widget-manifests");
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePlugin) plugin = NULL;
	g_autoptr(GPtrArray) types = NULL;
	g_autoptr(GError) error = NULL;
	LatticeWidgetType *type;
	LatticeWidgetField *field;

	dir = write_plugin_extra(root, "good", "lua", "[\"widgets\"]", "[\"widget\", \"widget_action\"]",
	                         "name: \"Good one\"\n"
	                         "widgets:\n"
	                         "  - id: \"main\"\n"
	                         "    name: \"Main\"\n"
	                         "    description: \"The main one\"\n"
	                         "    icon: \"starred-symbolic\"\n"
	                         "    contexts: [\"room\"]\n"
	                         "    refresh: \"0\"\n"
	                         "    size: \"3x1\"\n"
	                         "    config:\n"
	                         "      - key: \"n\"\n"
	                         "        type: \"int\"\n"
	                         "        label: \"N\"\n"
	                         "        min: \"2\"\n"
	                         "        max: \"4\"\n"
	                         "        default: \"3\"\n"
	                         "      - key: \"pick\"\n"
	                         "        type: \"choice\"\n"
	                         "        label: \"Pick\"\n"
	                         "        choices: [\"a\", \"b\"]\n"
	                         "  - id: \"second-one\"\n"
	                         "    name: \"Second\"\n",
	                         "-- nothing\n");
	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_no_error(error);
	types = lattice_plugin_get_widget_types(plugin);
	g_assert_cmpuint(types->len, ==, 2);
	type = g_ptr_array_index(types, 0);
	g_assert_cmpstr(lattice_widget_type_get_id(type), ==, "plugin.good.main");
	g_assert_cmpstr(lattice_widget_type_get_source(type), ==, "Good one");
	g_assert_cmpstr(lattice_widget_type_get_icon(type), ==, "starred-symbolic");
	g_assert_cmpint(lattice_widget_type_get_contexts(type), ==, LATTICE_WIDGET_CONTEXT_ROOM);
	g_assert_cmpuint(lattice_widget_type_get_default_refresh(type), ==, 0);
	g_assert_cmpuint(lattice_widget_type_get_min_refresh(type), ==, LATTICE_PLUGIN_WIDGET_MIN_REFRESH);
	g_assert_cmpuint(lattice_widget_type_get_default_width(type), ==, 3);
	field = lattice_widget_type_lookup_field(type, "n");
	g_assert_cmpint(lattice_widget_field_get_min(field), ==, 2);
	g_assert_cmpstr(lattice_widget_field_get_default(field), ==, "3");
	g_assert_cmpstr(lattice_widget_field_get_default(lattice_widget_type_lookup_field(type, "pick")), ==, "a");
	/* defaults: the dashboard, every 300 s, 2x2, a generic icon */
	type = g_ptr_array_index(types, 1);
	g_assert_cmpint(lattice_widget_type_get_contexts(type), ==, LATTICE_WIDGET_CONTEXT_DASHBOARD);
	g_assert_cmpuint(lattice_widget_type_get_default_refresh(type), ==, 300);
	g_assert_cmpuint(lattice_widget_type_get_default_height(type), ==, 2);
	g_assert_nonnull(lattice_widget_type_get_icon(type));
	g_assert_cmpstr(lattice_plugin_widget_type_to_widget_id(plugin, "plugin.good.second-one"), ==, "second-one");
	g_assert_null(lattice_plugin_widget_type_to_widget_id(plugin, "plugin.other.main"));
	g_assert_null(lattice_plugin_widget_type_to_widget_id(plugin, "plugin.good"));

	/* the capability, the list and the hook go together */
	assert_manifest_refused(root, "nocap", "[]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n", "widgets capability");
	assert_manifest_refused(root, "nolist", "[\"widgets\"]", "[\"widget\"]", NULL, "widgets capability");
	assert_manifest_refused(root, "nohook", "[\"widgets\"]", "[]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n", "widget hook");
	/* bad entries */
	assert_manifest_refused(root, "badid", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"Bad Id\"\n    name: \"A\"\n", "[a-z0-9_-]");
	assert_manifest_refused(root, "twice", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n  - id: \"a\"\n    name: \"B\"\n", "twice");
	assert_manifest_refused(root, "badctx", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    contexts: [\"lockscreen\"]\n", "context");
	assert_manifest_refused(root, "fast", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    refresh: \"10\"\n", "refresh");
	assert_manifest_refused(root, "badsize", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    size: \"99x1\"\n", "size");
	assert_manifest_refused(root, "badtype", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    config:\n      - key: \"k\"\n"
	                        "        type: \"file\"\n        label: \"K\"\n", "config type");
	assert_manifest_refused(root, "minmax", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    config:\n      - key: \"k\"\n"
	                        "        type: \"int\"\n        label: \"K\"\n        min: \"5\"\n        max: \"1\"\n",
	                        "min is above max");
	assert_manifest_refused(root, "unknownkey", "[\"widgets\"]", "[\"widget\"]",
	                        "widgets:\n  - id: \"a\"\n    name: \"A\"\n    html: \"<b>\"\n", "unknown key");
	g_assert_cmpstr(lattice_plugin_capability_describe("widgets"), !=, "");
}

/* ── an app with fixture plugins ─────────────────────────────────────── */

static const gchar wlua_source[] =
	"local clicks = 0\n"
	"function on_widget(ev)\n"
	"  if ev.name == 'now' then\n"
	"    return '{\"kind\":\"stat\",\"value\":\"' .. clicks .. '\",\"label\":\"' .. ev.config.label .. '\"}'\n"
	"  elseif ev.name == 'room' then\n"
	"    return '{\"kind\":\"text\",\"text\":\"' .. ev.room_id .. '\"}'\n"
	"  elseif ev.name == 'later' then\n"
	"    lattice.set_timer(ev.args, 1)\n"
	"    return nil\n"
	"  elseif ev.name == 'bad' then\n"
	"    return 'not json'\n"
	"  elseif ev.name == 'cmd' then\n"
	"    return '{\"kind\":\"list\",\"items\":[{\"title\":\"x\",\"action\":{\"type\":\"command\",\"command\":\"quit\"}}]}'\n"
	"  elseif ev.name == 'big' then\n"
	"    local t = { kind = 'list', items = {} }\n"
	"    for i = 1, 500 do t.items[i] = { title = 'x' .. i } end\n"
	"    lattice.widget_update(ev.args, t)\n"
	"    return nil\n"
	"  elseif ev.name == 'decode' then\n"
	"    local v = lattice.json_decode('{\"a\":[1,2,{\"b\":true}],\"s\":\"x\"}')\n"
	"    local f = lattice.feed_parse('<rss><channel><title>T</title><item><title>One</title>'\n"
	"      .. '<link>https://example.org/1</link></item></channel></rss>')\n"
	"    local bad, why = lattice.json_decode('{nope')\n"
	"    local ok = v.a[2] == 2 and v.a[3].b == true and v.s == 'x' and f.title == 'T'\n"
	"      and f.items[1].title == 'One' and bad == nil and why ~= nil\n"
	"    lattice.widget_update(ev.args, { kind = 'text', text = tostring(ok) })\n"
	"    return nil\n"
	"  elseif ev.name == 'crash' then\n"
	"    error('boom')\n"
	"  end\n"
	"end\n"
	"function on_timer(ev)\n"
	"  lattice.widget_update(ev.name, { kind = 'text', text = 'later ' .. ev.name })\n"
	"end\n"
	"function on_widget_action(ev)\n"
	"  if ev.command == 'click' then clicks = clicks + tonumber(ev.body) end\n"
	"end\n";

static const gchar wlua_widgets[] =
	"name: \"Widget test\"\n"
	"widgets:\n"
	"  - id: \"now\"\n"
	"    name: \"Now\"\n"
	"    contexts: [\"dashboard\", \"room\"]\n"
	"    config:\n"
	"      - key: \"label\"\n"
	"        type: \"text\"\n"
	"        label: \"Label\"\n"
	"        default: \"clicks\"\n"
	"  - id: \"room\"\n    name: \"Room\"\n    contexts: [\"room\"]\n"
	"  - id: \"later\"\n    name: \"Later\"\n"
	"  - id: \"bad\"\n    name: \"Bad\"\n"
	"  - id: \"cmd\"\n    name: \"Cmd\"\n"
	"  - id: \"big\"\n    name: \"Big\"\n"
	"  - id: \"decode\"\n    name: \"Decode\"\n"
	"  - id: \"crash\"\n    name: \"Crash\"\n";

/* a second plugin that tries to draw the first one's widget */
static const gchar other_source[] =
	"function on_widget(ev)\n"
	"  lattice.widget_update(ev.config.target, { kind = 'text', text = 'hijacked' })\n"
	"  return '{\"kind\":\"text\",\"text\":\"mine\"}'\n"
	"end\n";

static const gchar other_widgets[] =
	"widgets:\n"
	"  - id: \"w\"\n"
	"    name: \"W\"\n"
	"    config:\n"
	"      - key: \"target\"\n"
	"        type: \"text\"\n"
	"        label: \"Target\"\n";

typedef struct
{
	gchar      *root;
	LatticeApp *app;
} Fixture;

static void
fixture_init(
	Fixture             *f,
	const gchar         *name,
	const gchar * const *grants
){
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autofree gchar *wlua = NULL;
	g_autofree gchar *other = NULL;
	LatticePluginManager *manager;
	const gchar *path[2];

	f->root = test_plugin_root(name);
	wlua = write_plugin_extra(f->root, "wlua", "lua", "[\"widgets\"]", "[\"widget\", \"widget_action\", \"timer\"]",
	                          wlua_widgets, wlua_source);
	other = write_plugin_extra(f->root, "other", "lua", "[\"widgets\"]", "[\"widget\"]", other_widgets, other_source);
	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	f->app = lattice_app_new(config);
	lattice_app_activate_demo(f->app);
	/* the registry first: it hears the plugins load */
	(void)lattice_app_get_widget_registry(f->app);
	manager = lattice_app_get_plugins(f->app);
	path[0] = f->root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	test_turn_on_all(manager);
}

static void
fixture_clear(
	Fixture *f
){
	g_clear_object(&f->app);
	g_free(f->root);
}

static void
settle(
	LatticeWidgetInstance *w,
	guint                  seconds
){
	gint64 until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;

	while ((lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_LOADING ||
	        lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_IDLE) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

static LatticeWidgetInstance *
draw(
	Fixture     *f,
	const gchar *type,
	const gchar *room_id,
	GHashTable  *config
){
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *w;

	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(f->app), type, room_id, config, &error);
	g_assert_no_error(error);
	lattice_widget_instance_refresh(w);
	settle(w, 5);
	return w;
}

static void
test_not_granted(void)
{
	static const gchar * const none[] = { NULL };
	Fixture f = { 0 };
	LatticeWidgetRegistry *registry;

	fixture_init(&f, "widgets-not-granted", none);
	/* test_turn_on_all() enabled them, but "widgets" is not granted */
	registry = lattice_app_get_widget_registry(f.app);
	g_assert_null(lattice_widget_registry_lookup_type(registry, "plugin.wlua.now"));
	g_assert_nonnull(lattice_widget_registry_lookup_type(registry, "matrix.inbox"));
	fixture_clear(&f);
}

static void
test_drawing(void)
{
	static const gchar * const grants[] = { "wlua:widgets", "other:widgets", NULL };
	Fixture f = { 0 };
	LatticeWidgetRegistry *registry;
	LatticeWidgetType *type;
	g_autoptr(LatticeWidgetInstance) now = NULL;
	g_autoptr(LatticeWidgetInstance) room = NULL;
	g_autoptr(LatticeWidgetInstance) later = NULL;
	g_autoptr(LatticeWidgetInstance) bad = NULL;
	g_autoptr(LatticeWidgetInstance) cmd = NULL;
	g_autoptr(LatticeWidgetInstance) big = NULL;
	g_autoptr(LatticeWidgetInstance) decode = NULL;
	g_autoptr(LatticeWidgetInstance) hijacker = NULL;
	g_autoptr(LatticeWidgetAction) click = lattice_widget_action_new_plugin("click", "2", NULL);
	g_autoptr(GHashTable) config = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;
	gint64 until;

	fixture_init(&f, "widgets-drawing", grants);
	registry = lattice_app_get_widget_registry(f.app);
	type = lattice_widget_registry_lookup_type(registry, "plugin.wlua.now");
	g_assert_nonnull(type);
	g_assert_cmpstr(lattice_widget_type_get_source(type), ==, "Widget test");

	/* an answer in the hook, with the settings' default */
	now = draw(&f, "plugin.wlua.now", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(now), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(now)), ==, "0");
	g_assert_cmpstr(lattice_widget_data_get_stat_label(lattice_widget_instance_get_data(now)), ==, "clicks");

	/* an action reaches the plugin; the next refresh shows it */
	g_assert_true(lattice_widget_instance_activate(now, click, &error));
	g_assert_no_error(error);
	lattice_widget_instance_refresh(now);
	settle(now, 5);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(now)), ==, "2");

	/* the room the widget sits in */
	room = draw(&f, "plugin.wlua.room", LATTICE_DEMO_ROOM_ID, NULL);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(room)), ==, LATTICE_DEMO_ROOM_ID);

	/* an answer later, from the plugin's timer */
	later = draw(&f, "plugin.wlua.later", NULL, NULL);
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (lattice_widget_instance_get_state(later) != LATTICE_WIDGET_STATE_READY && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpint(lattice_widget_instance_get_state(later), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_true(g_str_has_prefix(lattice_widget_data_get_text(lattice_widget_instance_get_data(later)), "later "));

	/* refused data: the widget's error, never data */
	bad = draw(&f, "plugin.wlua.bad", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(bad), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_nonnull(strstr(lattice_widget_instance_get_error(bad), "not JSON"));
	cmd = draw(&f, "plugin.wlua.cmd", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(cmd), ==, LATTICE_WIDGET_STATE_ERROR);
	big = draw(&f, "plugin.wlua.big", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(big), ==, LATTICE_WIDGET_STATE_ERROR);
	g_assert_nonnull(strstr(lattice_widget_instance_get_error(big), "items"));

	/* json_decode and feed_parse in Lua */
	decode = draw(&f, "plugin.wlua.decode", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(decode), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(decode)), ==, "true");

	/* another plugin writing to wlua's widget: ignored */
	g_hash_table_insert(config, "target", (gpointer)lattice_widget_instance_get_id(now));
	hijacker = draw(&f, "plugin.other.w", NULL, config);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(hijacker)), ==, "mine");
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(now)), ==, "2");

	fixture_clear(&f);
}

static void
test_crash(void)
{
	static const gchar * const grants[] = { "wlua:widgets", "other:widgets", NULL };
	Fixture f = { 0 };
	g_autoptr(LatticeWidgetInstance) now = NULL;
	g_autoptr(LatticeWidgetInstance) crash = NULL;

	fixture_init(&f, "widgets-crash", grants);
	now = draw(&f, "plugin.wlua.now", NULL, NULL);
	g_assert_cmpint(lattice_widget_instance_get_state(now), ==, LATTICE_WIDGET_STATE_READY);
	/* the plugin raises in on_widget: it is unloaded, its widgets go */
	g_test_expect_message("Lattice", G_LOG_LEVEL_MESSAGE, "*wlua failed*");
	crash = draw(&f, "plugin.wlua.crash", NULL, NULL);
	g_test_assert_expected_messages();
	g_assert_cmpint(lattice_widget_instance_get_state(crash), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);
	g_assert_cmpint(lattice_widget_instance_get_state(now), ==, LATTICE_WIDGET_STATE_UNAVAILABLE);
	g_assert_null(lattice_widget_registry_lookup_type(lattice_app_get_widget_registry(f.app), "plugin.wlua.now"));
	/* the other plugin's widgets stay */
	g_assert_nonnull(lattice_widget_registry_lookup_type(lattice_app_get_widget_registry(f.app), "plugin.other.w"));
	fixture_clear(&f);
}

/* the Tallow host functions: an answer as JSON with the room, and feed_parse */
static void
test_tallow(void)
{
	static const gchar * const grants[] = { "wtlw:widgets", NULL };
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeWidgetInstance) w = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GError) error = NULL;
	LatticePluginManager *manager;
	const gchar *path[2];

	if (!lattice_plugin_runtime_is_supported("tallow"))
	{
		g_test_skip("built with SUET=0");
		return;
	}
	root = test_plugin_root("widgets-tallow");
	dir = write_plugin_extra(root, "wtlw", "tallow", "[\"widgets\"]", "[\"widget\"]",
	                         "widgets:\n  - id: \"room\"\n    name: \"Room\"\n    contexts: [\"room\"]\n",
	                         "import lattice;\n"
	                         "fn plugin_register() {\n"
	                         "}\n"
	                         "fn on_widget(ev: Event) -> own ?str {\n"
	                         "\tlet feed = feed_parse(\"<feed><title>F</title><entry><title>E</title></entry></feed>\");\n"
	                         "\tlog(feed);\n"
	                         "\treturn some \"{\\\"kind\\\":\\\"text\\\",\\\"text\\\":\\\"${ev.room_id}\\\"}\".dup();\n"
	                         "}\n");
	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	app = lattice_app_new(config);
	lattice_app_activate_demo(app);
	(void)lattice_app_get_widget_registry(app);
	manager = lattice_app_get_plugins(app);
	path[0] = root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	test_turn_on_all(manager);
	expect_state(manager, "wtlw", LATTICE_PLUGIN_STATE_LOADED);
	w = lattice_widget_registry_create_instance(lattice_app_get_widget_registry(app), "plugin.wtlw.room",
	                                            LATTICE_DEMO_ROOM_ID, NULL, &error);
	g_assert_no_error(error);
	lattice_widget_instance_refresh(w);
	settle(w, 10);
	g_assert_cmpint(lattice_widget_instance_get_state(w), ==, LATTICE_WIDGET_STATE_READY);
	g_assert_cmpstr(lattice_widget_data_get_text(lattice_widget_instance_get_data(w)), ==, LATTICE_DEMO_ROOM_ID);
}

/* every built-in plugin's manifest is valid, and the widget ones declare widgets */
static void
test_builtin_manifests(void)
{
	static const gchar * const with_widgets[] = { "glab-issue", "gh-issue", "fj-issue", "reminder", "feed", NULL };
	guint i;

	for (i = 0; with_widgets[i] != NULL; i++)
	{
		g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", with_widgets[i], NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);
		g_autoptr(GPtrArray) types = NULL;

		if (plugin == NULL)
			g_error("%s: %s", with_widgets[i], error->message);
		types = lattice_plugin_get_widget_types(plugin);
		g_assert_cmpuint(types->len, >=, 1);
		g_assert_true(lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_WIDGET));
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/plugin-widgets/manifest", test_manifest);
	g_test_add_func("/plugin-widgets/builtin-manifests", test_builtin_manifests);
	g_test_add_func("/plugin-widgets/not-granted", test_not_granted);
	g_test_add_func("/plugin-widgets/drawing", test_drawing);
	g_test_add_func("/plugin-widgets/crash", test_crash);
	g_test_add_func("/plugin-widgets/tallow", test_tallow);
	return g_test_run();
}
