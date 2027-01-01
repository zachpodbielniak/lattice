/* lattice-tray.c - the icon in the desktop's tray and its menu
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The KDE StatusNotifierItem interface and its menu (com.canonical.
 * dbusmenu), spoken over GIO: no toolkit, no GTK3 indicator library.  KDE
 * hosts such icons natively, GNOME with the AppIndicator extension, most
 * panels of other desktops do too.
 *
 *   org.kde.StatusNotifierWatcher   the desktop's: icons register with it
 *   /StatusNotifierItem             ours: the pixmap, the tooltip, Activate
 *   /MenuBar                        ours: Show, Hide and Quit; the
 *                                   daemon's: Open, Restart and Stop
 *
 * The icon is shown (#LatticeTray:shown) when ui.tray is on, the watcher
 * took our registration and it says a host draws the icons.  Only then may
 * closing the window hide it (lattice_tray_get_close_hides()).  When the
 * icon is lost while the window is hidden, ::show-window brings the window
 * back after a moment, so that lattice is never out of reach.  A tray that
 * restarts is back within that moment, and while the screen is locked
 * lattice waits: GNOME switches its extensions off behind the lock screen,
 * the tray with them.
 *
 * Nothing private is on the bus: the unread count over every account, no
 * text, no names, and no count while the app lock is closed.  Every
 * program of the session can call these objects, so all they do is ask the
 * frontend to show or hide the window or to quit; they never unlock.
 *
 * The frontend draws the pixmap (with #LatticeTray:count-label in it),
 * says what its window does (lattice_tray_set_window_state()) and acts on
 * the signals.
 *
 * The daemon's icon (lattice_tray_new_for_daemon()) says that lattice runs
 * in the background and is how it is reached without a window.  It has no
 * window to hide, so it is there as long as the daemon is, with
 * daemon.tray.  That it runs is no secret; how much is unread is, so the
 * count still needs ui.tray.
 */

#include "lattice.h"

#include <string.h>
#include <unistd.h>

#define WATCHER_NAME  "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH  "/StatusNotifierWatcher"
#define WATCHER_IFACE "org.kde.StatusNotifierWatcher"
#define ITEM_PATH     "/StatusNotifierItem"
#define ITEM_IFACE    "org.kde.StatusNotifierItem"
#define MENU_PATH     "/MenuBar"
#define MENU_IFACE    "com.canonical.dbusmenu"
#define PROPS_IFACE   "org.freedesktop.DBus.Properties"

/* the installed icon (data/org.lattice.Client.desktop.in), until the
 * frontend has drawn one */
#define FALLBACK_ICON "org.lattice.Client"

#define PIXMAPS_TYPE  "a(iiay)"

/* the menu's items: fixed ids, so a host's stale copy of the menu still
 * does what it says */
#define MENU_ROOT      (0)
#define MENU_SHOW      (1)
#define MENU_HIDE      (2)
#define MENU_SEPARATOR (3)
#define MENU_QUIT      (4)
#define MENU_RESTART   (5)
#define MENU_STOP      (6)

/* what each kind of icon has in its menu, in order */
static const gint window_menu[] = { MENU_SHOW, MENU_HIDE, MENU_SEPARATOR, MENU_QUIT };
static const gint daemon_menu[] = { MENU_SHOW, MENU_SEPARATOR, MENU_RESTART, MENU_STOP };
#define MENU_ITEMS (4)

/* the most ids one menu call may name, and the longest activation token */
#define MENU_MAX_IDS   (64)
#define TOKEN_MAX      (512)

/* counts above this are shown as "99+" */
#define COUNT_MAX      (99)

/* unread changes are gathered for this long: a first sync changes the
 * total with every room */
#define REFRESH_MS     (100)

/* a watcher that fails or does not answer is asked again, a little later
 * each time */
static const guint retry_seconds[] = { 2, 10, 30, 60 };

/* while the screen is locked: look again this often, should the desktop
 * not tell that it was unlocked */
#define LOCKED_POLL_SECONDS (60)

/* who knows whether the screen is locked (the name is also the interface) */
static const struct
{
	const gchar *name;
	const gchar *path;
} savers[] = {
	{ "org.gnome.ScreenSaver", "/org/gnome/ScreenSaver" },
	{ "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver" },
};

static const gchar item_xml[] =
	"<node>"
	" <interface name='" ITEM_IFACE "'>"
	"  <property name='Category' type='s' access='read'/>"
	"  <property name='Id' type='s' access='read'/>"
	"  <property name='Title' type='s' access='read'/>"
	"  <property name='Status' type='s' access='read'/>"
	"  <property name='WindowId' type='i' access='read'/>"
	"  <property name='IconThemePath' type='s' access='read'/>"
	"  <property name='Menu' type='o' access='read'/>"
	"  <property name='ItemIsMenu' type='b' access='read'/>"
	"  <property name='IconName' type='s' access='read'/>"
	"  <property name='IconPixmap' type='a(iiay)' access='read'/>"
	"  <property name='OverlayIconName' type='s' access='read'/>"
	"  <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
	"  <property name='AttentionIconName' type='s' access='read'/>"
	"  <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
	"  <property name='AttentionMovieName' type='s' access='read'/>"
	"  <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
	"  <method name='ProvideXdgActivationToken'><arg name='token' type='s' direction='in'/></method>"
	"  <method name='ContextMenu'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
	"  <method name='Activate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
	"  <method name='SecondaryActivate'><arg name='x' type='i' direction='in'/>"
	"   <arg name='y' type='i' direction='in'/></method>"
	"  <method name='Scroll'><arg name='delta' type='i' direction='in'/>"
	"   <arg name='orientation' type='s' direction='in'/></method>"
	"  <signal name='NewTitle'/>"
	"  <signal name='NewIcon'/>"
	"  <signal name='NewAttentionIcon'/>"
	"  <signal name='NewOverlayIcon'/>"
	"  <signal name='NewMenu'/>"
	"  <signal name='NewToolTip'/>"
	"  <signal name='NewStatus'><arg name='status' type='s'/></signal>"
	" </interface>"
	"</node>";

static const gchar menu_xml[] =
	"<node>"
	" <interface name='" MENU_IFACE "'>"
	"  <property name='Version' type='u' access='read'/>"
	"  <property name='TextDirection' type='s' access='read'/>"
	"  <property name='Status' type='s' access='read'/>"
	"  <property name='IconThemePath' type='as' access='read'/>"
	"  <method name='GetLayout'>"
	"   <arg name='parentId' type='i' direction='in'/><arg name='recursionDepth' type='i' direction='in'/>"
	"   <arg name='propertyNames' type='as' direction='in'/>"
	"   <arg name='revision' type='u' direction='out'/><arg name='layout' type='(ia{sv}av)' direction='out'/></method>"
	"  <method name='GetGroupProperties'>"
	"   <arg name='ids' type='ai' direction='in'/><arg name='propertyNames' type='as' direction='in'/>"
	"   <arg name='properties' type='a(ia{sv})' direction='out'/></method>"
	"  <method name='GetProperty'>"
	"   <arg name='id' type='i' direction='in'/><arg name='name' type='s' direction='in'/>"
	"   <arg name='value' type='v' direction='out'/></method>"
	"  <method name='Event'>"
	"   <arg name='id' type='i' direction='in'/><arg name='eventId' type='s' direction='in'/>"
	"   <arg name='data' type='v' direction='in'/><arg name='timestamp' type='u' direction='in'/></method>"
	"  <method name='EventGroup'>"
	"   <arg name='events' type='a(isvu)' direction='in'/><arg name='idErrors' type='ai' direction='out'/></method>"
	"  <method name='AboutToShow'>"
	"   <arg name='id' type='i' direction='in'/><arg name='needUpdate' type='b' direction='out'/></method>"
	"  <method name='AboutToShowGroup'>"
	"   <arg name='ids' type='ai' direction='in'/><arg name='updatesNeeded' type='ai' direction='out'/>"
	"   <arg name='idErrors' type='ai' direction='out'/></method>"
	"  <signal name='ItemsPropertiesUpdated'>"
	"   <arg name='updatedProps' type='a(ia{sv})'/><arg name='removedProps' type='a(ias)'/></signal>"
	"  <signal name='LayoutUpdated'><arg name='revision' type='u'/><arg name='parent' type='i'/></signal>"
	"  <signal name='ItemActivationRequested'><arg name='id' type='i'/><arg name='timestamp' type='u'/></signal>"
	" </interface>"
	"</node>";

