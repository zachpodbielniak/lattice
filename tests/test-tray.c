/* test-tray.c - LatticeTray against a fake desktop tray
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A private D-Bus (GTestDBus: its own dbus-daemon, no services, gone when
 * the binary ends) carries a fake org.kde.StatusNotifierWatcher, the host
 * that draws the icons, and a fake screen locker.  The fake reads the icon
 * and its menu the way a desktop does, so the tests pin the D-Bus
 * signatures too.  Never the real session bus.
 *
 * Coverage:
 *   - /tray/pixmap, /tray/count: the pixel format; the count's text
 *   - /tray/off-by-default: no icon and no name on the bus unless ui.tray
 *   - /tray/item, /tray/menu: every property and menu call, with unknown,
 *     repeated and far too many ids
 *   - /tray/live: turned on and off without a restart; the window comes
 *     back when the icon is turned off while it is hidden
 *   - /tray/accounts: the count is every account's; signing out takes its
 *     share away; names and texts never reach the bus
 *   - /tray/app-lock: no count while locked
 *   - /tray/restart: the icon comes back with the tray, and a hidden
 *     window stays hidden when that is quick
 *   - /tray/lost: the window comes back when the tray does not; not while
 *     the screen is locked
 *   - /tray/frontend: without a bus (macOS) the icon is there with ui.tray
 *     alone, counts, and gives the window back when it is turned off
 *   - /tray/hostile-watcher: one that refuses, never answers, answers the
 *     wrong type, has no host, or sends nonsense signals
 */

#include <lattice.h>
#include "lattice-test-homeserver.h"

#include <string.h>

#define WATCHER   "org.kde.StatusNotifierWatcher"
#define ITEM      "org.kde.StatusNotifierItem"
#define MENU      "com.canonical.dbusmenu"
#define SAVER     "org.gnome.ScreenSaver"
#define PROPS     "org.freedesktop.DBus.Properties"
#define GRACE_MS  (150)

static GTestDBus *test_bus;

typedef enum
{
	WATCHER_GOOD,
	WATCHER_REFUSES,      /* RegisterStatusNotifierItem fails */
	WATCHER_SILENT,       /* it never answers */
	WATCHER_WRONG_TYPE,   /* IsStatusNotifierHostRegistered is a string */
	WATCHER_NO_PROPERTY   /* there is no such property */
} WatcherMode;

typedef struct
{
	GDBusConnection *conn;
	WatcherMode      mode;
	gboolean         host;
	guint            owner_id;
	guint            object_id;
	gboolean         owned;
	GPtrArray       *registered;      /* gchar*: what was registered, in order */
	GDBusMethodInvocation *held;      /* WATCHER_SILENT */
	/* the screen locker */
	guint            saver_owner;
	guint            saver_object;
	gboolean         saver_owned;
	gboolean         saver_active;
	guint            saver_asked;
	/* what the icon said */
	GString         *signals;         /* "NewIcon NewToolTip ..." */
	guint            subs[2];
} Desktop;

static const gchar watcher_xml[] =
	"<node>"
	" <interface name='" WATCHER "'>"
	"  <method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
	"  <method name='RegisterStatusNotifierHost'><arg type='s' direction='in'/></method>"
	"  <property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
	"  <property name='ProtocolVersion' type='i' access='read'/>"
	"  <property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
	" </interface>"
	"</node>";

static const gchar watcher_wrong_xml[] =
	"<node>"
	" <interface name='" WATCHER "'>"
	"  <method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
	"  <property name='IsStatusNotifierHostRegistered' type='s' access='read'/>"
	" </interface>"
	"</node>";

static const gchar watcher_bare_xml[] =
	"<node>"
	" <interface name='" WATCHER "'>"
	"  <method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
	" </interface>"
	"</node>";

static const gchar saver_xml[] =
	"<node>"
	" <interface name='" SAVER "'>"
	"  <method name='GetActive'><arg type='b' direction='out'/></method>"
	"  <signal name='ActiveChanged'><arg type='b'/></signal>"
	" </interface>"
	"</node>";

static void
spin(
	guint ms
){
	th_spin(ms);
}

static void
watcher_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	Desktop *d = user_data;
	const gchar *service;

	g_assert_cmpstr(method, ==, "RegisterStatusNotifierItem");
	g_variant_get(params, "(&s)", &service);
	g_ptr_array_add(d->registered, g_strdup(service));
	if (d->mode == WATCHER_REFUSES)
		g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED, "no");
	else if (d->mode == WATCHER_SILENT)
		d->held = invocation;
	else
		g_dbus_method_invocation_return_value(invocation, NULL);
}

static GVariant *
watcher_property(
	GDBusConnection  *conn,
	const gchar      *sender,
	const gchar      *path,
	const gchar      *iface,
	const gchar      *name,
	GError          **error,
	gpointer          user_data
){
	Desktop *d = user_data;

	if (strcmp(name, "IsStatusNotifierHostRegistered") == 0)
		return d->mode == WATCHER_WRONG_TYPE ? g_variant_new_string("yes") : g_variant_new_boolean(d->host);
	if (strcmp(name, "ProtocolVersion") == 0)
		return g_variant_new_int32(0);
	return g_variant_new_strv(NULL, 0);
}

static const GDBusInterfaceVTable watcher_vtable = { watcher_method, watcher_property, NULL, { 0 } };

static void
on_owned(
	GDBusConnection *conn,
	const gchar     *name,
	gpointer         user_data
){
	*(gboolean *)user_data = TRUE;
}

/* The item's and the menu's signals, by name. */
static void
on_item_signal(
	GDBusConnection *conn,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *iface,
	const gchar     *signal,
	GVariant        *params,
	gpointer         user_data
){
	g_string_append_printf(((Desktop *)user_data)->signals, "%s ", signal);
}

static void
desktop_tray_up(
	Desktop     *d,
	WatcherMode  mode
){
	g_autoptr(GDBusNodeInfo) info = NULL;
	g_autoptr(GError) error = NULL;

	d->mode = mode;
	info = g_dbus_node_info_new_for_xml(mode == WATCHER_WRONG_TYPE ? watcher_wrong_xml :
	                                    mode == WATCHER_NO_PROPERTY ? watcher_bare_xml : watcher_xml, &error);
	g_assert_no_error(error);
	d->object_id = g_dbus_connection_register_object(d->conn, "/StatusNotifierWatcher", info->interfaces[0],
	                                                 &watcher_vtable, d, NULL, &error);
	g_assert_no_error(error);
	d->owned = FALSE;
	d->owner_id = g_bus_own_name_on_connection(d->conn, WATCHER, G_BUS_NAME_OWNER_FLAGS_NONE, on_owned, NULL,
	                                           &d->owned, NULL);
	TH_WAIT_UNTIL(d->owned);
}

