/* lattice-app.c - the client core every frontend drives
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp is the composition root of the library: it owns the
 * configuration, the backend registry, the active theme, the plugin
 * manager and the sticker store (both made lazily, on first use), and (as
 * the protocol layers land) the accounts.  A frontend receives one
 * LatticeApp and never constructs these itself.
 *
 * Plugin effects leave the app through two signals,
 * LatticeApp::plugin-send-message and LatticeApp::plugin-notification,
 * which the sync layer and the frontends connect to.
 */

#include "lattice.h"

/**
 * LatticeApp:
 *
 * The client core.  Frontends read state from it and call it to act.
 */
struct _LatticeApp
{
	GObject                  parent_instance;

	LatticeConfig           *config;
	LatticeBackendRegistry  *backends;
	LatticeTheme            *theme;
	gchar                   *theme_dir; /* NULL: the user default */
	LatticePluginManager    *plugins;   /* lazy */
	LatticeStickerStore     *stickers;  /* lazy */
	LatticeDemoSource       *demo;      /* the offline demo account, or NULL */
	LatticeRoomListModel    *rooms;     /* the demo's, or an empty list */
	GHashTable              *controllers; /* room id -> LatticeChatController */
	LatticeDraftStore       *drafts;    /* lazy */
};

G_DEFINE_FINAL_TYPE(LatticeApp, lattice_app, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONFIG,
	PROP_THEME,
	PROP_DEMO,
	PROP_SYNC_STATE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_PLUGIN_SEND_MESSAGE,
	SIGNAL_PLUGIN_NOTIFICATION,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/*
 * reload_theme:
 *
 * Resolves `ui.theme` to a theme, falling back to "system" (with a warning)
 * when the nick is unknown, e.g. a user theme file that was deleted.
 */
static void
reload_theme(
	LatticeApp *self
){
	g_autofree gchar *nick = NULL;
	LatticeTheme *theme;

	nick = lattice_config_get_string(self->config, "ui.theme");
	theme = lattice_theme_lookup(nick, self->theme_dir);
	if (theme == NULL)
	{
		g_warning("Unknown theme \"%s\"; using \"system\"", nick);
		theme = lattice_theme_lookup("system", self->theme_dir);
	}
	g_clear_object(&self->theme);
	self->theme = theme;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_THEME]);
}

static void
on_theme_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	reload_theme(LATTICE_APP(user_data));
}

static void
lattice_app_dispose(
	GObject *object
){
	LatticeApp *self;

	self = LATTICE_APP(object);
	if (self->config != NULL)
		g_signal_handlers_disconnect_by_data(self->config, self);
	if (self->plugins != NULL)
		g_signal_handlers_disconnect_by_data(self->plugins, self);
	g_clear_pointer(&self->controllers, g_hash_table_unref);
	g_clear_object(&self->drafts);
	g_clear_object(&self->demo);
	g_clear_object(&self->rooms);
	g_clear_object(&self->plugins);
	g_clear_object(&self->stickers);
	g_clear_object(&self->config);
	g_clear_object(&self->backends);
	g_clear_object(&self->theme);
	G_OBJECT_CLASS(lattice_app_parent_class)->dispose(object);
}

static void
lattice_app_finalize(
	GObject *object
){
	g_free(LATTICE_APP(object)->theme_dir);
	G_OBJECT_CLASS(lattice_app_parent_class)->finalize(object);
}