/* One account whose unread messages count, and the list they are read from. */
typedef struct
{
	LatticeTray          *tray;       /* borrowed */
	LatticeAccount       *account;    /* NULL for the demo's list */
	LatticeRoomListModel *rooms;
} Source;

/**
 * LatticeTray:
 *
 * The icon in the desktop's tray, with the unread count and a small menu.
 */
struct _LatticeTray
{
	GObject          parent_instance;

	LatticeApp      *app;
	GDBusConnection *bus;              /* NULL: the frontend shows the icon itself */
	gboolean         daemon;           /* the daemon's icon, not a window's */

	/* the desktop's side */
	guint            watch_id;
	gchar           *watcher;          /* the watcher's unique name, or NULL */
	guint            watcher_sub;
	gboolean         host;             /* somebody draws the icons */
	GCancellable    *asking_host;
	guint            retry_id;
	guint            retries;

	/* our side, while ui.tray is on */
	gboolean         published;        /* without a bus: that is all there is */
	gchar           *service;          /* org.kde.StatusNotifierItem-PID-N */
	guint            name_id;
	gboolean         name_owned;
	guint            item_id;
	guint            menu_id;
	GCancellable    *registering;
	gboolean         registered;
	guint32          revision;         /* of the menu */
	GVariant        *pixmaps;          /* a(iiay), or NULL */
	gchar           *token;            /* ProvideXdgActivationToken, until used */

	/* what it says */
	GPtrArray       *sources;          /* Source */
	gchar           *count_label;
	gchar           *tooltip;
	guint            refresh_id;

	/* the window */
	gboolean         window_visible;
	gboolean         window_active;

	/* the icon was lost while the window is hidden */
	guint            grace_ms;
	guint            grace_id;
	GCancellable    *asking_saver;
	guint            saver_subs[G_N_ELEMENTS(savers)];
	guint            locked_poll_id;

	gboolean         available;        /* as last announced */
	gboolean         shown;
};

G_DEFINE_FINAL_TYPE(LatticeTray, lattice_tray, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_AVAILABLE,
	PROP_SHOWN,
	PROP_COUNT_LABEL,
	PROP_TOOLTIP,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_SHOW_WINDOW,
	SIGNAL_HIDE_WINDOW,
	SIGNAL_QUIT,
	SIGNAL_RESTART,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void update_shown(LatticeTray *self);
static void try_register(LatticeTray *self);
static void lost_begin(LatticeTray *self);
static void lost_end(LatticeTray *self);

static gboolean
option(
	LatticeTray *self,
	const gchar *key
){
	return lattice_config_get_boolean(lattice_app_get_config(self->app), key);
}

/* Whether the icon is wanted at all. */
static gboolean
wanted(
	LatticeTray *self
){
	return option(self, self->daemon ? "daemon.tray" : "ui.tray");
}

/* ── the unread count ────────────────────────────────────────────────── */

/**
 * lattice_tray_format_count:
 * @unread: unread messages
 *
 * Returns: (transfer full): the count as the icon shows it: "" for none,
 *   "99+" above 99
 */
gchar *
lattice_tray_format_count(
	guint unread
){
	if (unread == 0)
		return g_strdup("");
	if (unread > COUNT_MAX)
		return g_strdup_printf("%d+", COUNT_MAX);
	return g_strdup_printf("%u", unread);
}

static guint
total_unread(
	LatticeTray *self
){
	guint total = 0;
	guint i;

	for (i = 0; i < self->sources->len; i++)
	{
		Source *source = g_ptr_array_index(self->sources, i);
		guint n = lattice_room_list_model_get_total_unread(source->rooms);

		total = (total > G_MAXUINT - n) ? G_MAXUINT : total + n;
	}
	return total;
}

static void
emit_item_signal(
	LatticeTray *self,
	const gchar *name,
	GVariant    *parameters
){
	if (self->item_id != 0)
		g_dbus_connection_emit_signal(self->bus, NULL, ITEM_PATH, ITEM_IFACE, name, parameters, NULL);
}

/*
 * refresh:
 *
 * The count and the tooltip again: every account's unread total, nothing
 * while the app lock is closed.
 */
static void
refresh(
	LatticeTray *self
){
	g_autofree gchar *label = NULL;
	g_autofree gchar *tooltip = NULL;
	gboolean locked;
	guint unread;

	g_clear_handle_id(&self->refresh_id, g_source_remove);
	/* the total is on the session bus for anybody to read: ui.tray asks
	 * before it is turned on, and the daemon's icon does without it */
	locked = lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)) || !option(self, "ui.tray");
	unread = locked ? 0 : total_unread(self);
	label = lattice_tray_format_count(unread);
	/* locked: not even that there are none */
	if (locked)
		tooltip = g_strdup(self->daemon ? "Running in the background" : "");
	else if (unread == 0)
		tooltip = g_strdup("No unread messages");
	else
		tooltip = g_strdup_printf("%u unread message%s", unread, unread == 1 ? "" : "s");
	if (g_strcmp0(tooltip, self->tooltip) != 0)
	{
		g_free(self->tooltip);
		self->tooltip = g_steal_pointer(&tooltip);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TOOLTIP]);
		emit_item_signal(self, "NewToolTip", NULL);
	}
	/* the frontend draws the icon again on this (lattice_tray_set_icon()) */
	if (g_strcmp0(label, self->count_label) != 0)
	{
		g_free(self->count_label);
		self->count_label = g_steal_pointer(&label);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_COUNT_LABEL]);
	}
}

static gboolean
on_refresh_due(
	gpointer user_data
){
	LatticeTray *self = user_data;

	self->refresh_id = 0;
	refresh(self);
	return G_SOURCE_REMOVE;
}

static void
queue_refresh(
	LatticeTray *self
){
	if (self->refresh_id == 0)
		self->refresh_id = g_timeout_add(REFRESH_MS, on_refresh_due, self);
}

static void
on_unread(
	GObject    *rooms,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)rooms;
	(void)pspec;
	queue_refresh(user_data);
}

/* Locking hides the count at once. */
static void
on_locked(
	GObject    *lock,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)lock;
	(void)pspec;
	refresh(user_data);
}

static void
source_set_rooms(
	Source               *source,
	LatticeRoomListModel *rooms
){
	if (source->rooms == rooms)
		return;
	if (source->rooms != NULL)
		g_signal_handlers_disconnect_by_data(source->rooms, source->tray);
	g_set_object(&source->rooms, rooms);
	g_signal_connect(rooms, "notify::total-unread", G_CALLBACK(on_unread), source->tray);
}