static void
desktop_tray_down(
	Desktop *d
){
	if (d->owner_id == 0)
		return;
	if (d->held != NULL)
		g_dbus_method_invocation_return_error(d->held, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "going");
	d->held = NULL;
	g_clear_handle_id(&d->owner_id, g_bus_unown_name);
	g_dbus_connection_unregister_object(d->conn, d->object_id);
	g_ptr_array_set_size(d->registered, 0);
}

static void
saver_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	Desktop *d = user_data;

	d->saver_asked++;
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", d->saver_active));
}

static const GDBusInterfaceVTable saver_vtable = { saver_method, NULL, NULL, { 0 } };

static void
desktop_saver_up(
	Desktop *d
){
	g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(saver_xml, NULL);

	d->saver_object = g_dbus_connection_register_object(d->conn, "/org/gnome/ScreenSaver", info->interfaces[0],
	                                                    &saver_vtable, d, NULL, NULL);
	g_assert_cmpuint(d->saver_object, !=, 0);
	d->saver_owner = g_bus_own_name_on_connection(d->conn, SAVER, G_BUS_NAME_OWNER_FLAGS_NONE, on_owned, NULL,
	                                              &d->saver_owned, NULL);
	TH_WAIT_UNTIL(d->saver_owned);
}

static void
desktop_saver_set(
	Desktop  *d,
	gboolean  active
){
	d->saver_active = active;
	g_dbus_connection_emit_signal(d->conn, NULL, "/org/gnome/ScreenSaver", SAVER, "ActiveChanged",
	                              g_variant_new("(b)", active), NULL);
}

static GDBusConnection *
connect_test_bus(void)
{
	GDBusConnection *conn;
	g_autoptr(GError) error = NULL;

	conn = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
		&error);
	g_assert_no_error(error);
	return conn;
}

/* ── the fixture: an app, its tray and what the tray asked for ───────── */

typedef struct
{
	Desktop        *desktop;
	GDBusConnection *bus;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeTray    *tray;
	guint           shows;
	guint           hides;
	guint           quits;
	gchar          *token;
} Fixture;

static void
on_show(
	LatticeTray *tray,
	const gchar *token,
	gpointer     user_data
){
	Fixture *f = user_data;

	f->shows++;
	g_free(f->token);
	f->token = g_strdup(token);
}

static void
on_hide(
	LatticeTray *tray,
	gpointer     user_data
){
	((Fixture *)user_data)->hides++;
}

static void
on_quit(
	LatticeTray *tray,
	gpointer     user_data
){
	((Fixture *)user_data)->quits++;
}

static void
set_option(
	Fixture     *f,
	const gchar *key,
	gboolean     value
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_set_boolean(f->config, key, value, &error));
	g_assert_no_error(error);
}

static gboolean
fixture_init(
	Fixture *f,
	gboolean demo
){
	Desktop *d;

	memset(f, 0, sizeof(*f));
	if (test_bus == NULL)
	{
		g_test_skip("no dbus-daemon for a private test bus");
		return FALSE;
	}
	d = f->desktop = g_new0(Desktop, 1);
	d->conn = connect_test_bus();
	d->host = TRUE;
	d->registered = g_ptr_array_new_with_free_func(g_free);
	d->signals = g_string_new(NULL);
	d->subs[0] = g_dbus_connection_signal_subscribe(d->conn, NULL, ITEM, NULL, "/StatusNotifierItem", NULL,
	                                                G_DBUS_SIGNAL_FLAGS_NONE, on_item_signal, d, NULL);
	d->subs[1] = g_dbus_connection_signal_subscribe(d->conn, NULL, MENU, NULL, "/MenuBar", NULL,
	                                                G_DBUS_SIGNAL_FLAGS_NONE, on_item_signal, d, NULL);
	f->bus = connect_test_bus();
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	if (demo)
		lattice_app_activate_demo(f->app);
	return TRUE;
}

static void
fixture_tray(
	Fixture *f
){
	f->tray = lattice_tray_new(f->app, f->bus);
	lattice_tray_set_grace(f->tray, GRACE_MS);
	lattice_tray_set_window_state(f->tray, TRUE, TRUE);
	g_signal_connect(f->tray, "show-window", G_CALLBACK(on_show), f);
	g_signal_connect(f->tray, "hide-window", G_CALLBACK(on_hide), f);
	g_signal_connect(f->tray, "quit", G_CALLBACK(on_quit), f);
}

static void
fixture_clear(
	Fixture *f
){
	Desktop *d = f->desktop;

	if (f->tray != NULL)
	{
		GWeakRef gone;

		/* nothing pending keeps it */
		g_weak_ref_init(&gone, f->tray);
		g_clear_object(&f->tray);
		spin(30);
		g_assert_null(g_weak_ref_get(&gone));
		g_weak_ref_clear(&gone);
	}
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	desktop_tray_down(d);
	if (d->saver_owner != 0)
	{
		g_bus_unown_name(d->saver_owner);
		g_dbus_connection_unregister_object(d->conn, d->saver_object);
	}
	g_dbus_connection_signal_unsubscribe(d->conn, d->subs[0]);
	g_dbus_connection_signal_unsubscribe(d->conn, d->subs[1]);
	g_dbus_connection_close_sync(f->bus, NULL, NULL);
	g_dbus_connection_close_sync(d->conn, NULL, NULL);
	spin(20);
	g_object_unref(f->bus);
	g_object_unref(d->conn);
	g_ptr_array_unref(d->registered);
	g_string_free(d->signals, TRUE);
	g_free(d);
	g_free(f->token);
}

/* ── the desktop reads the icon ──────────────────────────────────────── */

/* Calls @method on the icon that registered last; NULL and @error_out set
 * when it fails. */
static GVariant *
call(
	Fixture      *f,
	const gchar  *path,
	const gchar  *iface,
	const gchar  *method,
	GVariant     *params,
	const gchar  *type,
	GError      **error
){
	GAsyncResult *result = NULL;
	GVariant *reply;
	Desktop *d = f->desktop;

	g_assert_cmpuint(d->registered->len, >, 0);
	g_dbus_connection_call(d->conn, g_ptr_array_index(d->registered, d->registered->len - 1), path, iface, method,
	                       params, type != NULL ? G_VARIANT_TYPE(type) : NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000,
	                       NULL, mock_store_result, &result);
	mock_await(&result);
	reply = g_dbus_connection_call_finish(d->conn, result, error);
	g_object_unref(result);
	return reply;
}