static void
lattice_app_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeApp *self;

	self = LATTICE_APP(object);
	switch (prop_id)
	{
	case PROP_CONFIG:
		g_value_set_object(value, self->config);
		break;
	case PROP_THEME:
		g_value_set_object(value, self->theme);
		break;
	case PROP_DEMO:
		g_value_set_boolean(value, self->demo != NULL);
		break;
	case PROP_SYNC_STATE:
		g_value_set_enum(value, lattice_app_get_sync_state(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_app_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeApp *self;

	self = LATTICE_APP(object);
	switch (prop_id)
	{
	case PROP_CONFIG:
		self->config = g_value_dup_object(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_app_constructed(
	GObject *object
){
	LatticeApp *self;

	self = LATTICE_APP(object);
	G_OBJECT_CLASS(lattice_app_parent_class)->constructed(object);
	if (self->config == NULL)
		self->config = lattice_config_new();
	g_signal_connect(self->config, "changed::ui.theme", G_CALLBACK(on_theme_changed), self);
	reload_theme(self);
}

static void
lattice_app_class_init(
	LatticeAppClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_app_dispose;
	object_class->finalize = lattice_app_finalize;
	object_class->get_property = lattice_app_get_property;
	object_class->set_property = lattice_app_set_property;
	object_class->constructed = lattice_app_constructed;

	/**
	 * LatticeApp:config:
	 *
	 * The configuration this core runs with.
	 */
	props[PROP_CONFIG] = g_param_spec_object("config", NULL, NULL, LATTICE_TYPE_CONFIG,
	                                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY |
	                                         G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeApp:theme:
	 *
	 * The active theme; notifies when `ui.theme` changes.
	 */
	props[PROP_THEME] = g_param_spec_object("theme", NULL, NULL, LATTICE_TYPE_THEME,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeApp:demo:
	 *
	 * Whether the offline demo account is active.
	 */
	props[PROP_DEMO] = g_param_spec_boolean("demo", NULL, NULL, FALSE,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeApp:sync-state:
	 *
	 * The connection state for the status line.
	 */
	props[PROP_SYNC_STATE] = g_param_spec_enum("sync-state", NULL, NULL, LATTICE_TYPE_SYNC_STATE,
	                                           LATTICE_SYNC_STATE_SIGNED_OUT,
	                                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeApp::plugin-send-message:
	 * @self: the app
	 * @plugin_id: the plugin sending (it holds `send_messages`)
	 * @room_id: the target room
	 * @text: the plain-text body
	 *
	 * The outbound sink for plugin messages: the sync layer connects here
	 * and sends @text to @room_id as the user.  Until it does, nothing is
	 * sent.
	 */
	signals[SIGNAL_PLUGIN_SEND_MESSAGE] = g_signal_new("plugin-send-message", G_TYPE_FROM_CLASS(klass),
	                                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
	                                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticeApp::plugin-notification:
	 * @self: the app
	 * @plugin_id: the plugin notifying (it holds `notify`)
	 * @title: one line of plain text
	 * @body: plain text
	 *
	 * A plugin asked for a notification; frontends show it subject to
	 * `notifications.*`.
	 */
	signals[SIGNAL_PLUGIN_NOTIFICATION] = g_signal_new("plugin-notification", G_TYPE_FROM_CLASS(klass),
	                                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
	                                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
}

static void
lattice_app_init(
	LatticeApp *self
){
	self->backends = lattice_backend_registry_new();
	self->rooms = lattice_room_list_model_new();
	self->controllers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}

/**
 * lattice_app_new:
 * @config: (nullable): the configuration, or %NULL for built-in defaults
 *
 * Returns: (transfer full): a new #LatticeApp
 */
LatticeApp *
lattice_app_new(
	LatticeConfig *config
){
	return g_object_new(LATTICE_TYPE_APP, "config", config, NULL);
}

/**
 * lattice_app_get_config:
 * @self: a #LatticeApp
 *
 * Returns: (transfer none): the configuration
 */
LatticeConfig *
lattice_app_get_config(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->config;
}

/**
 * lattice_app_get_backends:
 * @self: a #LatticeApp
 *
 * Returns: (transfer none): the backend registry
 */
LatticeBackendRegistry *
lattice_app_get_backends(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->backends;
}

/**
 * lattice_app_get_theme:
 * @self: a #LatticeApp
 *
 * Returns: (transfer none): the active theme
 */
LatticeTheme *
lattice_app_get_theme(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->theme;
}

/**
 * lattice_app_set_theme_dir:
 * @self: a #LatticeApp
 * @dir: (nullable): directory of user themes, %NULL for the default
 *
 * Overrides where user themes are found (tests, portable installs).
 */
void
lattice_app_set_theme_dir(
	LatticeApp  *self,
	const gchar *dir
){
	g_return_if_fail(LATTICE_IS_APP(self));
	g_free(self->theme_dir);
	self->theme_dir = g_strdup(dir);
	reload_theme(self);
}

/**
 * lattice_app_list_themes:
 * @self: a #LatticeApp
 *
 * Returns: (transfer full): a #GListModel of #LatticeTheme, the
 *   selectable themes
 */
GListModel *
lattice_app_list_themes(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return lattice_theme_list(self->theme_dir);
}

/**
 * lattice_app_set_theme:
 * @self: a #LatticeApp
 * @nick: a theme nick from lattice_app_list_themes()
 * @error: return location for a #GError
 *
 * Switches the theme and persists `ui.theme` to the config file (comments
 * preserved).  The theme property notifies before the save, so the UI
 * updates even if saving fails (the error says why).
 *
 * Returns: %TRUE if the theme was applied and saved
 */
gboolean
lattice_app_set_theme(
	LatticeApp   *self,
	const gchar  *nick,
	GError      **error
){
	g_autoptr(LatticeTheme) theme = NULL;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(nick != NULL, FALSE);

	theme = lattice_theme_lookup(nick, self->theme_dir);
	if (theme == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "unknown theme \"%s\"", nick);
		return FALSE;
	}
	if (!lattice_config_set_string(self->config, "ui.theme", nick, error))
		return FALSE;
	return lattice_config_save(self->config, error);
}

static void
on_plugin_send_message(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *room_id,
	const gchar          *text,
	gpointer              user_data
){
	(void)manager;
	g_signal_emit(user_data, signals[SIGNAL_PLUGIN_SEND_MESSAGE], 0, plugin_id, room_id, text);
}

static void
on_plugin_notification(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	(void)manager;
	g_signal_emit(user_data, signals[SIGNAL_PLUGIN_NOTIFICATION], 0, plugin_id, title, body);
}

/**
 * lattice_app_get_plugins:
 * @self: a #LatticeApp
 *
 * The plugin manager, made from this app's configuration on first use.
 * Plugins are not loaded until lattice_plugin_manager_load_all() (a
 * frontend calls it once it is up); their outbound messages and
 * notifications are re-emitted as #LatticeApp::plugin-send-message and
 * #LatticeApp::plugin-notification.
 *
 * Returns: (transfer none): the plugin manager
 */
LatticePluginManager *
lattice_app_get_plugins(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->plugins == NULL)
	{
		self->plugins = lattice_plugin_manager_new(self->config);
		g_signal_connect(self->plugins, "send-message", G_CALLBACK(on_plugin_send_message), self);
		g_signal_connect(self->plugins, "notification", G_CALLBACK(on_plugin_notification), self);
	}
	return self->plugins;
}

/**
 * lattice_app_get_stickers:
 * @self: a #LatticeApp
 *
 * The sticker store, made from this app's configuration on first use;
 * local packs load on the first lattice_sticker_store_load() or search.
 *
 * Returns: (transfer none): the sticker store
 */
LatticeStickerStore *
lattice_app_get_stickers(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->stickers == NULL)
		self->stickers = lattice_sticker_store_new(self->config);
	return self->stickers;
}

/**
 * lattice_app_select_backend:
 * @self: a #LatticeApp
 * @cli_choice: (nullable): the `--backend` value
 * @notice: (out) (optional) (nullable) (transfer full): fallback notice
 * @error: return location for a #GError
 *
 * Applies lattice_backend_registry_select() to this app's inputs:
 * `$LATTICE_BACKEND` and `ui.backend`.  `ui.backend` counts as an explicit
 * choice only when a config file sets it to something other than the
 * default: a file generated by `--generate-yaml-config` repeats the
 * default verbatim, and that must not disable the no-display fallback.
 *
 * Returns: (transfer none) (nullable): the backend to run
 */
LatticeBackend *
lattice_app_select_backend(
	LatticeApp   *self,
	const gchar  *cli_choice,
	gchar       **notice,
	GError      **error
){
	g_autofree gchar *configured = NULL;
	LatticeBackend *configured_backend;
	gboolean is_default;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	configured = lattice_config_get_string(self->config, "ui.backend");

	/*
	 * Compare backends, not strings: "gtk", "GTK4" and "gtk4" all name the
	 * default frontend and must all keep the no-display fallback.
	 */
	configured_backend = lattice_backend_registry_lookup(self->backends, configured);
	is_default = (configured_backend != NULL &&
	              configured_backend == lattice_backend_registry_lookup(self->backends, LATTICE_DEFAULT_BACKEND)) ||
	             g_ascii_strcasecmp(configured, LATTICE_DEFAULT_BACKEND) == 0;
	return lattice_backend_registry_select(self->backends, cli_choice, g_getenv("LATTICE_BACKEND"),
	                                       configured,
	                                       lattice_config_get_path(self->config) != NULL &&
	                                       lattice_config_is_set(self->config, "ui.backend") &&
	                                       !is_default,
	                                       notice, error);
}

/* ── sync state ──────────────────────────────────────────────────────── */

static const GEnumValue sync_state_values[] = {
	{ LATTICE_SYNC_STATE_SIGNED_OUT, "LATTICE_SYNC_STATE_SIGNED_OUT", "signed-out" },
	{ LATTICE_SYNC_STATE_OFFLINE, "LATTICE_SYNC_STATE_OFFLINE", "offline" },
	{ LATTICE_SYNC_STATE_CONNECTING, "LATTICE_SYNC_STATE_CONNECTING", "connecting" },
	{ LATTICE_SYNC_STATE_SYNCING, "LATTICE_SYNC_STATE_SYNCING", "syncing" },
	{ LATTICE_SYNC_STATE_ONLINE, "LATTICE_SYNC_STATE_ONLINE", "online" },
	{ 0, NULL, NULL }
};

/**
 * lattice_sync_state_get_type:
 *
 * Returns: the #GType of #LatticeSyncState
 */
GType
lattice_sync_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeSyncState"),
		                                              sync_state_values));
	return id;
}

/**
 * lattice_sync_state_get_label:
 * @state: a #LatticeSyncState
 *
 * Returns: (transfer none): a short human label ("Offline", "Online")
 */
const gchar *
lattice_sync_state_get_label(
	LatticeSyncState state
){
	switch (state)
	{
	case LATTICE_SYNC_STATE_OFFLINE:
		return "Offline";
	case LATTICE_SYNC_STATE_CONNECTING:
		return "Connecting\xe2\x80\xa6";
	case LATTICE_SYNC_STATE_SYNCING:
		return "Syncing\xe2\x80\xa6";
	case LATTICE_SYNC_STATE_ONLINE:
		return "Online";
	case LATTICE_SYNC_STATE_SIGNED_OUT:
	default:
		return "Not signed in";
	}
}

/* ── accounts (the offline demo, until M1) ───────────────────────────── */

/**
 * lattice_app_wants_demo:
 * @self: a #LatticeApp
 * @cli_demo: whether `--demo` was given
 *
 * Whether to start the offline demo account: `--demo`, or
 * `LATTICE_DEMO=1` in the environment.
 *
 * Returns: %TRUE if lattice_app_activate_demo() should be called
 */
gboolean
lattice_app_wants_demo(
	LatticeApp *self,
	gboolean    cli_demo
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	return cli_demo || g_strcmp0(g_getenv("LATTICE_DEMO"), "1") == 0;
}

/**
 * lattice_app_activate_demo:
 * @self: a #LatticeApp
 *
 * Signs in to the offline demo account (a #LatticeDemoSource): sample
 * rooms in lattice_app_get_rooms(), their timelines and members, and a
 * pretend server that confirms what the chat controllers send.  Nothing
 * reaches the network.  A second call does nothing.
 */
void
lattice_app_activate_demo(
	LatticeApp *self
){
	LatticeRoomListModel *demo_rooms;

	g_return_if_fail(LATTICE_IS_APP(self));
	if (self->demo != NULL)
		return;
	self->demo = lattice_demo_source_new(0);

	/*
	 * The demo's own list is the one it updates, so it becomes the app's
	 * list; frontends read lattice_app_get_rooms() again on notify::demo.
	 */
	demo_rooms = lattice_demo_source_get_rooms(self->demo);
	g_clear_object(&self->rooms);
	self->rooms = g_object_ref(demo_rooms);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DEMO]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATE]);
}

/**
 * lattice_app_get_demo:
 * @self: a #LatticeApp
 *
 * Returns: whether the offline demo account is active
 */
gboolean
lattice_app_get_demo(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	return self->demo != NULL;
}

/**
 * lattice_app_get_sync_state:
 * @self: a #LatticeApp
 *
 * Returns: the connection state
 */
LatticeSyncState
lattice_app_get_sync_state(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), LATTICE_SYNC_STATE_SIGNED_OUT);
	return (self->demo != NULL) ? LATTICE_SYNC_STATE_OFFLINE : LATTICE_SYNC_STATE_SIGNED_OUT;
}