static void
source_free(
	gpointer data
){
	Source *source = data;

	if (source->rooms != NULL)
		g_signal_handlers_disconnect_by_data(source->rooms, source->tray);
	if (source->account != NULL)
		g_signal_handlers_disconnect_by_data(source->account, source);
	g_clear_object(&source->rooms);
	g_clear_object(&source->account);
	g_free(source);
}

/* An account signed in or out: its list is another object now. */
static void
on_account_rooms(
	LatticeAccount *account,
	gpointer        user_data
){
	Source *source = user_data;

	source_set_rooms(source, lattice_account_get_rooms(account));
	queue_refresh(source->tray);
}

static void
add_source(
	LatticeTray          *self,
	LatticeAccount       *account,
	LatticeRoomListModel *rooms
){
	Source *source = g_new0(Source, 1);

	source->tray = self;
	source->account = account != NULL ? g_object_ref(account) : NULL;
	source_set_rooms(source, rooms);
	if (account != NULL)
		g_signal_connect(account, "rooms-changed", G_CALLBACK(on_account_rooms), source);
	g_ptr_array_add(self->sources, source);
}

/* Every account's room list, not only the active one's: each of them
 * syncs and notifies.  The demo has one list of its own. */
static void
follow_accounts(
	LatticeTray *self
){
	GListModel *accounts;
	guint i;

	g_ptr_array_set_size(self->sources, 0);
	if (lattice_app_get_demo(self->app))
		add_source(self, NULL, lattice_app_get_rooms(self->app));
	else
	{
		accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
		for (i = 0; i < g_list_model_get_n_items(accounts); i++)
		{
			g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

			add_source(self, account, lattice_account_get_rooms(account));
		}
	}
	queue_refresh(self);
}

static void
on_accounts_changed(
	GListModel *accounts,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)accounts;
	(void)position;
	(void)removed;
	(void)added;
	follow_accounts(user_data);
}

static void
on_demo(
	GObject    *app,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)app;
	(void)pspec;
	follow_accounts(user_data);
}

/* ── what a click asks for ───────────────────────────────────────────── */

static void
ask_show(
	LatticeTray *self
){
	g_autofree gchar *token = g_steal_pointer(&self->token);

	g_signal_emit(self, signals[SIGNAL_SHOW_WINDOW], 0, token);
}

/* Any program of the session may ask; without an icon nobody could bring
 * the window back, so nothing hides then. */
static void
ask_hide(
	LatticeTray *self
){
	g_clear_pointer(&self->token, g_free);
	if (self->shown)
		g_signal_emit(self, signals[SIGNAL_HIDE_WINDOW], 0);
}

/* ── the menu (com.canonical.dbusmenu) ───────────────────────────────── */

static const gint *
menu_items(
	LatticeTray *self
){
	return self->daemon ? daemon_menu : window_menu;
}

static gboolean
menu_id_known(
	LatticeTray *self,
	gint         id
){
	guint i;

	for (i = 0; i < MENU_ITEMS; i++)
	{
		if (menu_items(self)[i] == id)
			return TRUE;
	}
	return id == MENU_ROOT;
}

static const gchar *
menu_label(
	gint id
){
	switch (id)
	{
	case MENU_SHOW:
		return "Show lattice";
	case MENU_HIDE:
		return "Hide lattice";
	case MENU_RESTART:
		return "Restart the daemon";
	case MENU_STOP:
		return "Stop the daemon";
	case MENU_QUIT:
	default:
		return "Quit lattice";
	}
}

/* Property @name of item @id, or NULL when it has the protocol's default. */
static GVariant *
menu_property(
	LatticeTray *self,
	gint         id,
	const gchar *name
){
	if (strcmp(name, "children-display") == 0)
		return id == MENU_ROOT ? g_variant_new_string("submenu") : NULL;
	if (id == MENU_ROOT)
		return NULL;
	if (strcmp(name, "type") == 0)
		return id == MENU_SEPARATOR ? g_variant_new_string("separator") : NULL;
	if (strcmp(name, "visible") == 0)
		return g_variant_new_boolean(id != MENU_HIDE || self->window_visible);
	if (id == MENU_SEPARATOR)
		return NULL;
	if (strcmp(name, "enabled") == 0)
		return g_variant_new_boolean(TRUE);
	if (strcmp(name, "label") == 0)
		return g_variant_new_string(menu_label(id));
	return NULL;
}

/* Item @id's properties as a{sv}: those in @names, or all when it is empty. */
static GVariant *
menu_properties(
	LatticeTray         *self,
	gint                 id,
	const gchar * const *names
){
	static const gchar *const all[] = { "type", "label", "enabled", "visible", "children-display" };
	GVariantBuilder builder;
	guint i;

	g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
	for (i = 0; i < G_N_ELEMENTS(all); i++)
	{
		GVariant *value;

		if (names != NULL && names[0] != NULL && !g_strv_contains(names, all[i]))
			continue;
		value = menu_property(self, id, all[i]);
		if (value != NULL)
			g_variant_builder_add(&builder, "{sv}", all[i], value);
	}
	return g_variant_builder_end(&builder);
}

/* Item @id and, with @children, what is below it: (ia{sv}av). */
static GVariant *
menu_layout(
	LatticeTray         *self,
	gint                 id,
	gboolean             children,
	const gchar * const *names
){
	GVariantBuilder below;
	guint i;

	g_variant_builder_init(&below, G_VARIANT_TYPE("av"));
	for (i = 0; children && id == MENU_ROOT && i < MENU_ITEMS; i++)
		g_variant_builder_add(&below, "v", menu_layout(self, menu_items(self)[i], FALSE, names));
	return g_variant_new("(i@a{sv}av)", id, menu_properties(self, id, names), &below);
}

/* Hide comes and goes with the window: said both ways, since hosts differ
 * in which signal they follow. */
static void
menu_changed(
	LatticeTray *self
){
	GVariantBuilder updated;

	self->revision++;
	if (self->menu_id == 0)
		return;
	g_variant_builder_init(&updated, G_VARIANT_TYPE("a(ia{sv})"));
	g_variant_builder_add(&updated, "(i@a{sv})", MENU_HIDE, menu_properties(self, MENU_HIDE, NULL));
	g_dbus_connection_emit_signal(self->bus, NULL, MENU_PATH, MENU_IFACE, "ItemsPropertiesUpdated",
	                              g_variant_new("(a(ia{sv})@a(ias))", &updated,
	                                            g_variant_new_array(G_VARIANT_TYPE("(ias)"), NULL, 0)), NULL);
	g_dbus_connection_emit_signal(self->bus, NULL, MENU_PATH, MENU_IFACE, "LayoutUpdated",
	                              g_variant_new("(ui)", self->revision, MENU_ROOT), NULL);
}

/* Only a click does something; "opened", "closed" and "hovered" are news. */
static void
menu_event(
	LatticeTray *self,
	gint         id,
	const gchar *event
){
	if (strcmp(event, "clicked") != 0)
		return;
	if (id == MENU_SHOW)
		ask_show(self);
	else if (id == MENU_HIDE)
		ask_hide(self);
	else if (id == MENU_QUIT || id == MENU_STOP)
		g_signal_emit(self, signals[SIGNAL_QUIT], 0);
	else if (id == MENU_RESTART)
		g_signal_emit(self, signals[SIGNAL_RESTART], 0);
}

static void
menu_unknown_id(
	GDBusMethodInvocation *invocation,
	gint                   id
){
	g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
	                                      "The menu has no item %d", id);
}