static GVariant *
must_call(
	Fixture     *f,
	const gchar *path,
	const gchar *iface,
	const gchar *method,
	GVariant    *params,
	const gchar *type
){
	g_autoptr(GError) error = NULL;
	GVariant *reply;

	reply = call(f, path, iface, method, params, type, &error);
	g_assert_no_error(error);
	return reply;
}

static void
must_fail(
	Fixture     *f,
	const gchar *path,
	const gchar *iface,
	const gchar *method,
	GVariant    *params
){
	g_autoptr(GError) error = NULL;

	g_assert_null(call(f, path, iface, method, params, NULL, &error));
	g_assert_nonnull(error);
}

static GVariant *
item_property(
	Fixture     *f,
	const gchar *name,
	const gchar *type
){
	g_autoptr(GVariant) reply = NULL;
	GVariant *value;

	reply = must_call(f, "/StatusNotifierItem", PROPS, "Get", g_variant_new("(ss)", ITEM, name), "(v)");
	g_variant_get(reply, "(v)", &value);
	g_assert_cmpstr(g_variant_get_type_string(value), ==, type);
	return value;
}

static void
assert_item_string(
	Fixture     *f,
	const gchar *name,
	const gchar *expected
){
	g_autoptr(GVariant) value = item_property(f, name, "s");

	g_assert_cmpstr(g_variant_get_string(value, NULL), ==, expected);
}

/* The tooltip's text (its title is always lattice's name). */
static gchar *
tooltip(
	Fixture *f
){
	g_autoptr(GVariant) value = item_property(f, "ToolTip", "(sa(iiay)ss)");
	const gchar *title;
	gchar *text;

	g_variant_get(value, "(&sa(iiay)&ss)", NULL, NULL, &title, &text);
	g_assert_cmpstr(title, ==, "lattice");
	return text;
}

static void
menu_click(
	Fixture *f,
	gint     id
){
	g_autoptr(GVariant) reply = NULL;

	reply = must_call(f, "/MenuBar", MENU, "Event",
	                  g_variant_new("(isvu)", id, "clicked", g_variant_new_string(""), 0), "()");
}

/* The labels of the items a user sees, "|" between them, "-" for a line. */
static gchar *
menu_text(
	Fixture *f
){
	const gchar *const names[] = { NULL };
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) root = NULL;
	g_autoptr(GVariant) children = NULL;
	GString *out = g_string_new(NULL);
	GVariantIter iter;
	GVariant *child;

	reply = must_call(f, "/MenuBar", MENU, "GetLayout", g_variant_new("(ii^as)", 0, -1, names),
	                  "(u(ia{sv}av))");
	root = g_variant_get_child_value(reply, 1);
	children = g_variant_get_child_value(root, 2);
	g_variant_iter_init(&iter, children);
	while (g_variant_iter_next(&iter, "v", &child))
	{
		g_autoptr(GVariant) props = g_variant_get_child_value(child, 1);
		const gchar *label = "";
		const gchar *type = "";
		gboolean visible = TRUE;
		gboolean enabled = TRUE;

		g_assert_cmpstr(g_variant_get_type_string(child), ==, "(ia{sv}av)");
		g_variant_lookup(props, "label", "&s", &label);
		g_variant_lookup(props, "type", "&s", &type);
		g_variant_lookup(props, "visible", "b", &visible);
		g_variant_lookup(props, "enabled", "b", &enabled);
		g_assert_true(enabled);
		if (visible)
			g_string_append_printf(out, "%s%s", out->len > 0 ? "|" : "", strcmp(type, "separator") == 0 ? "-" : label);
		g_variant_unref(child);
	}
	return g_string_free(out, FALSE);
}