/**
 * lattice_app_get_own_user_id:
 * @self: a #LatticeApp
 *
 * Returns: (transfer none) (nullable): the signed-in user's id
 */
const gchar *
lattice_app_get_own_user_id(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return (self->demo != NULL) ? lattice_demo_source_get_own_user_id(self->demo) : NULL;
}

/**
 * lattice_app_get_account_label:
 * @self: a #LatticeApp
 *
 * What the status line and window say about the account: "Demo account
 * (@you:lattice.demo)", or %NULL when signed out.
 *
 * Returns: (transfer full) (nullable): the label
 */
gchar *
lattice_app_get_account_label(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo == NULL)
		return NULL;
	return g_strdup_printf("Demo account (%s)", lattice_demo_source_get_own_user_id(self->demo));
}

/**
 * lattice_app_get_rooms:
 * @self: a #LatticeApp
 *
 * The room list.  Empty until an account is active; after
 * lattice_app_activate_demo() it is a different object, so a frontend
 * reads it again on #LatticeApp:demo.
 *
 * Returns: (transfer none): the room list
 */
LatticeRoomListModel *
lattice_app_get_rooms(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->rooms;
}

/**
 * lattice_app_get_timeline:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the room's timeline
 */
LatticeTimelineModel *
lattice_app_get_timeline(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeTimelineModel *timeline;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo == NULL || room_id == NULL)
		return NULL;
	timeline = lattice_demo_source_get_timeline(self->demo, room_id);
	if (timeline != NULL)
	{
		g_autofree gchar *mono = lattice_config_get_string(self->config, "ui.monospace_font");

		lattice_timeline_model_set_monospace_family(timeline, mono);
	}
	return timeline;
}