/* GetGroupProperties: every named item, or all of them for an empty list. */
static void
menu_group_properties(
	LatticeTray           *self,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation
){
	g_autoptr(GVariant) ids = NULL;
	g_autofree const gchar **names = NULL;
	GVariantBuilder out;
	gsize n;
	gsize i;

	g_variant_get(parameters, "(@ai^a&s)", &ids, &names);
	g_variant_builder_init(&out, G_VARIANT_TYPE("a(ia{sv})"));
	n = g_variant_n_children(ids);
	if (n == 0)
	{
		guint k;

		g_variant_builder_add(&out, "(i@a{sv})", MENU_ROOT, menu_properties(self, MENU_ROOT, names));
		for (k = 0; k < MENU_ITEMS; k++)
			g_variant_builder_add(&out, "(i@a{sv})", menu_items(self)[k],
			                      menu_properties(self, menu_items(self)[k], names));
	}
	for (i = 0; i < MIN(n, MENU_MAX_IDS); i++)
	{
		gint id;

		g_variant_get_child(ids, i, "i", &id);
		if (menu_id_known(self, id))
			g_variant_builder_add(&out, "(i@a{sv})", id, menu_properties(self, id, names));
	}
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(ia{sv}))", &out));
}

/* EventGroup: events of several items at once; unknown ids come back. */
static void
menu_event_group(
	LatticeTray           *self,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation
){
	g_autoptr(GVariant) events = NULL;
	GVariantBuilder errors;
	gsize n;
	gsize i;

	g_variant_get(parameters, "(@a(isvu))", &events);
	n = MIN(g_variant_n_children(events), MENU_MAX_IDS);
	g_variant_builder_init(&errors, G_VARIANT_TYPE("ai"));
	for (i = 0; i < n; i++)
	{
		gint id;

		g_variant_get_child(events, i, "(isvu)", &id, NULL, NULL, NULL);
		if (!menu_id_known(self, id))
			g_variant_builder_add(&errors, "i", id);
	}
	/* the answer first: an event may end the program */
	g_dbus_method_invocation_return_value(invocation, g_variant_new("(ai)", &errors));
	for (i = 0; i < n; i++)
	{
		g_autofree gchar *event = NULL;
		gint id;

		g_variant_get_child(events, i, "(isvu)", &id, &event, NULL, NULL);
		if (menu_id_known(self, id))
			menu_event(self, id, event);
	}
}

static void
menu_method(
	GDBusConnection       *connection,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	g_autoptr(LatticeTray) self = g_object_ref(LATTICE_TRAY(user_data));
	gint id;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	if (strcmp(method, "GetLayout") == 0)
	{
		g_autofree const gchar **names = NULL;
		gint depth;

		g_variant_get(parameters, "(ii^a&s)", &id, &depth, &names);
		if (!menu_id_known(self, id))
			menu_unknown_id(invocation, id);
		else
			g_dbus_method_invocation_return_value(invocation, g_variant_new("(u@(ia{sv}av))", self->revision,
			                                      menu_layout(self, id, depth != 0, names)));
	}
	else if (strcmp(method, "GetGroupProperties") == 0)
		menu_group_properties(self, parameters, invocation);
	else if (strcmp(method, "GetProperty") == 0)
	{
		const gchar *name;
		GVariant *value;

		g_variant_get(parameters, "(i&s)", &id, &name);
		value = menu_id_known(self, id) ? menu_property(self, id, name) : NULL;
		if (value == NULL)
			g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
			                                      "Item %d has no such property", id);
		else
			g_dbus_method_invocation_return_value(invocation, g_variant_new("(v)", value));
	}
	else if (strcmp(method, "Event") == 0)
	{
		const gchar *event;

		g_variant_get(parameters, "(i&svu)", &id, &event, NULL, NULL);
		if (!menu_id_known(self, id))
		{
			menu_unknown_id(invocation, id);
			return;
		}
		/* the answer first: Quit ends the program.  @parameters lives as
		 * long as the invocation, which the answer lets go of */
		{
			g_autofree gchar *kept = g_strdup(event);

			g_dbus_method_invocation_return_value(invocation, NULL);
			menu_event(self, id, kept);
		}
	}
	else if (strcmp(method, "EventGroup") == 0)
		menu_event_group(self, parameters, invocation);
	else if (strcmp(method, "AboutToShow") == 0)
		/* the menu is always up to date */
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", FALSE));
	else
		/* AboutToShowGroup */
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(@ai@ai)",
			g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0), g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0)));
}

static GVariant *
menu_get_property(
	GDBusConnection  *connection,
	const gchar      *sender,
	const gchar      *path,
	const gchar      *interface,
	const gchar      *name,
	GError          **error,
	gpointer          user_data
){
	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)error;
	(void)user_data;
	if (strcmp(name, "Version") == 0)
		return g_variant_new_uint32(3);
	if (strcmp(name, "TextDirection") == 0)
		return g_variant_new_string("ltr");
	if (strcmp(name, "Status") == 0)
		return g_variant_new_string("normal");
	/* IconThemePath */
	return g_variant_new_strv(NULL, 0);
}

static const GDBusInterfaceVTable menu_vtable = { menu_method, menu_get_property, NULL, { 0 } };

/* ── the icon (org.kde.StatusNotifierItem) ───────────────────────────── */

static void
item_method(
	GDBusConnection       *connection,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *interface,
	const gchar           *method,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	g_autoptr(LatticeTray) self = g_object_ref(LATTICE_TRAY(user_data));
	gboolean activate = strcmp(method, "Activate") == 0;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	if (strcmp(method, "ProvideXdgActivationToken") == 0)
	{
		const gchar *token;

		/* for the Activate or the menu click that follows */
		g_variant_get(parameters, "(&s)", &token);
		g_clear_pointer(&self->token, g_free);
		if (*token != '\0' && strlen(token) <= TOKEN_MAX)
			self->token = g_strdup(token);
	}
	/* ContextMenu, SecondaryActivate and Scroll do nothing: the menu is
	 * the desktop's to open (Menu), and there is nothing to scroll */
	g_dbus_method_invocation_return_value(invocation, NULL);
	if (!activate)
		return;
	/* a click toggles: the window in use hides, any other comes up */
	if (self->window_visible && self->window_active)
		ask_hide(self);
	else
		ask_show(self);
}

static GVariant *
item_get_property(
	GDBusConnection  *connection,
	const gchar      *sender,
	const gchar      *path,
	const gchar      *interface,
	const gchar      *name,
	GError          **error,
	gpointer          user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)error;
	if (strcmp(name, "Category") == 0)
		return g_variant_new_string("Communications");
	if (strcmp(name, "Id") == 0)
		return g_variant_new_string(self->daemon ? "lattice-daemon" : "lattice");
	if (strcmp(name, "Title") == 0)
		return g_variant_new_string("lattice");
	if (strcmp(name, "Status") == 0)
		return g_variant_new_string("Active");
	if (strcmp(name, "WindowId") == 0)
		return g_variant_new_int32(0);
	if (strcmp(name, "Menu") == 0)
		return g_variant_new_object_path(MENU_PATH);
	if (strcmp(name, "ItemIsMenu") == 0)
		return g_variant_new_boolean(FALSE);
	/* hosts prefer a name to a pixmap, and the count is in the pixmap */
	if (strcmp(name, "IconName") == 0)
		return g_variant_new_string(self->pixmaps != NULL ? "" : FALLBACK_ICON);
	if (strcmp(name, "IconPixmap") == 0 && self->pixmaps != NULL)
		return g_variant_ref(self->pixmaps);
	if (strcmp(name, "ToolTip") == 0)
		return g_variant_new("(s@a(iiay)ss)", "", g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0), "lattice",
		                     self->tooltip);
	if (g_str_has_suffix(name, "Pixmap"))
		return g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0);
	/* the overlay and attention icons, the theme path: not used */
	return g_variant_new_string("");
}