static GVariant *
test_pixmaps(
	gint size
){
	g_autofree guint8 *pixels = g_malloc0((gsize)size * (gsize)size * 4);
	GVariant *pixmap;
	GVariantBuilder builder;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a(iiay)"));
	pixmap = lattice_tray_make_pixmap(pixels, (gsize)size * (gsize)size * 4, size, size, size * 4);
	g_assert_nonnull(pixmap);
	g_variant_builder_add_value(&builder, pixmap);
	return g_variant_builder_end(&builder);
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void
test_count(void)
{
	static const struct { guint n; const gchar *text; } cases[] = {
		{ 0, "" }, { 1, "1" }, { 12, "12" }, { 99, "99" }, { 100, "99+" }, { G_MAXUINT, "99+" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *text = lattice_tray_format_count(cases[i].n);

		g_assert_cmpstr(text, ==, cases[i].text);
	}
}

/* Premultiplied machine order in, plain big-endian ARGB out. */
static void
test_pixmap(void)
{
	const guint32 in[6] = { 0xff102030, 0x80402010, 0xdeadbeef, 0x00ffffff, 0x01010101, 0xdeadbeef };
	const guint8 out[16] = {
		0xff, 0x10, 0x20, 0x30, 0x80, 0x80, 0x40, 0x20,
		0x00, 0x00, 0x00, 0x00, 0x01, 0xff, 0xff, 0xff,
	};
	const guint8 *data = (const guint8 *)in;
	g_autoptr(GVariant) pixmap = NULL;
	g_autoptr(GVariant) bytes = NULL;
	gsize n;
	gconstpointer got;
	gint width;
	gint height;

	/* two rows of two, a stride of three */
	pixmap = g_variant_ref_sink(lattice_tray_make_pixmap(data, sizeof in, 2, 2, 12));
	g_variant_get(pixmap, "(ii@ay)", &width, &height, &bytes);
	g_assert_cmpint(width, ==, 2);
	g_assert_cmpint(height, ==, 2);
	got = g_variant_get_fixed_array(bytes, &n, 1);
	g_assert_cmpmem(got, n, out, sizeof out);

	/* sizes that do not fit */
	g_assert_null(lattice_tray_make_pixmap(data, sizeof in, 0, 2, 12));
	g_assert_null(lattice_tray_make_pixmap(data, sizeof in, 2, -1, 12));
	g_assert_null(lattice_tray_make_pixmap(data, sizeof in, 4, 1, 12));
	g_assert_null(lattice_tray_make_pixmap(data, sizeof in, 2, 3, 12));
	g_assert_null(lattice_tray_make_pixmap(data, sizeof in, G_MAXINT, G_MAXINT, G_MAXINT));
	/* the last row needs no padding after it */
	{
		g_autoptr(GVariant) tight = lattice_tray_make_pixmap(data, 20, 2, 2, 12);

		g_assert_nonnull(tight);
		g_variant_ref_sink(tight);
	}
}

static void
test_off_by_default(void)
{
	Fixture f;

	if (!fixture_init(&f, TRUE))
		return;
	g_assert_false(lattice_config_get_boolean(f.config, "ui.tray"));
	g_assert_false(lattice_config_get_boolean(f.config, "ui.close_to_tray"));
	fixture_tray(&f);
	/* no tray: the preferences say so */
	g_assert_nonnull(strstr(lattice_tray_get_option_notice(f.tray, "ui.tray"), "no tray"));
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(lattice_tray_get_available(f.tray));
	spin(50);
	g_assert_cmpuint(f.desktop->registered->len, ==, 0);
	g_assert_false(lattice_tray_get_shown(f.tray));
	g_assert_null(lattice_tray_get_option_notice(f.tray, "ui.tray"));
	/* closing to an icon that is not there would lose the window */
	set_option(&f, "ui.close_to_tray", TRUE);
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	g_assert_nonnull(strstr(lattice_tray_get_option_notice(f.tray, "ui.close_to_tray"), "quits"));
	g_assert_null(lattice_tray_get_option_notice(f.tray, "ui.theme"));
	fixture_clear(&f);
}

/* What the desktop reads from the icon, to the letter of the interface. */
static void
test_item(void)
{
	Fixture f;
	const gchar *service;

	if (!fixture_init(&f, TRUE))
		return;
	set_option(&f, "ui.tray", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpuint(f.desktop->registered->len, ==, 1);
	service = g_ptr_array_index(f.desktop->registered, 0);
	g_assert_true(g_str_has_prefix(service, ITEM "-"));

	assert_item_string(&f, "Category", "Communications");
	assert_item_string(&f, "Id", "lattice");
	assert_item_string(&f, "Title", "lattice");
	assert_item_string(&f, "Status", "Active");
	assert_item_string(&f, "OverlayIconName", "");
	assert_item_string(&f, "AttentionIconName", "");
	{
		g_autoptr(GVariant) window = item_property(&f, "WindowId", "i");
		g_autoptr(GVariant) menu = item_property(&f, "Menu", "o");
		g_autoptr(GVariant) is_menu = item_property(&f, "ItemIsMenu", "b");
		g_autoptr(GVariant) none = item_property(&f, "IconPixmap", "a(iiay)");

		g_assert_cmpstr(g_variant_get_string(menu, NULL), ==, "/MenuBar");
		g_assert_false(g_variant_get_boolean(is_menu));
		g_assert_cmpuint(g_variant_n_children(none), ==, 0);
	}
	/* until the frontend has drawn one, the installed icon */
	assert_item_string(&f, "IconName", "org.lattice.Client");
	g_string_truncate(f.desktop->signals, 0);
	g_assert_true(lattice_tray_set_icon(f.tray, test_pixmaps(22)));
	TH_WAIT_UNTIL(strstr(f.desktop->signals->str, "NewIcon") != NULL);
	assert_item_string(&f, "IconName", "");
	{
		g_autoptr(GVariant) pixmaps = item_property(&f, "IconPixmap", "a(iiay)");

		g_assert_cmpuint(g_variant_n_children(pixmaps), ==, 1);
	}
	/* a malformed icon is refused and the old one stays */
	g_assert_false(lattice_tray_set_icon(f.tray, g_variant_new_string("icon")));
	g_assert_false(lattice_tray_set_icon(f.tray, g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0)));
	{
		GVariantBuilder builder;

		g_variant_builder_init(&builder, G_VARIANT_TYPE("a(iiay)"));
		g_variant_builder_add(&builder, "(ii@ay)", 22, 22, g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, "abcd", 4, 1));
		g_assert_false(lattice_tray_set_icon(f.tray, g_variant_builder_end(&builder)));
	}
	assert_item_string(&f, "IconName", "");

	/* GetAll, as most hosts read it */
	{
		g_autoptr(GVariant) all = must_call(&f, "/StatusNotifierItem", PROPS, "GetAll", g_variant_new("(s)", ITEM),
		                                    "(a{sv})");
		g_autoptr(GVariant) dict = g_variant_get_child_value(all, 0);

		g_assert_cmpuint(g_variant_n_children(dict), ==, 16);
	}

	/* a click: the window in use hides, any other comes up, with the
	 * desktop's activation token once */
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(ii)", 5, 5), "()"));
	g_assert_cmpuint(f.hides, ==, 1);
	lattice_tray_set_window_state(f.tray, TRUE, FALSE);
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "ProvideXdgActivationToken",
	                          g_variant_new("(s)", "token-1"), "()"));
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(ii)", 5, 5), "()"));
	g_assert_cmpuint(f.shows, ==, 1);
	g_assert_cmpstr(f.token, ==, "token-1");
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(ii)", 5, 5), "()"));
	g_assert_cmpuint(f.shows, ==, 2);
	g_assert_null(f.token);
	/* a token no desktop makes is dropped */
	{
		g_autofree gchar *huge = g_strnfill(100000, 'x');

		g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "ProvideXdgActivationToken",
		                          g_variant_new("(s)", huge), "()"));
	}
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(ii)", 5, 5), "()"));
	g_assert_cmpuint(f.shows, ==, 3);
	g_assert_null(f.token);
	/* these are answered and do nothing */
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "ContextMenu", g_variant_new("(ii)", 1, 1), "()"));
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "SecondaryActivate", g_variant_new("(ii)", 1, 1), "()"));
	g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Scroll", g_variant_new("(is)", 120, "vertical"), "()"));
	must_fail(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(s)", "nonsense"));
	must_fail(&f, "/StatusNotifierItem", ITEM, "Run", NULL);
	g_assert_cmpuint(f.shows, ==, 3);
	g_assert_cmpuint(f.hides, ==, 1);
	g_assert_cmpuint(f.quits, ==, 0);
	fixture_clear(&f);
}

static void
on_restart(
	LatticeTray *tray,
	gpointer     user_data
){
	(void)tray;
	(*(guint *)user_data)++;
}

/*
 * The daemon's icon: there without ui.tray and without a count, with a
 * menu of its own, and gone with the daemon.
 */
