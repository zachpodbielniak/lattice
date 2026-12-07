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
};

G_DEFINE_FINAL_TYPE(LatticeApp, lattice_app, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONFIG,
	PROP_THEME,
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