static const GDBusInterfaceVTable item_vtable = { item_method, item_get_property, NULL, { 0 } };

/* ── registering with the watcher ────────────────────────────────────── */

static gboolean
on_retry(
	gpointer user_data
);

/* The watcher failed us: ask again later, as long as it is there. */
static void
retry_later(
	LatticeTray *self
){
	guint seconds;

	if (self->retry_id != 0 || self->watcher == NULL)
		return;
	seconds = retry_seconds[MIN(self->retries, G_N_ELEMENTS(retry_seconds) - 1)];
	self->retries++;
	self->retry_id = g_timeout_add_seconds(seconds, on_retry, self);
}

static void
on_host_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTray) self = user_data;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GVariant) value = NULL;
	g_autoptr(GError) error = NULL;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	g_clear_object(&self->asking_host);
	if (reply != NULL)
		g_variant_get(reply, "(v)", &value);
	/* anything but a plain yes is a no */
	self->host = value != NULL && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value);
	if (reply == NULL)
	{
		g_debug("tray: the watcher does not say whether it has a host: %s", error->message);
		retry_later(self);
	}
	update_shown(self);
}

static void
ask_host(
	LatticeTray *self
){
	if (self->watcher == NULL)
		return;
	/* only the newest answer counts */
	if (self->asking_host != NULL)
		g_cancellable_cancel(self->asking_host);
	g_clear_object(&self->asking_host);
	self->asking_host = g_cancellable_new();
	g_dbus_connection_call(self->bus, self->watcher, WATCHER_PATH, PROPS_IFACE, "Get",
	                       g_variant_new("(ss)", WATCHER_IFACE, "IsStatusNotifierHostRegistered"),
	                       G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, self->asking_host,
	                       on_host_answer, g_object_ref(self));
}

static void
on_registered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTray) self = user_data;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	g_clear_object(&self->registering);
	self->registered = reply != NULL;
	if (reply != NULL)
		self->retries = 0;
	else
	{
		g_debug("tray: the watcher did not take the icon: %s", error->message);
		retry_later(self);
	}
	update_shown(self);
}

static void
try_register(
	LatticeTray *self
){
	if (self->watcher == NULL || !self->name_owned || self->item_id == 0 || self->registered ||
	    self->registering != NULL)
		return;
	self->registering = g_cancellable_new();
	g_dbus_connection_call(self->bus, self->watcher, WATCHER_PATH, WATCHER_IFACE, "RegisterStatusNotifierItem",
	                       g_variant_new("(s)", self->service), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, -1,
	                       self->registering, on_registered, g_object_ref(self));
}

static gboolean
on_retry(
	gpointer user_data
){
	LatticeTray *self = user_data;

	self->retry_id = 0;
	if (!self->host)
		ask_host(self);
	try_register(self);
	return G_SOURCE_REMOVE;
}

/* The watcher's news: hosts come and go, and it may drop an icon. */
static void
on_watcher_signal(
	GDBusConnection *connection,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *signal,
	GVariant        *parameters,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	if (strcmp(signal, "StatusNotifierHostRegistered") == 0 || strcmp(signal, "StatusNotifierHostUnregistered") == 0)
	{
		/* one host of several may have gone: the property knows */
		ask_host(self);
		return;
	}
	if (strcmp(signal, "StatusNotifierItemUnregistered") == 0 &&
	    g_variant_is_of_type(parameters, G_VARIANT_TYPE("(s)")) && self->registered)
	{
		const gchar *item;

		/* the service we gave, some watchers append our object's path */
		g_variant_get(parameters, "(&s)", &item);
		if (!g_str_has_prefix(item, self->service) ||
		    (item[strlen(self->service)] != '\0' && item[strlen(self->service)] != '/'))
			return;
		self->registered = FALSE;
		update_shown(self);
		retry_later(self);
	}
}

/* Forgets what the watcher that went (or is replaced) told us. */
static void
watcher_gone(
	LatticeTray *self
){
	if (self->asking_host != NULL)
		g_cancellable_cancel(self->asking_host);
	g_clear_object(&self->asking_host);
	if (self->registering != NULL)
		g_cancellable_cancel(self->registering);
	g_clear_object(&self->registering);
	g_clear_handle_id(&self->retry_id, g_source_remove);
	if (self->watcher_sub != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->watcher_sub);
	self->watcher_sub = 0;
	g_clear_pointer(&self->watcher, g_free);
	self->host = FALSE;
	self->registered = FALSE;
	self->retries = 0;
}

static void
on_watcher_appeared(
	GDBusConnection *connection,
	const gchar     *name,
	const gchar     *owner,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)name;
	watcher_gone(self);
	self->watcher = g_strdup(owner);
	/* from this owner only */
	self->watcher_sub = g_dbus_connection_signal_subscribe(connection, owner, WATCHER_IFACE, NULL, WATCHER_PATH,
	                                                       NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_watcher_signal, self,
	                                                       NULL);
	ask_host(self);
	try_register(self);
	update_shown(self);
}

static void
on_watcher_vanished(
	GDBusConnection *connection,
	const gchar     *name,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)connection;
	(void)name;
	watcher_gone(self);
	update_shown(self);
}

static void
on_name_acquired(
	GDBusConnection *connection,
	const gchar     *name,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)connection;
	(void)name;
	self->name_owned = TRUE;
	try_register(self);
}

static void
on_name_lost(
	GDBusConnection *connection,
	const gchar     *name,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)connection;
	(void)name;
	self->name_owned = FALSE;
	self->registered = FALSE;
	update_shown(self);
}

/*
 * publish:
 *
 * Puts the icon on the bus: the two objects, then the name the KDE
 * specification asks for (org.kde.StatusNotifierItem-PID-N), then the
 * registration once the name is ours.
 */
static void
publish(
	LatticeTray *self
){
	static guint counter = 0;
	g_autoptr(GDBusNodeInfo) item = NULL;
	g_autoptr(GDBusNodeInfo) menu = NULL;
	g_autoptr(GError) error = NULL;

	self->published = TRUE;
	if (self->bus == NULL || self->name_id != 0)
		return;
	item = g_dbus_node_info_new_for_xml(item_xml, NULL);
	menu = g_dbus_node_info_new_for_xml(menu_xml, NULL);
	self->menu_id = g_dbus_connection_register_object(self->bus, MENU_PATH, menu->interfaces[0], &menu_vtable, self,
	                                                  NULL, &error);
	if (self->menu_id != 0)
		self->item_id = g_dbus_connection_register_object(self->bus, ITEM_PATH, item->interfaces[0], &item_vtable,
		                                                  self, NULL, &error);
	if (self->item_id == 0)
	{
		g_warning("tray: %s", error->message);
		if (self->menu_id != 0)
			g_dbus_connection_unregister_object(self->bus, self->menu_id);
		self->menu_id = 0;
		return;
	}
	g_free(self->service);
	self->service = g_strdup_printf(ITEM_IFACE "-%d-%u", (gint)getpid(), ++counter);
	self->name_id = g_bus_own_name_on_connection(self->bus, self->service, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
	                                             on_name_acquired, on_name_lost, self, NULL);
}