static void
test_daemon_icon(void)
{
	Fixture f;
	guint restarts = 0;

	if (!fixture_init(&f, TRUE))
		return;
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	f.tray = lattice_tray_new_for_daemon(f.app, f.bus);
	g_signal_connect(f.tray, "show-window", G_CALLBACK(on_show), &f);
	g_signal_connect(f.tray, "quit", G_CALLBACK(on_quit), &f);
	g_signal_connect(f.tray, "restart", G_CALLBACK(on_restart), &restarts);
	/* ui.tray is off: the icon is there, the count is not */
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpstr(lattice_tray_get_count_label(f.tray), ==, "");
	g_assert_cmpstr(lattice_tray_get_tooltip(f.tray), ==, "Running in the background");
	{
		g_autofree gchar *text = menu_text(&f);

		g_assert_cmpstr(text, ==, "Show lattice|-|Restart the daemon|Stop the daemon");
	}
	menu_click(&f, 1);
	TH_WAIT_UNTIL(f.shows == 1);
	menu_click(&f, 5);
	TH_WAIT_UNTIL(restarts == 1);
	menu_click(&f, 6);
	TH_WAIT_UNTIL(f.quits == 1);
	/* a window's items are not in this menu */
	must_fail(&f, "/MenuBar", MENU, "Event", g_variant_new("(isvu)", 2, "clicked", g_variant_new_int32(0), 0));
	must_fail(&f, "/MenuBar", MENU, "Event", g_variant_new("(isvu)", 4, "clicked", g_variant_new_int32(0), 0));
	/* it has its picture from the start */
	{
		g_autoptr(GVariant) pixmaps = g_variant_ref_sink(lattice_tray_draw_icon(TRUE));

		g_assert_cmpuint(g_variant_n_children(pixmaps), >, 4);
		g_assert_true(lattice_tray_set_icon(f.tray, pixmaps));
	}
	/* daemon.tray takes it away and brings it back */
	set_option(&f, "daemon.tray", FALSE);
	TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
	set_option(&f, "daemon.tray", TRUE);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	fixture_clear(&f);
}