/**
 * lattice_app_get_members:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeMember,
 *   for @mention completion
 */
GListModel *
lattice_app_get_members(
	LatticeApp  *self,
	const gchar *room_id
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo == NULL || room_id == NULL)
		return NULL;
	return lattice_demo_source_get_members(self->demo, room_id);
}

/**
 * lattice_app_get_chat_controller:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * The composer's actions for @room_id, made on first use with this app's
 * configuration and plugin manager, and kept: the reply or edit mode
 * survives switching rooms.
 *
 * Returns: (transfer none) (nullable): the controller, %NULL for a room
 *   without a timeline
 */
LatticeChatController *
lattice_app_get_chat_controller(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	controller = g_hash_table_lookup(self->controllers, room_id);
	if (controller != NULL)
		return controller;
	timeline = lattice_app_get_timeline(self, room_id);
	if (timeline == NULL)
		return NULL;
	controller = lattice_chat_controller_new(room_id, timeline, self->config, lattice_app_get_plugins(self));
	if (self->demo != NULL)
		lattice_demo_source_attach(self->demo, controller);
	g_hash_table_insert(self->controllers, g_strdup(room_id), controller);
	return controller;
}

/**
 * lattice_app_get_drafts:
 * @self: a #LatticeApp
 *
 * The composer drafts, at the default path, loaded on first use (a
 * damaged file is reported with g_warning() and starts empty; it is not
 * overwritten until a draft is saved).
 *
 * Returns: (transfer none): the draft store
 */
LatticeDraftStore *
lattice_app_get_drafts(
	LatticeApp *self
){
	g_autoptr(GError) error = NULL;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->drafts == NULL)
	{
		self->drafts = lattice_draft_store_new(NULL);
		if (!lattice_draft_store_load(self->drafts, &error))
			g_warning("drafts: %s", error->message);
	}
	return self->drafts;
}