/* Takes the icon off again: hosts drop it when its name goes. */
static void
unpublish(
	LatticeTray *self
){
	self->published = FALSE;
	if (self->registering != NULL)
		g_cancellable_cancel(self->registering);
	g_clear_object(&self->registering);
	g_clear_handle_id(&self->name_id, g_bus_unown_name);
	self->name_owned = FALSE;
	self->registered = FALSE;
	if (self->item_id != 0)
		g_dbus_connection_unregister_object(self->bus, self->item_id);
	self->item_id = 0;
	if (self->menu_id != 0)
		g_dbus_connection_unregister_object(self->bus, self->menu_id);
	self->menu_id = 0;
	g_clear_pointer(&self->token, g_free);
}

/*
 * update_shown:
 *
 * Whether the desktop has a tray, and whether our icon is in it.  Losing
 * it with the window hidden starts the way back.
 */
static void
update_shown(
	LatticeTray *self
){
	gboolean available = self->bus == NULL || (self->watcher != NULL && self->host);
	gboolean shown = self->bus == NULL ? self->published : available && self->registered && self->item_id != 0;
	gboolean available_changed = available != self->available;
	gboolean shown_changed = shown != self->shown;

	self->available = available;
	self->shown = shown;
	if (shown)
		lost_end(self);
	else if (!self->window_visible)
		lost_begin(self);
	if (available_changed)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_AVAILABLE]);
	if (shown_changed)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SHOWN]);
}

static void
on_option_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	(void)config;
	(void)key;
	/* the count comes and goes with ui.tray, whatever shows the icon */
	queue_refresh(self);
	if (wanted(self))
	{
		publish(self);
		update_shown(self);
		return;
	}
	unpublish(self);
	update_shown(self);
	/* turned off, not lost: nothing to wait for */
	if (!self->window_visible)
	{
		lost_end(self);
		ask_show(self);
	}
}

/* ── the icon was lost while the window is hidden ────────────────────── */

static gboolean on_grace_over(gpointer user_data);

/* Stops waiting for the screen to be unlocked. */
static void
locked_wait_stop(
	LatticeTray *self
){
	guint i;

	g_clear_handle_id(&self->locked_poll_id, g_source_remove);
	for (i = 0; i < G_N_ELEMENTS(savers); i++)
	{
		if (self->saver_subs[i] != 0)
			g_dbus_connection_signal_unsubscribe(self->bus, self->saver_subs[i]);
		self->saver_subs[i] = 0;
	}
}

static void
lost_end(
	LatticeTray *self
){
	g_clear_handle_id(&self->grace_id, g_source_remove);
	if (self->asking_saver != NULL)
		g_cancellable_cancel(self->asking_saver);
	g_clear_object(&self->asking_saver);
	locked_wait_stop(self);
}

static void
lost_begin(
	LatticeTray *self
){
	/* under way already */
	if (self->grace_id != 0 || self->asking_saver != NULL || self->locked_poll_id != 0)
		return;
	self->grace_id = g_timeout_add(self->grace_ms, on_grace_over, self);
}

/* The screen was unlocked: the tray gets its moment to come back. */
static void
on_saver_signal(
	GDBusConnection *connection,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *signal,
	GVariant        *parameters,
	gpointer         user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);
	gboolean active = TRUE;

	(void)connection;
	(void)sender;
	(void)path;
	(void)interface;
	(void)signal;
	if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(b)")))
		return;
	g_variant_get(parameters, "(b)", &active);
	if (active)
		return;
	locked_wait_stop(self);
	lost_begin(self);
}

static gboolean
on_locked_poll(
	gpointer user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	self->locked_poll_id = 0;
	locked_wait_stop(self);
	(void)on_grace_over(self);
	return G_SOURCE_REMOVE;
}

/* The screen is locked: nobody can use a window now, and the tray may be
 * switched off only for as long as that lasts. */
static void
locked_wait(
	LatticeTray *self
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(savers); i++)
		self->saver_subs[i] = g_dbus_connection_signal_subscribe(self->bus, savers[i].name, savers[i].name,
		                                                         "ActiveChanged", savers[i].path, NULL,
		                                                         G_DBUS_SIGNAL_FLAGS_NONE, on_saver_signal, self,
		                                                         NULL);
	self->locked_poll_id = g_timeout_add_seconds(LOCKED_POLL_SECONDS, on_locked_poll, self);
}

/* One question to the screen lockers, asked in turn. */
typedef struct
{
	LatticeTray *tray;
	guint        saver;
} SaverQuestion;

static void ask_saver(LatticeTray *self, guint saver);

static void
on_saver_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree SaverQuestion *question = user_data;
	g_autoptr(LatticeTray) self = question->tray;
	g_autoptr(GVariant) reply = NULL;
	g_autoptr(GError) error = NULL;
	gboolean locked = FALSE;

	reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (reply != NULL)
		g_variant_get(reply, "(b)", &locked);
	if (!locked && question->saver + 1 < G_N_ELEMENTS(savers))
	{
		ask_saver(self, question->saver + 1);
		return;
	}
	g_clear_object(&self->asking_saver);
	if (locked)
	{
		locked_wait(self);
		return;
	}
	/* the tray is gone and somebody is there to see the window */
	if (!self->shown && !self->window_visible)
		ask_show(self);
}

static void
ask_saver(
	LatticeTray *self,
	guint        saver
){
	SaverQuestion *question = g_new0(SaverQuestion, 1);

	question->tray = g_object_ref(self);
	question->saver = saver;
	if (self->asking_saver == NULL)
		self->asking_saver = g_cancellable_new();
	g_dbus_connection_call(self->bus, savers[saver].name, savers[saver].path, savers[saver].name, "GetActive", NULL,
	                       G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, LATTICE_TRAY_GRACE_MS,
	                       self->asking_saver, on_saver_answer, question);
}

static gboolean
on_grace_over(
	gpointer user_data
){
	LatticeTray *self = LATTICE_TRAY(user_data);

	self->grace_id = 0;
	if (self->bus != NULL)
		ask_saver(self, 0);
	else if (!self->shown && !self->window_visible)
		ask_show(self);
	return G_SOURCE_REMOVE;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_tray_dispose(
	GObject *object
){
	LatticeTray *self = LATTICE_TRAY(object);

	g_clear_handle_id(&self->refresh_id, g_source_remove);
	lost_end(self);
	unpublish(self);
	watcher_gone(self);
	g_clear_handle_id(&self->watch_id, g_bus_unwatch_name);
	if (self->app != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->app, self);
		g_signal_handlers_disconnect_by_data(lattice_app_get_config(self->app), self);
		g_signal_handlers_disconnect_by_data(lattice_app_get_app_lock(self->app), self);
		g_signal_handlers_disconnect_by_data(
			lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app)), self);
	}
	g_clear_pointer(&self->sources, g_ptr_array_unref);
	g_clear_object(&self->bus);
	g_clear_object(&self->app);
	G_OBJECT_CLASS(lattice_tray_parent_class)->dispose(object);
}

static void
lattice_tray_finalize(
	GObject *object
){
	LatticeTray *self = LATTICE_TRAY(object);

	g_free(self->service);
	g_free(self->count_label);
	g_free(self->tooltip);
	g_clear_pointer(&self->pixmaps, g_variant_unref);
	G_OBJECT_CLASS(lattice_tray_parent_class)->finalize(object);
}