static void
test_menu(void)
{
	Fixture f;
	const gchar *const all[] = { NULL };
	const gchar *const some[] = { "label", "no-such-property", NULL };
	guint i;

	if (!fixture_init(&f, TRUE))
		return;
	set_option(&f, "ui.tray", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));

	{
		g_autofree gchar *text = menu_text(&f);

		g_assert_cmpstr(text, ==, "Show lattice|Hide lattice|-|Quit lattice");
	}
	g_string_truncate(f.desktop->signals, 0);
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	TH_WAIT_UNTIL(strstr(f.desktop->signals->str, "LayoutUpdated") != NULL);
	g_assert_nonnull(strstr(f.desktop->signals->str, "ItemsPropertiesUpdated"));
	{
		g_autofree gchar *text = menu_text(&f);

		g_assert_cmpstr(text, ==, "Show lattice|-|Quit lattice");
	}
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);

	menu_click(&f, 1);
	g_assert_cmpuint(f.shows, ==, 1);
	menu_click(&f, 2);
	g_assert_cmpuint(f.hides, ==, 1);
	menu_click(&f, 3);
	menu_click(&f, 0);
	menu_click(&f, 4);
	TH_WAIT_UNTIL(f.quits == 1);
	g_assert_cmpuint(f.shows, ==, 1);
	g_assert_cmpuint(f.hides, ==, 1);

	/* other events are not clicks */
	g_variant_unref(must_call(&f, "/MenuBar", MENU, "Event",
	                          g_variant_new("(isvu)", 4, "hovered", g_variant_new_int32(0), 0), "()"));
	g_assert_cmpuint(f.quits, ==, 1);
	/* items that do not exist */
	must_fail(&f, "/MenuBar", MENU, "Event", g_variant_new("(isvu)", 5, "clicked", g_variant_new_int32(0), 0));
	must_fail(&f, "/MenuBar", MENU, "Event", g_variant_new("(isvu)", G_MININT, "clicked", g_variant_new_int32(0), 0));
	must_fail(&f, "/MenuBar", MENU, "GetLayout", g_variant_new("(ii^as)", 77, -1, all));
	must_fail(&f, "/MenuBar", MENU, "GetProperty", g_variant_new("(is)", 77, "label"));
	must_fail(&f, "/MenuBar", MENU, "GetProperty", g_variant_new("(is)", 1, "shortcut"));
	{
		g_autoptr(GVariant) reply = must_call(&f, "/MenuBar", MENU, "GetProperty", g_variant_new("(is)", 4, "label"),
		                                      "(v)");
		g_autofree gchar *text = g_variant_print(reply, FALSE);

		g_assert_cmpstr(text, ==, "(<'Quit lattice'>,)");
	}
	/* one item, no children asked for, some properties */
	{
		g_autoptr(GVariant) one = must_call(&f, "/MenuBar", MENU, "GetLayout", g_variant_new("(ii^as)", 1, 0, some),
		                                    "(u(ia{sv}av))");
		g_autoptr(GVariant) flat = must_call(&f, "/MenuBar", MENU, "GetLayout", g_variant_new("(ii^as)", 0, 0, all),
		                                     "(u(ia{sv}av))");
		g_autoptr(GVariant) layout = g_variant_get_child_value(one, 1);
		g_autofree gchar *text = g_variant_print(layout, FALSE);
		g_autoptr(GVariant) root = g_variant_get_child_value(flat, 1);
		g_autoptr(GVariant) children = g_variant_get_child_value(root, 2);

		g_assert_cmpstr(text, ==, "(1, {'label': <'Show lattice'>}, [])");
		g_assert_cmpuint(g_variant_n_children(children), ==, 0);
	}
	/* the group calls: unknown ids are left out or named, and a caller
	 * cannot make the answer grow without end */
	{
		GVariantBuilder ids;
		GVariantBuilder events;
		g_autoptr(GVariant) every = NULL;
		g_autoptr(GVariant) many = NULL;
		g_autoptr(GVariant) errors = NULL;
		g_autoptr(GVariant) list = NULL;
		g_autofree gchar *text = NULL;

		every = must_call(&f, "/MenuBar", MENU, "GetGroupProperties",
		                  g_variant_new("(@ai^as)", g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0), all),
		                  "(a(ia{sv}))");
		list = g_variant_get_child_value(every, 0);
		g_assert_cmpuint(g_variant_n_children(list), ==, 5);
		g_clear_pointer(&list, g_variant_unref);
		g_variant_builder_init(&ids, G_VARIANT_TYPE("ai"));
		for (i = 0; i < 20000; i++)
			g_variant_builder_add(&ids, "i", (gint)(i % 7));
		many = must_call(&f, "/MenuBar", MENU, "GetGroupProperties", g_variant_new("(ai^as)", &ids, all),
		                 "(a(ia{sv}))");
		list = g_variant_get_child_value(many, 0);
		g_assert_cmpuint(g_variant_n_children(list), <=, 64);
		g_variant_builder_init(&events, G_VARIANT_TYPE("a(isvu)"));
		g_variant_builder_add(&events, "(isvu)", 1, "opened", g_variant_new_int32(0), 0);
		g_variant_builder_add(&events, "(isvu)", 99, "clicked", g_variant_new_int32(0), 0);
		g_variant_builder_add(&events, "(isvu)", 1, "clicked", g_variant_new_int32(0), 0);
		errors = must_call(&f, "/MenuBar", MENU, "EventGroup", g_variant_new("(a(isvu))", &events), "(ai)");
		text = g_variant_print(errors, FALSE);
		g_assert_cmpstr(text, ==, "([99],)");
		g_assert_cmpuint(f.shows, ==, 2);
	}
	g_variant_unref(must_call(&f, "/MenuBar", MENU, "AboutToShow", g_variant_new("(i)", 0), "(b)"));
	g_variant_unref(must_call(&f, "/MenuBar", MENU, "AboutToShowGroup",
	                          g_variant_new("(@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0)), "(aiai)"));
	{
		g_autoptr(GVariant) props = must_call(&f, "/MenuBar", PROPS, "GetAll", g_variant_new("(s)", MENU), "(a{sv})");
		g_autoptr(GVariant) dict = g_variant_get_child_value(props, 0);
		guint32 version = 0;

		g_assert_true(g_variant_lookup(dict, "Version", "u", &version));
		g_assert_cmpuint(version, ==, 3);
	}
	fixture_clear(&f);
}

static void
test_live(void)
{
	Fixture f;
	g_autofree gchar *first = NULL;

	if (!fixture_init(&f, TRUE))
		return;
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	set_option(&f, "ui.close_to_tray", TRUE);
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	/* on without a restart */
	set_option(&f, "ui.tray", TRUE);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_true(lattice_tray_get_close_hides(f.tray));
	g_assert_null(lattice_tray_get_option_notice(f.tray, "ui.close_to_tray"));
	first = g_strdup(g_ptr_array_index(f.desktop->registered, 0));
	/* off while the window is hidden: the window is back at once */
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	set_option(&f, "ui.tray", FALSE);
	g_assert_cmpuint(f.shows, ==, 1);
	g_assert_false(lattice_tray_get_shown(f.tray));
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);
	/* nothing of it is left on the bus */
	{
		g_autoptr(GVariant) reply = NULL;
		gboolean owned = TRUE;

		spin(50);
		reply = g_dbus_connection_call_sync(f.desktop->conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		                                    "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", first), NULL,
		                                    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
		g_assert_nonnull(reply);
		g_variant_get(reply, "(b)", &owned);
		g_assert_false(owned);
	}
	/* and on again, under another name */
	set_option(&f, "ui.tray", TRUE);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpstr(g_ptr_array_index(f.desktop->registered, f.desktop->registered->len - 1), !=, first);
	/* hiding only counts with both options */
	set_option(&f, "ui.close_to_tray", FALSE);
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	fixture_clear(&f);
}

/* lattice_tray_new_for_frontend(): nobody to register with, no bus. */
static void
test_frontend(void)
{
	Fixture f = { 0 };
	GWeakRef gone;

	f.config = th_config_new();
	f.app = lattice_app_new(f.config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f.app));
	lattice_app_activate_demo(f.app);
	f.tray = lattice_tray_new_for_frontend(f.app);
	lattice_tray_set_grace(f.tray, GRACE_MS);
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);
	g_signal_connect(f.tray, "show-window", G_CALLBACK(on_show), &f);
	/* off by default; the desktop could show it */
	g_assert_true(lattice_tray_get_available(f.tray));
	g_assert_false(lattice_tray_get_shown(f.tray));
	g_assert_null(lattice_tray_get_option_notice(f.tray, "ui.tray"));
	set_option(&f, "ui.close_to_tray", TRUE);
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	g_assert_nonnull(lattice_tray_get_option_notice(f.tray, "ui.close_to_tray"));
	spin(300);
	g_assert_cmpstr(lattice_tray_get_count_label(f.tray), ==, "");
	/* there at once, with the count */
	set_option(&f, "ui.tray", TRUE);
	g_assert_true(lattice_tray_get_shown(f.tray));
	g_assert_true(lattice_tray_get_close_hides(f.tray));
	g_assert_null(lattice_tray_get_option_notice(f.tray, "ui.close_to_tray"));
	TH_WAIT_UNTIL(*lattice_tray_get_count_label(f.tray) != '\0');
	g_assert_nonnull(strstr(lattice_tray_get_tooltip(f.tray), "unread message"));
	/* hidden, the window stays so as long as the icon is there */
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	spin(3 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 0);
	set_option(&f, "ui.tray", FALSE);
	g_assert_cmpuint(f.shows, ==, 1);
	g_assert_false(lattice_tray_get_shown(f.tray));
	/* hidden without an icon to bring it back: it comes by itself */
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	TH_WAIT_UNTIL(f.shows == 2);
	g_weak_ref_init(&gone, f.tray);
	g_clear_object(&f.tray);
	g_assert_null(g_weak_ref_get(&gone));
	g_weak_ref_clear(&gone);
	g_object_unref(f.app);
	g_object_unref(f.config);
	g_free(f.token);
	/* one that starts with the option on */
	f.config = th_config_new();
	set_option(&f, "ui.tray", TRUE);
	f.app = lattice_app_new(f.config);
	f.tray = lattice_tray_new_for_frontend(f.app);
	g_assert_true(lattice_tray_get_shown(f.tray));
	g_object_unref(f.tray);
	g_object_unref(f.app);
	g_object_unref(f.config);
}

static void
push_unread(
	ThServer    *th,
	const gchar *token,
	const gchar *batch,
	const gchar *room,
	guint        unread
){
	g_autofree gchar *body = g_strdup_printf(
		"{\"next_batch\":\"%s\",\"rooms\":{\"join\":{\"%s\":{\"timeline\":{\"events\":[{\"type\":\"m.room.name\","
		"\"state_key\":\"\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$n%s%s\",\"origin_server_ts\":1000,"
		"\"content\":{\"name\":\"Secret Plans\"}},{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\","
		"\"event_id\":\"$m%s%s\",\"origin_server_ts\":2000,\"content\":{\"msgtype\":\"m.text\","
		"\"body\":\"the treasure is under the oak\"}}]},\"unread_notifications\":{\"notification_count\":%u}}}}}",
		batch, room, batch, token, batch, token, unread);

	th_push_sync(th, token, body);
	TH_WAIT_UNTIL(th_sync_idle(th, token));
}