static void
lattice_tray_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeTray *self = LATTICE_TRAY(object);

	switch (prop_id)
	{
	case PROP_AVAILABLE:   g_value_set_boolean(value, self->available); break;
	case PROP_SHOWN:       g_value_set_boolean(value, self->shown); break;
	case PROP_COUNT_LABEL: g_value_set_string(value, self->count_label); break;
	case PROP_TOOLTIP:     g_value_set_string(value, self->tooltip); break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_tray_class_init(
	LatticeTrayClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_tray_dispose;
	object_class->finalize = lattice_tray_finalize;
	object_class->get_property = lattice_tray_get_property;

	/**
	 * LatticeTray:available:
	 *
	 * Whether the desktop has a tray that shows icons, whatever the
	 * options say.
	 */
	props[PROP_AVAILABLE] = g_param_spec_boolean("available", NULL, NULL, FALSE, ro);
	/**
	 * LatticeTray:shown:
	 *
	 * Whether lattice's icon is in the tray now: ui.tray is on, the tray
	 * took the icon and something draws it.
	 */
	props[PROP_SHOWN] = g_param_spec_boolean("shown", NULL, NULL, FALSE, ro);
	/**
	 * LatticeTray:count-label:
	 *
	 * The unread count to draw into the icon ("", "3", "99+"); "" while
	 * the app lock is closed.
	 */
	props[PROP_COUNT_LABEL] = g_param_spec_string("count-label", NULL, NULL, "", ro);
	/**
	 * LatticeTray:tooltip:
	 *
	 * What the icon's tooltip says under lattice's name: the unread count
	 * and nothing else.
	 */
	props[PROP_TOOLTIP] = g_param_spec_string("tooltip", NULL, NULL, "", ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeTray::show-window:
	 * @self: the tray
	 * @activation_token: (nullable): the desktop's activation token for the
	 *   click, to present the window with
	 *
	 * Show the window: the icon or Show in its menu was clicked, or the
	 * icon was lost while the window was hidden.  The app lock stays as it
	 * is.
	 */
	signals[SIGNAL_SHOW_WINDOW] = g_signal_new("show-window", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeTray::hide-window:
	 * @self: the tray
	 *
	 * Hide the window: the icon was clicked while the window is in use, or
	 * Hide in the menu.  Only emitted while the icon is shown.
	 */
	signals[SIGNAL_HIDE_WINDOW] = g_signal_new("hide-window", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeTray::quit:
	 * @self: the tray
	 *
	 * Quit in the menu, or Stop in the menu of the daemon's icon.
	 */
	signals[SIGNAL_QUIT] = g_signal_new("quit", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                    G_TYPE_NONE, 0);
	/**
	 * LatticeTray::restart:
	 * @self: the tray
	 *
	 * Restart in the menu of the daemon's icon.
	 */
	signals[SIGNAL_RESTART] = g_signal_new("restart", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_tray_init(
	LatticeTray *self
){
	self->sources = g_ptr_array_new_with_free_func(source_free);
	self->count_label = g_strdup("");
	self->tooltip = g_strdup("");
	self->grace_ms = LATTICE_TRAY_GRACE_MS;
	self->revision = 1;
	self->window_visible = TRUE;
}

/* What both kinds of icon start with. */
static LatticeTray *
tray_new(
	LatticeApp      *app,
	GDBusConnection *bus,
	gboolean         daemon
){
	LatticeTray *self;

	self = g_object_new(LATTICE_TYPE_TRAY, NULL);
	self->app = g_object_ref(app);
	self->bus = bus != NULL ? g_object_ref(bus) : NULL;
	self->daemon = daemon;
	g_signal_connect(lattice_app_get_config(app), "changed::ui.tray", G_CALLBACK(on_option_changed), self);
	if (daemon)
		g_signal_connect(lattice_app_get_config(app), "changed::daemon.tray", G_CALLBACK(on_option_changed), self);
	g_signal_connect(lattice_app_get_app_lock(app), "notify::locked", G_CALLBACK(on_locked), self);
	g_signal_connect(app, "notify::demo", G_CALLBACK(on_demo), self);
	g_signal_connect(lattice_account_manager_get_accounts(lattice_app_get_accounts(app)), "items-changed",
	                 G_CALLBACK(on_accounts_changed), self);
	follow_accounts(self);
	refresh(self);
	if (wanted(self))
		publish(self);
	if (bus == NULL)
	{
		update_shown(self);
		return self;
	}
	self->watch_id = g_bus_watch_name_on_connection(bus, WATCHER_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
	                                                on_watcher_appeared, on_watcher_vanished, self, NULL);
	return self;
}

/**
 * lattice_tray_new:
 * @app: the app
 * @bus: the session bus
 *
 * Follows the desktop's tray, ui.tray, every account's unread messages and
 * the app lock.  The icon appears once ui.tray is on and the desktop has a
 * tray, and comes back when the tray restarts.
 *
 * |[<!-- language="C" -->
 * LatticeTray *tray = lattice_tray_new (app, bus);
 *
 * g_signal_connect (tray, "show-window", G_CALLBACK (on_show), window);
 * g_signal_connect (tray, "hide-window", G_CALLBACK (on_hide), window);
 * g_signal_connect (tray, "quit", G_CALLBACK (on_quit), window);
 * g_signal_connect (tray, "notify::count-label", G_CALLBACK (draw), NULL);
 * ]|
 *
 * Returns: (transfer full): a new #LatticeTray
 */
LatticeTray *
lattice_tray_new(
	LatticeApp      *app,
	GDBusConnection *bus
){
	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(G_IS_DBUS_CONNECTION(bus), NULL);
	return tray_new(app, bus, FALSE);
}

/**
 * lattice_tray_new_for_frontend:
 * @app: the app
 *
 * The same without a session bus, for a desktop whose icons only its own
 * toolkit can show: the menu bar of macOS.  There always is a tray then, and
 * the icon is in it as long as ui.tray is on: the frontend shows one while
 * #LatticeTray:shown, with #LatticeTray:count-label and
 * #LatticeTray:tooltip, and does by itself what its menu says.
 * lattice_tray_set_icon() is not needed.
 *
 * Returns: (transfer full): a new #LatticeTray
 *
 * Since: 0.76.1
 */
LatticeTray *
lattice_tray_new_for_frontend(
	LatticeApp *app
){
	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	return tray_new(app, NULL, FALSE);
}

/**
 * lattice_tray_new_for_daemon:
 * @app: the daemon's client core
 * @bus: the session bus
 *
 * The icon of the lattice daemon, shown as long as it runs (`daemon.tray`).
 * Its menu opens a window (#LatticeTray::show-window), restarts the daemon
 * (#LatticeTray::restart) and stops it (#LatticeTray::quit).  The icon
 * goes with the object.
 *
 * Returns: (transfer full): the tray
 */
LatticeTray *
lattice_tray_new_for_daemon(
	LatticeApp      *app,
	GDBusConnection *bus
){
	LatticeTray *self;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(G_IS_DBUS_CONNECTION(bus), NULL);
	self = tray_new(app, bus, TRUE);
	lattice_tray_set_icon(self, lattice_tray_draw_icon(FALSE));
	return self;
}

/**
 * lattice_tray_get_available:
 * @self: a #LatticeTray
 *
 * Returns: #LatticeTray:available
 */
gboolean
lattice_tray_get_available(
	LatticeTray *self
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), FALSE);
	return self->available;
}

/**
 * lattice_tray_get_shown:
 * @self: a #LatticeTray
 *
 * Returns: #LatticeTray:shown
 */
gboolean
lattice_tray_get_shown(
	LatticeTray *self
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), FALSE);
	return self->shown;
}

/**
 * lattice_tray_get_count_label:
 * @self: a #LatticeTray
 *
 * Returns: (transfer none): #LatticeTray:count-label
 */
const gchar *
lattice_tray_get_count_label(
	LatticeTray *self
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), "");
	return self->count_label;
}

/**
 * lattice_tray_get_tooltip:
 * @self: a #LatticeTray
 *
 * Returns: (transfer none): #LatticeTray:tooltip
 */
const gchar *
lattice_tray_get_tooltip(
	LatticeTray *self
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), "");
	return self->tooltip;
}

/**
 * lattice_tray_get_close_hides:
 * @self: a #LatticeTray
 *
 * What closing the window does now: hide it (ui.close_to_tray is on and
 * the icon is really there to bring it back), or quit.
 *
 * Returns: %TRUE to hide the window, %FALSE to quit
 */
gboolean
lattice_tray_get_close_hides(
	LatticeTray *self
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), FALSE);
	return self->shown && option(self, "ui.close_to_tray");
}

/**
 * lattice_tray_get_option_notice:
 * @self: a #LatticeTray
 * @key: an option: "ui.tray" or "ui.close_to_tray"
 *
 * Why the option does nothing now, for the preferences.  Changes with
 * #LatticeTray:available, #LatticeTray:shown and the options.
 *
 * Returns: (transfer none) (nullable): one sentence, or %NULL when there
 *   is nothing to say
 */
const gchar *
lattice_tray_get_option_notice(
	LatticeTray *self,
	const gchar *key
){
	g_return_val_if_fail(LATTICE_IS_TRAY(self), NULL);
	if (g_strcmp0(key, "ui.tray") == 0)
	{
		if (!self->available)
			return "This desktop shows no tray, so there is no icon (GNOME needs the AppIndicator extension).";
		if (option(self, "ui.tray") && !self->shown)
			return "The desktop's tray has not taken the icon.";
		return NULL;
	}
	if (g_strcmp0(key, "ui.close_to_tray") == 0 && option(self, key) && !self->shown)
		return "There is no tray icon now, so closing the window quits lattice.";
	return NULL;
}

/**
 * lattice_tray_set_window_state:
 * @self: a #LatticeTray
 * @visible: whether the window is open (not hidden)
 * @active: whether it has the focus
 *
 * What the frontend's window does: the menu offers Hide while it is
 * visible, a click on the icon hides it while it is active, and a hidden
 * window comes back when the icon is lost.
 */
void
lattice_tray_set_window_state(
	LatticeTray *self,
	gboolean     visible,
	gboolean     active
){
	gboolean changed;

	g_return_if_fail(LATTICE_IS_TRAY(self));
	changed = self->window_visible != visible;
	self->window_visible = visible;
	self->window_active = visible && active;
	if (!changed)
		return;
	menu_changed(self);
	if (visible)
		lost_end(self);
	else if (!self->shown)
		lost_begin(self);
}

/**
 * lattice_tray_set_icon:
 * @self: a #LatticeTray
 * @pixmaps: the icon in one or more sizes, `a(iiay)`: width, height and
 *   the pixels (lattice_tray_make_pixmap())
 *
 * The icon the tray draws.  Draw #LatticeTray:count-label into it, and set
 * it again when that changes.
 *
 * Returns: %FALSE when @pixmaps is malformed (the old icon stays)
 */
gboolean
lattice_tray_set_icon(
	LatticeTray *self,
	GVariant    *pixmaps
){
	g_autoptr(GVariant) held = NULL;
	gsize n;
	gsize i;

	g_return_val_if_fail(LATTICE_IS_TRAY(self), FALSE);
	g_return_val_if_fail(pixmaps != NULL, FALSE);
	held = g_variant_ref_sink(pixmaps);
	if (!g_variant_is_of_type(held, G_VARIANT_TYPE(PIXMAPS_TYPE)))
		return FALSE;
	n = g_variant_n_children(held);
	if (n == 0 || n > LATTICE_TRAY_MAX_PIXMAPS)
		return FALSE;
	for (i = 0; i < n; i++)
	{
		g_autoptr(GVariant) pixels = NULL;
		gint width;
		gint height;

		g_variant_get_child(held, i, "(ii@ay)", &width, &height, &pixels);
		if (width < 1 || height < 1 || width > LATTICE_TRAY_MAX_PIXMAP_PX || height > LATTICE_TRAY_MAX_PIXMAP_PX ||
		    g_variant_get_size(pixels) != (gsize)width * (gsize)height * 4)
			return FALSE;
	}
	g_clear_pointer(&self->pixmaps, g_variant_unref);
	self->pixmaps = g_steal_pointer(&held);
	emit_item_signal(self, "NewIcon", NULL);
	return TRUE;
}

/**
 * lattice_tray_set_grace:
 * @self: a #LatticeTray
 * @grace_ms: milliseconds
 *
 * How long the window stays hidden once the icon is lost
 * (%LATTICE_TRAY_GRACE_MS unless set).  Tests shorten it.
 */
void
lattice_tray_set_grace(
	LatticeTray *self,
	guint        grace_ms
){
	g_return_if_fail(LATTICE_IS_TRAY(self));
	self->grace_ms = grace_ms;
}

/**
 * lattice_tray_make_pixmap:
 * @data: (array length=length): the pixels as cairo has them: 32 bits each
 *   in the machine's byte order, alpha in the top byte, colours
 *   premultiplied
 * @length: the size of @data in bytes
 * @width: the width in pixels
 * @height: the height in pixels
 * @stride: bytes from one row to the next
 *
 * One size of the icon as the tray takes it: ARGB, big endian, colours not
 * premultiplied.
 *
 * Returns: (transfer floating) (nullable): a `(iiay)`, or %NULL when the
 *   sizes do not fit the data
 */
GVariant *
lattice_tray_make_pixmap(
	const guint8 *data,
	gsize         length,
	gint          width,
	gint          height,
	gint          stride
){
	guint8 *out;
	gsize size;
	gint x;
	gint y;

	g_return_val_if_fail(data != NULL, NULL);
	if (width < 1 || height < 1 || width > LATTICE_TRAY_MAX_PIXMAP_PX || height > LATTICE_TRAY_MAX_PIXMAP_PX ||
	    stride < width * 4 || length < (gsize)stride * (gsize)(height - 1) + (gsize)width * 4)
		return NULL;
	size = (gsize)width * (gsize)height * 4;
	out = g_malloc(size);
	for (y = 0; y < height; y++)
		for (x = 0; x < width; x++)
		{
			guint8 *to = out + ((gsize)y * (gsize)width + (gsize)x) * 4;
			guint32 pixel;
			guint alpha;
			guint i;

			memcpy(&pixel, data + (gsize)y * (gsize)stride + (gsize)x * 4, 4);
			alpha = pixel >> 24;
			to[0] = (guint8)alpha;
			for (i = 0; i < 3; i++)
			{
				guint c = (pixel >> (16 - 8 * i)) & 0xff;

				to[i + 1] = (guint8)(alpha == 0 ? 0 : MIN(255, (c * 255 + alpha / 2) / alpha));
			}
		}
	return g_variant_new("(ii@ay)", width, height,
	                     g_variant_new_from_data(G_VARIANT_TYPE_BYTESTRING, out, size, TRUE, g_free, out));
}