/* Two accounts: one count; and what a room says never gets on the bus. */
static void
test_accounts(void)
{
	Fixture f;
	ThServer *th;
	LatticeAccountManager *manager;
	g_autoptr(LatticeAccount) alice = NULL;
	g_autoptr(LatticeAccount) bob = NULL;
	g_autofree gchar *dir = NULL;

	if (!fixture_init(&f, FALSE))
		return;
	th = th_server_new(FALSE);
	dir = th_fresh_dir();
	manager = lattice_app_get_accounts(f.app);
	lattice_account_manager_set_data_dir(manager, dir);
	set_option(&f, "ui.tray", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpstr(lattice_tray_get_count_label(f.tray), ==, "");
	{
		g_autofree gchar *text = tooltip(&f);

		g_assert_cmpstr(text, ==, "No unread messages");
	}

	/* an account signed in after the tray was made */
	alice = th_login(th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	push_unread(th, TH_ALICE_TOKEN, "a1", "!plans:mock.test", 3);
	TH_WAIT_UNTIL(strcmp(lattice_tray_get_count_label(f.tray), "3") == 0);
	bob = th_login(th, manager, TH_BOB, "battery staple", TH_BOB_TOKEN);
	push_unread(th, TH_BOB_TOKEN, "b1", "!other:mock.test", 1);
	TH_WAIT_UNTIL(strcmp(lattice_tray_get_count_label(f.tray), "4") == 0);
	/* the one that is not active counts just the same */
	push_unread(th, TH_ALICE_TOKEN, "a2", "!plans:mock.test", 120);
	TH_WAIT_UNTIL(strcmp(lattice_tray_get_count_label(f.tray), "99+") == 0);
	g_assert_true(lattice_account_manager_get_active(manager) == bob);
	/* only a number, whatever the rooms are called */
	{
		g_autofree gchar *text = tooltip(&f);
		g_autoptr(GVariant) item = must_call(&f, "/StatusNotifierItem", PROPS, "GetAll", g_variant_new("(s)", ITEM),
		                                     "(a{sv})");
		g_autoptr(GVariant) layout = must_call(&f, "/MenuBar", MENU, "GetLayout",
		                                       g_variant_new("(ii@as)", 0, -1, g_variant_new_strv(NULL, 0)), NULL);
		g_autofree gchar *said = g_variant_print(item, FALSE);
		g_autofree gchar *menu = g_variant_print(layout, FALSE);

		g_assert_cmpstr(text, ==, "121 unread messages");
		g_assert_null(strstr(said, "Secret"));
		g_assert_null(strstr(said, "treasure"));
		g_assert_null(strstr(said, "mock.test"));
		g_assert_null(strstr(menu, "Secret"));
		g_assert_null(strstr(menu, "mock.test"));
	}
	push_unread(th, TH_ALICE_TOKEN, "a3", "!plans:mock.test", 0);
	TH_WAIT_UNTIL(strcmp(lattice_tray_get_count_label(f.tray), "1") == 0);
	{
		g_autofree gchar *text = tooltip(&f);

		g_assert_cmpstr(text, ==, "1 unread message");
	}
	/* signing out takes the account's share away */
	{
		GAsyncResult *result = NULL;
		g_autoptr(GError) error = NULL;

		lattice_account_logout_async(bob, TRUE, NULL, mock_store_result, &result);
		mock_await(&result);
		g_assert_true(lattice_account_logout_finish(bob, result, &error));
		g_assert_no_error(error);
		g_object_unref(result);
	}
	TH_WAIT_UNTIL(strcmp(lattice_tray_get_count_label(f.tray), "") == 0);
	lattice_account_manager_stop_all(manager);
	g_clear_object(&alice);
	g_clear_object(&bob);
	fixture_clear(&f);
	th_server_free(th);
}

static void
test_app_lock(void)
{
	Fixture f;
	LatticeAppLock *lock;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *before = NULL;
	GAsyncResult *result = NULL;
	g_autoptr(GError) error = NULL;

	if (!fixture_init(&f, TRUE))
		return;
	dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(f.app), dir);
	set_option(&f, "ui.tray", TRUE);
	set_option(&f, "security.app_lock", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	/* the demo has unread messages */
	TH_WAIT_UNTIL(*lattice_tray_get_count_label(f.tray) != '\0');
	before = g_strdup(lattice_tray_get_count_label(f.tray));

	lock = lattice_app_get_app_lock(f.app);
	lattice_app_lock_set_secret_async(lock, "2468", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_app_lock_set_secret_finish(lock, result, &error));
	g_clear_object(&result);
	g_string_truncate(f.desktop->signals, 0);
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_no_error(error);
	/* at once, not with the next message */
	g_assert_cmpstr(lattice_tray_get_count_label(f.tray), ==, "");
	TH_WAIT_UNTIL(strstr(f.desktop->signals->str, "NewToolTip") != NULL);
	{
		g_autofree gchar *text = tooltip(&f);

		g_assert_cmpstr(text, ==, "");
	}
	/* showing the window does not open the lock */
	menu_click(&f, 1);
	g_assert_cmpuint(f.shows, ==, 1);
	g_assert_true(lattice_app_lock_get_locked(lock));
	lattice_app_lock_unlock_async(lock, "2468", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_app_lock_unlock_finish(lock, result, &error));
	g_clear_object(&result);
	g_assert_cmpstr(lattice_tray_get_count_label(f.tray), ==, before);
	fixture_clear(&f);
}

static void
test_restart(void)
{
	Fixture f;

	if (!fixture_init(&f, TRUE))
		return;
	set_option(&f, "ui.tray", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	/* the panel restarts: the icon is back, the window stays hidden */
	desktop_tray_down(f.desktop);
	TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
	g_assert_false(lattice_tray_get_available(f.tray));
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpuint(f.desktop->registered->len, ==, 1);
	spin(2 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 0);

	/* the watcher stays and its host goes and comes */
	f.desktop->host = FALSE;
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierHostUnregistered", NULL, NULL);
	TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
	f.desktop->host = TRUE;
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierHostRegistered", NULL, NULL);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	spin(2 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 0);

	/* the watcher drops our icon: it is registered again */
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierItemUnregistered",
	                              g_variant_new("(s)", g_ptr_array_index(f.desktop->registered, 0)), NULL);
	TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	g_assert_cmpuint(f.desktop->registered->len, ==, 2);
	fixture_clear(&f);
}

static void
test_lost(void)
{
	Fixture f;

	if (!fixture_init(&f, TRUE))
		return;
	set_option(&f, "ui.tray", TRUE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	fixture_tray(&f);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));

	/* open: losing the tray changes nothing */
	desktop_tray_down(f.desktop);
	TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
	spin(2 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 0);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));

	/* hidden, and nobody on the bus knows of a lock screen */
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	desktop_tray_down(f.desktop);
	TH_WAIT_UNTIL(f.shows == 1);
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);

	/* behind the lock screen it stays hidden, also after the tray's moment
	 * is over; the tray is back soon after the screen is unlocked */
	desktop_saver_up(f.desktop);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	lattice_tray_set_window_state(f.tray, FALSE, FALSE);
	desktop_tray_down(f.desktop);
	desktop_saver_set(f.desktop, TRUE);
	TH_WAIT_UNTIL(f.desktop->saver_asked == 1);
	spin(3 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 1);
	/* nonsense from the locker is no unlock */
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/org/gnome/ScreenSaver", SAVER, "ActiveChanged",
	                              g_variant_new("(s)", "no"), NULL);
	spin(2 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 1);
	desktop_saver_set(f.desktop, FALSE);
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	spin(3 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 1);

	/* unlocked and no tray comes back: the window does */
	desktop_tray_down(f.desktop);
	desktop_saver_set(f.desktop, TRUE);
	TH_WAIT_UNTIL(f.desktop->saver_asked == 2);
	spin(2 * GRACE_MS);
	desktop_saver_set(f.desktop, FALSE);
	TH_WAIT_UNTIL(f.shows == 2);
	/* said once */
	lattice_tray_set_window_state(f.tray, TRUE, TRUE);
	spin(3 * GRACE_MS);
	g_assert_cmpuint(f.shows, ==, 2);
	fixture_clear(&f);
}

static void
test_hostile_watcher(void)
{
	static const WatcherMode modes[] = { WATCHER_REFUSES, WATCHER_SILENT, WATCHER_WRONG_TYPE, WATCHER_NO_PROPERTY };
	Fixture f;
	guint i;

	if (!fixture_init(&f, TRUE))
		return;
	set_option(&f, "ui.tray", TRUE);
	set_option(&f, "ui.close_to_tray", TRUE);
	fixture_tray(&f);
	for (i = 0; i < G_N_ELEMENTS(modes); i++)
	{
		desktop_tray_up(f.desktop, modes[i]);
		TH_WAIT_UNTIL(f.desktop->registered->len == 1);
		spin(100);
		/* no icon: closing quits, as without a tray */
		g_assert_false(lattice_tray_get_shown(f.tray));
		g_assert_false(lattice_tray_get_close_hides(f.tray));
		g_assert_nonnull(lattice_tray_get_option_notice(f.tray, "ui.tray"));
		desktop_tray_down(f.desktop);
		spin(20);
	}
	/* a watcher nobody draws for */
	f.desktop->host = FALSE;
	desktop_tray_up(f.desktop, WATCHER_GOOD);
	TH_WAIT_UNTIL(f.desktop->registered->len == 1);
	spin(50);
	g_assert_false(lattice_tray_get_available(f.tray));
	g_assert_false(lattice_tray_get_close_hides(f.tray));
	f.desktop->host = TRUE;
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierHostRegistered", NULL, NULL);
	TH_WAIT_UNTIL(lattice_tray_get_shown(f.tray));
	/* signals with the wrong content, or about somebody else's icon */
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierItemUnregistered", g_variant_new("(i)", 7), NULL);
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
	                              "StatusNotifierItemUnregistered", g_variant_new("(s)", ""), NULL);
	{
		g_autofree gchar *longer = g_strconcat(g_ptr_array_index(f.desktop->registered, 0), "9", NULL);

		g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER,
		                              "StatusNotifierItemUnregistered", g_variant_new("(s)", longer), NULL);
	}
	g_dbus_connection_emit_signal(f.desktop->conn, NULL, "/StatusNotifierWatcher", WATCHER, "Surprise",
	                              g_variant_new("(s)", "boo"), NULL);
	spin(50);
	g_assert_true(lattice_tray_get_shown(f.tray));
	/* another program that is not the watcher says the icon is gone */
	{
		g_autoptr(GDBusConnection) liar = connect_test_bus();

		g_dbus_connection_emit_signal(liar, NULL, "/StatusNotifierWatcher", WATCHER, "StatusNotifierItemUnregistered",
		                              g_variant_new("(s)", g_ptr_array_index(f.desktop->registered, 0)), NULL);
		g_dbus_connection_flush_sync(liar, NULL, NULL);
		spin(50);
		g_dbus_connection_close_sync(liar, NULL, NULL);
	}
	g_assert_true(lattice_tray_get_shown(f.tray));
	/* a program that asks to hide the window after the icon went */
	{
		g_autofree gchar *service = g_strdup(g_ptr_array_index(f.desktop->registered, 0));

		desktop_tray_down(f.desktop);
		TH_WAIT_UNTIL(!lattice_tray_get_shown(f.tray));
		g_ptr_array_add(f.desktop->registered, g_steal_pointer(&service));
		menu_click(&f, 2);
		g_variant_unref(must_call(&f, "/StatusNotifierItem", ITEM, "Activate", g_variant_new("(ii)", 0, 0), "()"));
		g_assert_cmpuint(f.hides, ==, 0);
	}
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *daemon = NULL;
	gint status;

	/* with a bus GIO would load GVfs, which asks it for a daemon */
	g_setenv("GIO_USE_VFS", "local", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/tray/count", test_count);
	g_test_add_func("/tray/pixmap", test_pixmap);
	g_test_add_func("/tray/off-by-default", test_off_by_default);
	g_test_add_func("/tray/item", test_item);
	g_test_add_func("/tray/menu", test_menu);
	g_test_add_func("/tray/live", test_live);
	g_test_add_func("/tray/accounts", test_accounts);
	g_test_add_func("/tray/app-lock", test_app_lock);
	g_test_add_func("/tray/restart", test_restart);
	g_test_add_func("/tray/lost", test_lost);
	g_test_add_func("/tray/daemon-icon", test_daemon_icon);
	g_test_add_func("/tray/frontend", test_frontend);
	g_test_add_func("/tray/hostile-watcher", test_hostile_watcher);
	/* a private bus of our own; never the session's */
	daemon = g_find_program_in_path("dbus-daemon");
	if (daemon != NULL)
	{
		test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
		g_test_dbus_up(test_bus);
	}
	status = g_test_run();
	if (test_bus != NULL)
	{
		g_test_dbus_down(test_bus);
		g_object_unref(test_bus);
	}
	return status;
}
