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
#include "plugin/lattice-media-picker-private.h"
#include "account/lattice-account-private.h"
#include "ai/lattice-ai-private.h"
#include "config/lattice-config-private.h"
#include "core/lattice-app-groups-private.h"
#include "model/lattice-chat-actions-private.h"
#include "model/lattice-people-private.h"
#include "security/lattice-security-private.h"
#include "call/lattice-call-private.h"
#include "widget/lattice-widget-private.h"
#include "model/lattice-timeline-item-private.h"
#include "model/lattice-timeline-model-private.h"
#include "theme/lattice-theme-private.h"
#include "ipc/lattice-remote-private.h"

#include <string.h>

/**
 * LatticeApp:
 *
 * The client core.  Frontends read state from it and call it to act.
 */
/* how long a list of the people the user knows is good for */
#define PEOPLE_FRESH_US (10 * G_USEC_PER_SEC)

struct _LatticeApp
{
	GObject                  parent_instance;

	LatticeConfig           *config;
	LatticeBackendRegistry  *backends;
	LatticeTheme            *theme;
	gchar                   *theme_dir; /* NULL: the user default */
	GListStore              *themes;    /* LatticeTheme: every theme, read off the main loop */
	GFileMonitor            *theme_watch; /* the user theme folder: a change rescans */
	guint                    theme_rescan; /* debounce source */
	guint                    theme_gen;  /* bumped per rescan: a stale one is dropped */
	LatticePluginManager    *plugins;   /* lazy */
	GPtrArray               *picked_dirs; /* private dirs of pictures sent from media pickers (wiped at dispose) */
	LatticeStickerStore     *stickers;  /* lazy */
	LatticeDemoSource       *demo;      /* the offline demo account, or NULL */
	LatticeSecurityCenter   *demo_security; /* the demo's, or NULL */
	LatticeNotificationSettings *demo_notifications; /* the demo's (in memory), or NULL */
	LatticeRoomListModel    *rooms;     /* the demo's, or an empty list */
	GHashTable              *controllers; /* "account\nroom id" -> LatticeChatController */
	LatticeDraftStore       *drafts;    /* lazy */
	LatticeQueryEngine      *query;     /* lazy */
	LatticeAi               *ai;        /* lazy */
	LatticeWidgetRegistry   *widgets;   /* lazy */
	LatticeAccountManager   *accounts;
	gboolean                 stays;     /* the accounts stay connected (lattice_app_set_stays_connected()) */
	gboolean                 stays_followed; /* later accounts, too */
	LatticeAccount          *watched;   /* the active account whose signals we follow */
	LatticeRoomListModel    *empty_rooms;
	LatticeAppLock          *app_lock;
	GListStore              *people;    /* LatticeMember: whom the active account knows; lazy */
	GCancellable            *people_cancel; /* of the listing under way, or NULL */
	gint64                   people_read; /* monotonic: when @people was last read, 0: never */
	GHashTable              *media_shown; /* "room id\nevent id" of hidden pictures the user clicked; lazy */
};

static void on_app_lock_locked(GObject *object, GParamSpec *pspec, gpointer user_data);

G_DEFINE_FINAL_TYPE(LatticeApp, lattice_app, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONFIG,
	PROP_THEME,
	PROP_DEMO,
	PROP_SYNC_STATE,
	PROP_ACTIVE_ACCOUNT,
	PROP_SYNC_STATUS,
	PROP_SYNC_FRACTION,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_PLUGIN_SEND_MESSAGE,
	SIGNAL_PLUGIN_NOTIFICATION,
	SIGNAL_PLUGIN_SHOW,
	SIGNAL_PLUGIN_MEDIA_PICKER,
	SIGNAL_ROOMS_CHANGED,
	SIGNAL_INCOMING_CALL,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* the theme @nick among those read, or NULL (no disk access) */
static LatticeTheme *
find_theme(
	LatticeApp  *self,
	const gchar *nick
){
	guint i;

	for (i = 0; self->themes != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(self->themes)); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(G_LIST_MODEL(self->themes), i);

		if (g_strcmp0(lattice_theme_get_nick(t), nick) == 0)
			return g_steal_pointer(&t);
	}
	return NULL;
}

/*
 * reload_theme:
 *
 * Resolves `ui.theme` to a theme among those already read (never the
 * disk), falling back to "system" (with a warning) when the nick is
 * unknown, e.g. a user theme file that was deleted.
 */
static void
reload_theme(
	LatticeApp *self
){
	g_autofree gchar *nick = NULL;
	LatticeTheme *theme;

	nick = lattice_config_get_string(self->config, "ui.theme");
	theme = find_theme(self, nick);
	if (theme == NULL)
	{
		g_warning("Unknown theme \"%s\"; using \"system\"", nick);
		theme = find_theme(self, "system");
	}
	if (theme == NULL)
		return;
	g_clear_object(&self->theme);
	self->theme = theme;
	/* the code colours of every message follow the theme */
	{
		g_auto(GStrv) colors = lattice_theme_get_code_colors(theme);

		lattice_render_style_set_code_colors(lattice_render_style_get_default(), (const gchar * const *)colors);
	}
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_THEME]);
}

/* a rescan's list in place of the old one, then ui.theme again */
static void
take_themes(
	LatticeApp *self,
	GListModel *themes
){
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(themes); i++)
		g_ptr_array_add(items, g_list_model_get_item(themes, i));
	g_list_store_splice(self->themes, 0, g_list_model_get_n_items(G_LIST_MODEL(self->themes)), items->pdata,
	                    items->len);
	reload_theme(self);
}

static void
rescan_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	g_task_return_pointer(task, lattice_theme_list(data), g_object_unref);
}

static void
on_rescanned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GListModel) themes = NULL;
	LatticeApp *self = LATTICE_APP(source);

	themes = g_task_propagate_pointer(G_TASK(result), NULL);
	if (themes == NULL || GPOINTER_TO_UINT(user_data) != self->theme_gen || self->themes == NULL)
		return;
	take_themes(self, themes);
}

/* the theme files read again on a worker thread */
static void
rescan_themes(
	LatticeApp *self
){
	g_autoptr(GTask) task = NULL;

	self->theme_gen++;
	task = g_task_new(self, NULL, on_rescanned, GUINT_TO_POINTER(self->theme_gen));
	g_task_set_task_data(task, g_strdup(self->theme_dir), g_free);
	g_task_run_in_thread(task, rescan_thread);
}

static gboolean
on_rescan_due(
	gpointer user_data
){
	LatticeApp *self = user_data;

	self->theme_rescan = 0;
	rescan_themes(self);
	return G_SOURCE_REMOVE;
}

/* the user theme folder changed: rescan once it settles */
static void
on_theme_dir_changed(
	GFileMonitor      *monitor,
	GFile             *file,
	GFile             *other,
	GFileMonitorEvent  event,
	gpointer           user_data
){
	LatticeApp *self = user_data;

	(void)monitor;
	(void)file;
	(void)other;
	(void)event;
	g_clear_handle_id(&self->theme_rescan, g_source_remove);
	self->theme_rescan = g_timeout_add(250, on_rescan_due, self);
}

/* watch the user theme folder (the inotify watch is set up by GIO) */
static void
watch_theme_dir(
	LatticeApp *self
){
	g_autofree gchar *dir = NULL;
	g_autoptr(GFile) file = NULL;

	if (self->theme_watch != NULL)
		g_file_monitor_cancel(self->theme_watch);
	g_clear_object(&self->theme_watch);
	dir = self->theme_dir != NULL ? g_strdup(self->theme_dir) : lattice_theme_get_user_dir();
	file = g_file_new_for_path(dir);
	self->theme_watch = g_file_monitor_directory(file, G_FILE_MONITOR_NONE, NULL, NULL);
	if (self->theme_watch != NULL)
		g_signal_connect(self->theme_watch, "changed", G_CALLBACK(on_theme_dir_changed), self);
}

/* ui.monospace_font: the code font of every message (LatticeRenderStyle). */
static void
apply_code_font(
	LatticeApp *self
){
	g_autofree gchar *mono = lattice_config_get_string(self->config, "ui.monospace_font");

	lattice_render_style_set_monospace(lattice_render_style_get_default(), mono);
}

/* ui.code_style, ui.corporate_code_style: the look of inline code and code blocks. */
static void
apply_code_style(
	LatticeApp *self
){
	lattice_render_style_set_code_style(lattice_render_style_get_default(),
	                                    lattice_code_style_from_config(self->config));
}

static void
on_code_style_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	apply_code_style(user_data);
}

static void
on_code_font_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	apply_code_font(user_data);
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

/* Whoever is listed belongs to another account now, or to none. */
static void
people_forget(
	LatticeApp *self
){
	g_cancellable_cancel(self->people_cancel);
	g_clear_object(&self->people_cancel);
	self->people_read = 0;
	if (self->people != NULL)
		g_list_store_remove_all(self->people);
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
	if (self->watched != NULL)
		g_signal_handlers_disconnect_by_data(self->watched, self);
	g_clear_object(&self->watched);
	people_forget(self);
	g_clear_object(&self->people);
	g_clear_pointer(&self->media_shown, g_hash_table_unref);
	if (self->accounts != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->accounts, self);
		lattice_account_manager_stop_all(self->accounts);
	}
	g_clear_pointer(&self->controllers, g_hash_table_unref);
	if (self->app_lock != NULL)
		g_object_run_dispose(G_OBJECT(self->app_lock));
	g_clear_object(&self->app_lock);
	g_clear_object(&self->accounts);
	g_clear_object(&self->empty_rooms);
	g_clear_object(&self->drafts);
	g_clear_object(&self->widgets);
	g_clear_object(&self->ai);
	g_clear_object(&self->query);
	g_clear_object(&self->demo);
	g_clear_object(&self->demo_security);
	g_clear_object(&self->demo_notifications);
	g_clear_object(&self->rooms);
	g_clear_object(&self->plugins);
	/* pictures sent from media pickers: wiped on the ordered I/O thread
	 * (an upload or a retry may have read them until now; main() flushes it) */
	if (self->picked_dirs != NULL)
	{
		guint i;

		for (i = 0; i < self->picked_dirs->len; i++)
			lattice_file_wipe_dir_async(g_ptr_array_index(self->picked_dirs, i), NULL, NULL, NULL);
		g_clear_pointer(&self->picked_dirs, g_ptr_array_unref);
	}
	g_clear_object(&self->stickers);
	g_clear_object(&self->config);
	g_clear_object(&self->backends);
	g_clear_object(&self->theme);
	g_clear_handle_id(&self->theme_rescan, g_source_remove);
	if (self->theme_watch != NULL)
		g_file_monitor_cancel(self->theme_watch);
	g_clear_object(&self->theme_watch);
	g_clear_object(&self->themes);
	self->theme_gen++;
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
	case PROP_SYNC_STATUS:
		g_value_set_string(value, lattice_app_get_sync_status(self));
		break;
	case PROP_SYNC_FRACTION:
		g_value_set_double(value, lattice_app_get_sync_fraction(self));
		break;
	case PROP_ACTIVE_ACCOUNT:
		g_value_set_object(value, lattice_app_get_active_account(self));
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

static void on_active_account_changed(GObject *object, GParamSpec *pspec, gpointer user_data);

static void
lattice_app_constructed(
	GObject *object
){
	LatticeApp *self;

	self = LATTICE_APP(object);
	G_OBJECT_CLASS(lattice_app_parent_class)->constructed(object);
	if (self->config == NULL)
		self->config = lattice_config_new();
	/* what another lattice (or an editor) saves is in force here as well */
	lattice_config_watch_internal(self->config);
	g_signal_connect(self->config, "changed::ui.theme", G_CALLBACK(on_theme_changed), self);
	/* read once here, before any main loop runs; later changes to the user
	 * theme folder are read again on a worker thread */
	self->themes = g_list_store_new(LATTICE_TYPE_THEME);
	{
		g_autoptr(GListModel) themes = lattice_theme_list(self->theme_dir);

		take_themes(self, themes);
	}
	watch_theme_dir(self);
	g_signal_connect(self->config, "changed::ui.monospace_font", G_CALLBACK(on_code_font_changed), self);
	apply_code_font(self);
	g_signal_connect(self->config, "changed::ui.code_style", G_CALLBACK(on_code_style_changed), self);
	g_signal_connect(self->config, "changed::ui.corporate_code_style", G_CALLBACK(on_code_style_changed), self);
	apply_code_style(self);
	self->accounts = lattice_account_manager_new(self->config);
	g_signal_connect(self->accounts, "notify::active", G_CALLBACK(on_active_account_changed), self);
	self->app_lock = lattice_app_lock_new_internal(self->config, self->accounts);
	g_signal_connect(self->app_lock, "notify::locked", G_CALLBACK(on_app_lock_locked), self);
}

/* the lock closing: AI text kept in memory (the catch-up digest) goes */
static void
on_app_lock_locked(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeApp *self = user_data;

	(void)pspec;
	if (self->ai != NULL && lattice_app_lock_get_locked(LATTICE_APP_LOCK(object)))
		lattice_ai_forget_catch_up(self->ai);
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

	/**
	 * LatticeApp:active-account:
	 *
	 * The signed-in account the frontends show (#LatticeAccount), or
	 * %NULL (signed out, or the offline demo).
	 */
	props[PROP_ACTIVE_ACCOUNT] = g_param_spec_object("active-account", NULL, NULL, G_TYPE_OBJECT,
	                                                 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeApp:sync-status:
	 *
	 * The active account's first-sync status line ("Syncing 120 of 400
	 * rooms"), or %NULL when nothing loads.
	 */
	props[PROP_SYNC_STATUS] = g_param_spec_string("sync-status", NULL, NULL, NULL,
	                                              G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeApp:sync-fraction:
	 *
	 * The active account's first-sync progress, 0.0 to 1.0, or -1.0 when
	 * nothing loads (lattice_account_get_sync_fraction()).
	 */
	props[PROP_SYNC_FRACTION] = g_param_spec_double("sync-fraction", NULL, NULL, -1.0, 1.0, -1.0,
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
	 * A plugin asked for a notification.  The app shows it itself
	 * through the frontend's #LatticeNotifier, subject to
	 * `notifications.*`; this is for who wants to know besides.
	 */
	signals[SIGNAL_PLUGIN_NOTIFICATION] = g_signal_new("plugin-notification", G_TYPE_FROM_CLASS(klass),
	                                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
	                                                   G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticeApp::plugin-show:
	 * @self: the app
	 * @plugin_id: the plugin (it holds `commands`)
	 * @title: one line of plain text
	 * @text: plain text, several lines
	 *
	 * A plugin answers a command with more than a line (lattice.show()):
	 * frontends show @text to read and select until it is closed.
	 */
	signals[SIGNAL_PLUGIN_SHOW] = g_signal_new("plugin-show", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING,
	                                           G_TYPE_STRING);
	/**
	 * LatticeApp::plugin-media-picker:
	 * @self: the app
	 * @picker: a #LatticeMediaPicker
	 *
	 * A plugin holding `media` or `choices` opened a picker from one of
	 * its commands (a GIF search, films to request): frontends show its
	 * groups and pictures (lattice_media_picker_load_preview_async()),
	 * send the one the user picks (lattice_media_picker_choose_async())
	 * or do what a card's button says (lattice_media_picker_act()), and
	 * close what shows it on #LatticeMediaPicker::closed.  Not emitted while the app lock
	 * is closed (the picker is closed instead).
	 */
	signals[SIGNAL_PLUGIN_MEDIA_PICKER] = g_signal_new("plugin-media-picker", G_TYPE_FROM_CLASS(klass),
	                                                   G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
	                                                   LATTICE_TYPE_MEDIA_PICKER);
	/**
	 * LatticeApp::rooms-changed:
	 * @self: the app
	 *
	 * lattice_app_get_rooms() returns a different list now (the demo was
	 * activated, an account signed in or out, or another account became
	 * active): frontends rebind their room list and close the open room
	 * if it is gone.
	 */
	signals[SIGNAL_ROOMS_CHANGED] = g_signal_new("rooms-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeApp::incoming-call:
	 * @self: the app
	 * @call: the #LatticeCall that rings (#LatticeCall:ringing)
	 *
	 * A call rings for us in one of the active account's rooms (an MSC4075
	 * ring naming us, in a room without our session in the call).
	 * Frontends show an accept / decline prompt until the call stops
	 * ringing (notify::ringing: answered, declined, missed or hung up).
	 */
	signals[SIGNAL_INCOMING_CALL] = g_signal_new("incoming-call", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 1, LATTICE_TYPE_CALL);
}

static void
lattice_app_init(
	LatticeApp *self
){
	self->backends = lattice_backend_registry_new();
	self->rooms = lattice_room_list_model_new();
	self->empty_rooms = g_object_ref(self->rooms);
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
 * Reads the folder at once (blocking): call it before the main loop runs.
 */
void
lattice_app_set_theme_dir(
	LatticeApp  *self,
	const gchar *dir
){
	g_return_if_fail(LATTICE_IS_APP(self));
	g_free(self->theme_dir);
	self->theme_dir = g_strdup(dir);
	/* read now (this is for start-up and tests), then watched */
	{
		g_autoptr(GListModel) themes = lattice_theme_list(self->theme_dir);

		self->theme_gen++;
		take_themes(self, themes);
	}
	watch_theme_dir(self);
}

/**
 * lattice_app_list_themes:
 * @self: a #LatticeApp
 *
 * The themes as last read (no disk access): read at start-up and again,
 * off the main loop, whenever the user theme folder changes.
 *
 * Returns: (transfer full): a #GListModel of #LatticeTheme, the
 *   selectable themes
 */
GListModel *
lattice_app_list_themes(
	LatticeApp *self
){
	GListStore *copy;
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	/* a copy: a rescan never shifts a list a widget is showing */
	copy = g_list_store_new(LATTICE_TYPE_THEME);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->themes)); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(G_LIST_MODEL(self->themes), i);

		g_list_store_append(copy, t);
	}
	return G_LIST_MODEL(copy);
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

	theme = find_theme(self, nick);
	if (theme == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "unknown theme \"%s\"", nick);
		return FALSE;
	}
	if (!lattice_config_set_string(self->config, "ui.theme", nick, error))
		return FALSE;
	/* written on the I/O thread; a failure there is logged */
	lattice_config_save_in_background(self->config);
	return TRUE;
}

/* Whether the list option @key names @id. */
static gboolean
muted_list_has(
	LatticeApp  *self,
	const gchar *key,
	const gchar *id
){
	g_auto(GStrv) muted = lattice_config_get_string_list(self->config, key);

	return muted != NULL && g_strv_contains((const gchar * const *)muted, id);
}

/* Adds @id to the list option @key or takes it out, and saves. */
static gboolean
muted_list_set(
	LatticeApp   *self,
	const gchar  *key,
	const gchar  *id,
	gboolean      muted,
	GError      **error
){
	g_auto(GStrv) now = NULL;
	g_autoptr(GPtrArray) next = g_ptr_array_new();
	guint i;

	if (muted_list_has(self, key, id) == (muted != FALSE))
		return TRUE;
	now = lattice_config_get_string_list(self->config, key);
	for (i = 0; now != NULL && now[i] != NULL; i++)
		if (g_strcmp0(now[i], id) != 0)
			g_ptr_array_add(next, now[i]);
	if (muted)
		g_ptr_array_add(next, (gpointer)id);
	g_ptr_array_add(next, NULL);
	if (!lattice_config_set_string_list(self->config, key, (const gchar * const *)next->pdata, error))
		return FALSE;
	/* written on the I/O thread; a failure there is logged */
	lattice_config_save_in_background(self->config);
	return TRUE;
}

/**
 * lattice_app_get_room_muted:
 * @self: a #LatticeApp
 * @room_id: a room's id
 *
 * Whether @room_id itself is in `notifications.muted_rooms`: its messages
 * never notify on this device.  Incoming calls still ring.  A room may
 * also be quiet because of a space (lattice_app_get_space_muted()) or the
 * account's own notification level for it, which every client shares.
 *
 * Returns: %TRUE if the room is muted here
 *
 * Since: 0.67.0
 */
gboolean
lattice_app_get_room_muted(
	LatticeApp  *self,
	const gchar *room_id
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(room_id != NULL, FALSE);
	return muted_list_has(self, "notifications.muted_rooms", room_id);
}

/**
 * lattice_app_set_room_muted:
 * @self: a #LatticeApp
 * @room_id: a room's id
 * @muted: %TRUE to mute, %FALSE to notify again
 * @error: return location for a #GError
 *
 * Adds @room_id to `notifications.muted_rooms` or takes it out, and saves
 * the configuration in the background.  It is this device's setting: the
 * account's push rules stay as they are.
 *
 * Returns: %TRUE if the setting is in force
 *
 * Since: 0.67.0
 */
gboolean
lattice_app_set_room_muted(
	LatticeApp   *self,
	const gchar  *room_id,
	gboolean      muted,
	GError      **error
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(room_id != NULL, FALSE);
	if (*room_id != '!')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room's id");
		return FALSE;
	}
	return muted_list_set(self, "notifications.muted_rooms", room_id, muted, error);
}

/**
 * lattice_app_get_space_muted:
 * @self: a #LatticeApp
 * @space_id: a space's room id
 *
 * Whether @space_id itself is in `notifications.muted_spaces`: messages in
 * its rooms, those of the spaces in it included, never notify on this
 * device.  Incoming calls still ring.
 *
 * Returns: %TRUE if the space is muted here
 *
 * Since: 0.67.0
 */
gboolean
lattice_app_get_space_muted(
	LatticeApp  *self,
	const gchar *space_id
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(space_id != NULL, FALSE);
	return muted_list_has(self, "notifications.muted_spaces", space_id);
}

/**
 * lattice_app_set_space_muted:
 * @self: a #LatticeApp
 * @space_id: a space's room id
 * @muted: %TRUE to mute, %FALSE to notify again
 * @error: return location for a #GError
 *
 * Adds @space_id to `notifications.muted_spaces` or takes it out, and
 * saves the configuration in the background.  It is this device's
 * setting: the account's push rules, which every client shares, stay as
 * they are.
 *
 * Returns: %TRUE if the setting is in force
 *
 * Since: 0.67.0
 */
gboolean
lattice_app_set_space_muted(
	LatticeApp   *self,
	const gchar  *space_id,
	gboolean      muted,
	GError      **error
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(space_id != NULL, FALSE);
	if (*space_id != '!')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a space's id");
		return FALSE;
	}
	return muted_list_set(self, "notifications.muted_spaces", space_id, muted, error);
}

/*
 * Importing or removing a theme, in steps: an import reads the chosen
 * file on a worker thread; the change to the theme folder runs on the I/O
 * thread; the folder is read again on a worker thread, not left to the
 * folder watch, which may take seconds to see a folder that is new; and
 * the new list and ui.theme are set on the main loop, so the caller finds
 * the theme listed and chosen (or gone).
 */
typedef struct
{
	GFile                   *file;     /* to import, or NULL for a removal */
	LatticeThemeImportFlags  flags;
	gchar                   *text;     /* the file's, read once */
	gsize                    len;
	gchar                   *user_dir;
	gchar                   *nick;     /* the theme made, or to remove */
	guint                    gen;      /* theme_gen of our own rescan */
} ThemeChange;

static void
theme_change_free(
	gpointer data
){
	ThemeChange *change = data;

	g_clear_object(&change->file);
	g_free(change->text);
	g_free(change->user_dir);
	g_free(change->nick);
	g_free(change);
}

static void theme_change_list(LatticeApp *self, GTask *task);

/* the folder was read again: the list, then ui.theme */
static void
on_theme_change_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GListModel) themes = g_task_propagate_pointer(G_TASK(result), NULL);
	g_autoptr(GError) error = NULL;
	LatticeApp *self = LATTICE_APP(source);
	ThemeChange *change = g_task_get_task_data(task);

	if (self->themes == NULL || themes == NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "lattice is closing");
		return;
	}
	/* another rescan began after ours and may have seen more: once again */
	if (change->gen != self->theme_gen)
	{
		theme_change_list(self, task);
		return;
	}
	if (change->file == NULL)
	{
		g_autofree gchar *nick = lattice_config_get_string(self->config, "ui.theme");

		/* away from the theme before it goes, also when a theme that
		 * comes with lattice has the same nick */
		if (g_strcmp0(nick, change->nick) == 0 && !lattice_app_set_theme(self, "system", &error))
			g_warning("Cannot switch to the system theme: %s", error->message);
		take_themes(self, themes);
		g_task_return_boolean(task, TRUE);
		return;
	}
	take_themes(self, themes);
	if (!lattice_app_set_theme(self, change->nick, &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, g_strdup(change->nick), g_free);
}

static void
theme_change_list(
	LatticeApp *self,
	GTask      *task
){
	g_autoptr(GTask) list = g_task_new(self, NULL, on_theme_change_listed, g_object_ref(task));
	ThemeChange *change = g_task_get_task_data(task);

	/* a rescan that is under way read the folder before the change */
	change->gen = ++self->theme_gen;
	g_task_set_task_data(list, g_strdup(self->theme_dir), g_free);
	g_task_run_in_thread(list, rescan_thread);
}

static void
on_theme_change_stored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
		theme_change_list(LATTICE_APP(source), task);
}

static void
theme_change_store_thread(
	GTask        *work,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ThemeChange *change = data;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	if (change->file == NULL)
		lattice_theme_remove_internal(change->nick, change->user_dir, &error);
	else
	{
		g_autofree gchar *base = g_file_get_basename(change->file);
		g_autofree gchar *name = g_filename_display_name(base != NULL ? base : "");

		change->nick = lattice_theme_import_internal(name, change->text, change->len, change->user_dir,
		                                             change->flags, &error);
	}
	if (error != NULL)
		g_task_return_error(work, error);
	else
		g_task_return_boolean(work, TRUE);
}

static void
theme_change_store(
	LatticeApp *self,
	GTask      *task
){
	g_autoptr(GTask) work = g_task_new(self, NULL, on_theme_change_stored, g_object_ref(task));

	/* @task owns the data and outlives the work */
	g_task_set_task_data(work, g_task_get_task_data(task), NULL);
	lattice_io_run_in_thread(work, theme_change_store_thread);
}

static void
on_theme_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
		theme_change_store(LATTICE_APP(source), task);
}

static void
theme_read_thread(
	GTask        *work,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ThemeChange *change = data;
	GError *error = NULL;

	(void)source;
	change->text = lattice_theme_read_internal(change->file, &change->len, cancellable, &error);
	if (change->text == NULL)
		g_task_return_error(work, error);
	else
		g_task_return_boolean(work, TRUE);
}

/**
 * lattice_app_import_theme_async:
 * @self: a #LatticeApp
 * @file: the `.json` or `.css` file the user chose
 * @flags: what the user has agreed to so far
 * @cancellable: (nullable): a #GCancellable; honoured until the file is
 *   read, after that the import completes
 * @callback: (scope async) (closure user_data): called when done
 * @user_data: data for @callback
 *
 * Checks a theme file, copies it to the user's theme folder and switches
 * to it.  When @callback runs the theme is in lattice_app_list_themes()
 * and active.  The file is named after the theme's own name; a theme with
 * the name of one that comes with lattice is kept beside that one.
 *
 * Nothing is stored when this fails.  The error's message is for the
 * user, and its code says what to do:
 *
 * - %LATTICE_ERROR_NEEDS_CONFIRMATION: the CSS holds more than colours.
 *   Ask, then call again with %LATTICE_THEME_IMPORT_ALLOW_STYLES added.
 * - %LATTICE_ERROR_CONFLICT: the user has a theme of this name.  Ask,
 *   then call again with %LATTICE_THEME_IMPORT_REPLACE added.
 * - %LATTICE_ERROR_THEME: not a theme, or one that loads other files.
 * - %LATTICE_ERROR_IO: the file could not be read or stored.
 */
void
lattice_app_import_theme_async(
	LatticeApp              *self,
	GFile                   *file,
	LatticeThemeImportFlags  flags,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) work = NULL;
	ThemeChange *change;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(G_IS_FILE(file));

	change = g_new0(ThemeChange, 1);
	change->file = g_object_ref(file);
	change->flags = flags;
	change->user_dir = self->theme_dir != NULL ? g_strdup(self->theme_dir) : lattice_theme_get_user_dir();
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_import_theme_async);
	/* once the theme is stored, that is what the caller hears */
	g_task_set_check_cancellable(task, FALSE);
	g_task_set_task_data(task, change, theme_change_free);
	work = g_task_new(self, cancellable, on_theme_read, g_object_ref(task));
	g_task_set_task_data(work, change, NULL);
	g_task_run_in_thread(work, theme_read_thread);
}

/**
 * lattice_app_import_theme_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult passed to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the nick of the imported theme, or
 *   %NULL on error
 */
gchar *
lattice_app_import_theme_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_app_remove_theme_async:
 * @self: a #LatticeApp
 * @nick: the nick of a user theme (lattice_theme_is_user_theme())
 * @cancellable: (nullable): a #GCancellable; honoured only before the
 *   removal starts
 * @callback: (scope async) (closure user_data): called when done
 * @user_data: data for @callback
 *
 * Deletes a theme from the user's theme folder.  If it was the active
 * one, lattice switches to the system theme.  Fails with
 * %LATTICE_ERROR_DENIED for a theme that comes with lattice and with
 * %LATTICE_ERROR_NOT_FOUND when there is no such theme.
 */
void
lattice_app_remove_theme_async(
	LatticeApp          *self,
	const gchar         *nick,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(LatticeTheme) theme = NULL;
	ThemeChange *change;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(nick != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_remove_theme_async);
	if (g_task_return_error_if_cancelled(task))
		return;
	g_task_set_check_cancellable(task, FALSE);
	theme = find_theme(self, nick);
	if (theme != NULL && !lattice_theme_is_user_theme(theme))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "\"%s\" comes with lattice and cannot be removed", lattice_theme_get_label(theme));
		return;
	}
	change = g_new0(ThemeChange, 1);
	change->nick = g_strdup(nick);
	change->user_dir = self->theme_dir != NULL ? g_strdup(self->theme_dir) : lattice_theme_get_user_dir();
	g_task_set_task_data(task, change, theme_change_free);
	theme_change_store(self, task);
}

/**
 * lattice_app_remove_theme_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult passed to the callback
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the theme was removed
 */
gboolean
lattice_app_remove_theme_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
on_plugin_send_message(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *room_id,
	const gchar          *text,
	gpointer              user_data
){
	LatticeApp *self;
	LatticeAccount *account;
	g_autoptr(GError) error = NULL;

	(void)manager;
	self = LATTICE_APP(user_data);
	g_signal_emit(self, signals[SIGNAL_PLUGIN_SEND_MESSAGE], 0, plugin_id, room_id, text);

	/* the account that has the room sends it as the user */
	account = lattice_account_manager_find_room_account(self->accounts, room_id);
	if (account != NULL && !lattice_account_send_text(account, room_id, text, &error))
		g_message("plugin %s: message not sent: %s", plugin_id, error->message);
}

/*
 * notify_of_plugin:
 *
 * A plugin's notification, through the notifier of this process: the
 * frontend's where a command or a timer ran there, the daemon's for the
 * hooks it runs.  Message text stays out as everywhere else
 * (notifications.show_content): a plugin that reads messages may have put
 * some in @body.  One without `read_messages` has only its own words.
 */
static void
notify_of_plugin(
	LatticeApp  *self,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *body
){
	LatticeNotifier *notifier = lattice_account_manager_get_notifier(self->accounts);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(self->plugins, plugin_id);
	g_autoptr(LatticeNotification) notification = NULL;
	g_autoptr(GError) error = NULL;

	if (notifier == NULL || !lattice_config_get_boolean(self->config, "notifications.enabled"))
		return;
	if (body == NULL || *body == '\0')
		body = "Open lattice to see it";
	else if (!lattice_config_get_boolean(self->config, "notifications.show_content") &&
	         (plugin == NULL || lattice_plugin_has_capability(plugin, "read_messages")))
		body = "Open lattice to read it";
	notification = lattice_notification_new(NULL, NULL, NULL, title, body, LATTICE_NOTIFICATION_REASON_PLUGIN);
	lattice_notification_set_sound(notification, lattice_config_get_boolean(self->config, "notifications.sound"));
	if (!lattice_notifier_show(notifier, notification, &error))
		g_debug("plugin %s: notification not shown: %s", plugin_id, error != NULL ? error->message : "no window");
}

static void
on_plugin_notification(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	LatticeApp *self;

	(void)manager;
	self = LATTICE_APP(user_data);
	/* the app lock is closed: a plugin's text waits behind it too */
	if ((self->app_lock != NULL && lattice_app_lock_get_locked(self->app_lock)) ||
	    lattice_account_manager_get_content_locked_internal(self->accounts))
	{
		title = "lattice";
		body = NULL;
	}
	g_signal_emit(self, signals[SIGNAL_PLUGIN_NOTIFICATION], 0, plugin_id, title, body);
	notify_of_plugin(self, plugin_id, title, body);
}

static void
on_plugin_show(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *text,
	gpointer              user_data
){
	(void)manager;
	lattice_app_plugin_show_internal(LATTICE_APP(user_data), plugin_id, title, text);
}

/* Text of a plugin to read: one that runs here, or in the daemon. */
void
lattice_app_plugin_show_internal(
	LatticeApp  *self,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text
){
	/* behind a closed app lock nothing is shown */
	if (self->app_lock != NULL && lattice_app_lock_get_locked(self->app_lock))
		return;
	g_signal_emit(self, signals[SIGNAL_PLUGIN_SHOW], 0, plugin_id, title, text);
}

/* ── media pickers: sending the chosen picture ───────────────────────── */

typedef struct
{
	GWeakRef  app;
	gchar    *room_id;
	GBytes   *bytes;
	gchar    *filename;
	gchar    *dir;      /* the private directory written, for the app to keep */
	gchar    *path;
} PickSend;

static void
pick_send_free(
	gpointer data
){
	PickSend *p = data;

	g_weak_ref_clear(&p->app);
	g_free(p->room_id);
	g_clear_pointer(&p->bytes, g_bytes_unref);
	g_free(p->filename);
	g_free(p->dir);
	g_free(p->path);
	g_free(p);
}

/* the picture into a file of its own, 0600, in a fresh 0700 directory (I/O thread) */
static void
pick_write_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	PickSend *p = data;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	p->dir = lattice_file_make_private_dir("lattice-picked", &error);
	if (p->dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	p->path = g_build_filename(p->dir, p->filename, NULL);
	if (!lattice_file_write_atomic(p->path, g_bytes_get_data(p->bytes, NULL), g_bytes_get_size(p->bytes), 0600,
	                               &error))
	{
		lattice_file_wipe_dir(p->dir);
		g_clear_pointer(&p->dir, g_free);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/* queued (or refused) by the room's chat controller: the picker's answer */
static void
on_pick_attached(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	GError *error = NULL;

	if (!lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/* the file is written: the directory is the app's to keep, the file the controller's to send */
static void
on_pick_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	PickSend *p = g_task_get_task_data(G_TASK(result));
	g_autoptr(LatticeApp) self = NULL;
	LatticeChatController *controller;
	GError *error = NULL;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	self = g_weak_ref_get(&p->app);
	if (self == NULL)
	{
		lattice_file_wipe_dir_async(p->dir, NULL, NULL, NULL);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "lattice is closing");
		g_object_unref(task);
		return;
	}
	/* an upload reads the file later, and a retry may read it again:
	 * the directory lives as long as the app (wiped at dispose) */
	if (self->picked_dirs == NULL)
		self->picked_dirs = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(self->picked_dirs, g_strdup(p->dir));
	controller = lattice_app_get_chat_controller(self, p->room_id);
	if (controller == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the room is not open in this account");
		g_object_unref(task);
		return;
	}
	lattice_chat_controller_send_attachment_async(controller, p->path, NULL, g_task_get_cancellable(task),
	                                              on_pick_attached, task);
}

/*
 * pick_send:
 *
 * A media picker's LatticeMediaPickerSendFunc: the picture (checked image
 * bytes, a name lattice chose) is written to a private file off the main
 * loop and sent to the picker's room as an attachment of the active
 * account, so the upload's own rules (metadata stripping where it
 * applies, m.upload.size, encryption) are the same as any attachment's.
 * Refused while the app lock is closed.
 */
static void
pick_send(
	gpointer            data,
	LatticeMediaPicker *picker,
	GBytes             *bytes,
	const gchar        *filename,
	GTask              *task
){
	LatticeApp *self = data;
	g_autoptr(GTask) write = NULL;
	PickSend *p;

	if (self->app_lock != NULL && lattice_app_lock_get_locked(self->app_lock))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice is locked");
		return;
	}
	p = g_new0(PickSend, 1);
	g_weak_ref_init(&p->app, self);
	p->room_id = g_strdup(lattice_media_picker_get_room_id(picker));
	p->bytes = g_bytes_ref(bytes);
	p->filename = g_strdup(filename);
	write = g_task_new(NULL, g_task_get_cancellable(task), on_pick_written, g_object_ref(task));
	g_task_set_task_data(write, p, pick_send_free);
	lattice_io_run_in_thread(write, pick_write_thread);
}

static void
on_plugin_media_picker(
	LatticePluginManager *manager,
	LatticeMediaPicker   *picker,
	gpointer              user_data
){
	LatticeApp *self = LATTICE_APP(user_data);

	(void)manager;
	/* behind a closed app lock nothing is shown, and nothing is left open */
	if (self->app_lock != NULL && lattice_app_lock_get_locked(self->app_lock))
	{
		lattice_media_picker_close(picker);
		return;
	}
	lattice_media_picker_set_sender_internal(picker, pick_send, self, NULL);
	g_signal_emit(self, signals[SIGNAL_PLUGIN_MEDIA_PICKER], 0, picker);
}

/**
 * lattice_app_open_demo_media_picker:
 * @self: a #LatticeApp
 * @room_id: the room a chosen picture goes to
 *
 * Opens lattice_media_picker_new_demo() as if a plugin had (generated
 * GIFs, no network): #LatticeApp::plugin-media-picker is emitted (the
 * frontends keep it), and a chosen picture is sent to @room_id.  For the
 * demo and the screenshots.
 */
void
lattice_app_open_demo_media_picker(
	LatticeApp  *self,
	const gchar *room_id
){
	g_autoptr(LatticeMediaPicker) picker = NULL;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(room_id != NULL);
	picker = lattice_media_picker_new_demo_internal(room_id);
	lattice_media_picker_set_sender_internal(picker, pick_send, self, NULL);
	g_signal_emit(self, signals[SIGNAL_PLUGIN_MEDIA_PICKER], 0, picker);
}

/**
 * lattice_app_open_demo_choices:
 * @self: a #LatticeApp
 * @room_id: the room it is for
 *
 * Opens a picker of cards as if a plugin had (invented films and shows,
 * no network, an action answered at once and sent nowhere):
 * #LatticeApp::plugin-media-picker is emitted.  For the demo and the
 * screenshots.
 *
 * Since: 0.76.0
 */
void
lattice_app_open_demo_choices(
	LatticeApp  *self,
	const gchar *room_id
){
	g_autoptr(LatticeMediaPicker) picker = NULL;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(room_id != NULL);
	picker = lattice_media_picker_new_demo_cards_internal(room_id);
	g_signal_emit(self, signals[SIGNAL_PLUGIN_MEDIA_PICKER], 0, picker);
}

/**
 * lattice_app_add_demo_previews:
 * @self: a #LatticeApp
 *
 * Under `--demo`, lattice_demo_source_add_own_previews(); else nothing.
 * For the frontends' checks.
 */
void
lattice_app_add_demo_previews(
	LatticeApp *self
){
	g_return_if_fail(LATTICE_IS_APP(self));
	if (self->demo != NULL)
		lattice_demo_source_add_own_previews(self->demo);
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
		g_signal_connect(self->plugins, "show", G_CALLBACK(on_plugin_show), self);
		g_signal_connect(self->plugins, "media-picker", G_CALLBACK(on_plugin_media_picker), self);
		lattice_account_manager_set_plugins(self->accounts, self->plugins);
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
	/* an iOS app has the one frontend: a choice in the file, from a time
	 * when it was offered, must not keep it from starting */
	if (!lattice_config_option_is_for_this_system(lattice_config_schema_lookup("ui.backend")))
	{
		g_free(configured);
		configured = g_strdup(LATTICE_DEFAULT_BACKEND);
	}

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

static void
on_demo_previews_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeApp *self = LATTICE_APP(user_data);

	if (self->demo != NULL)
		lattice_demo_source_set_url_previews(self->demo, lattice_config_get_boolean(config, key));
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
	people_forget(self);
	self->demo = lattice_demo_source_new(0);
	self->demo_security = lattice_security_center_new_demo_internal(lattice_demo_source_get_own_user_id(self->demo));
	/* link previews follow security.url_previews, as an account's would */
	lattice_demo_source_set_url_previews(self->demo, lattice_config_get_boolean(self->config, "security.url_previews"));
	g_signal_connect(self->config, "changed::security.url_previews", G_CALLBACK(on_demo_previews_changed), self);

	/*
	 * The demo's own list is the one it updates, so it becomes the app's
	 * list; frontends read lattice_app_get_rooms() again on notify::demo.
	 */
	demo_rooms = lattice_demo_source_get_rooms(self->demo);
	g_clear_object(&self->rooms);
	self->rooms = g_object_ref(demo_rooms);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DEMO]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATE]);
	g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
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

/*
 * lattice_app_get_demo_source_internal:
 *
 * The offline demo's source, or NULL (lattice-app-groups.c).
 */
LatticeDemoSource *
lattice_app_get_demo_source_internal(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->demo;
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
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), LATTICE_SYNC_STATE_SIGNED_OUT);
	if (self->demo != NULL)
		return LATTICE_SYNC_STATE_OFFLINE;
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_sync_state(account) : LATTICE_SYNC_STATE_SIGNED_OUT;
}

/**
 * lattice_app_get_sync_status:
 * @self: a #LatticeApp
 *
 * What the status line says while the active account's first sync loads
 * (lattice_account_get_sync_status()): "Syncing 120 of 400 rooms".
 *
 * Returns: (transfer none) (nullable): the line, or %NULL when nothing
 *   loads (signed out, the demo, or up to date)
 */
const gchar *
lattice_app_get_sync_status(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return NULL;
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_sync_status(account) : NULL;
}

/**
 * lattice_app_get_sync_fraction:
 * @self: a #LatticeApp
 *
 * Returns: the active account's first-sync progress, 0.0 to 1.0, or
 *   -1.0 when nothing loads
 */
gdouble
lattice_app_get_sync_fraction(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), -1.0);
	if (self->demo != NULL)
		return -1.0;
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_sync_fraction(account) : -1.0;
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
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return lattice_demo_source_get_own_user_id(self->demo);
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_user_id(account) : NULL;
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
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return g_strdup_printf("Demo account (%s)", lattice_demo_source_get_own_user_id(self->demo));
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_label(account) : NULL;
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
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return self->rooms;
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_rooms(account) : self->empty_rooms;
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
	if (room_id == NULL)
		return NULL;
	if (self->demo == NULL)
	{
		LatticeAccount *account = lattice_account_manager_get_active(self->accounts);

		return (account != NULL) ? lattice_account_get_timeline(account, room_id) : NULL;
	}
	timeline = lattice_demo_source_get_timeline(self->demo, room_id);
	if (timeline != NULL)
	{
		g_autofree gchar *mono = lattice_config_get_string(self->config, "ui.monospace_font");

		lattice_timeline_model_set_monospace_family(timeline, mono);
	}
	return timeline;
}

/* The new list takes the old one's place, unless it is the same: an open
 * list of matches would start over for nothing. */
static void
people_take(
	LatticeApp *self,
	GListModel *fresh
){
	guint n = g_list_model_get_n_items(fresh);
	guint old = g_list_model_get_n_items(G_LIST_MODEL(self->people));
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	gboolean same = n == old;
	guint i;

	for (i = 0; i < n; i++)
	{
		LatticeMember *member = g_list_model_get_item(fresh, i);

		g_ptr_array_add(items, member);
		if (same)
		{
			g_autoptr(LatticeMember) was = g_list_model_get_item(G_LIST_MODEL(self->people), i);

			same = g_strcmp0(lattice_member_get_user_id(was), lattice_member_get_user_id(member)) == 0 &&
			       g_strcmp0(lattice_member_get_display_name(was), lattice_member_get_display_name(member)) == 0 &&
			       g_strcmp0(lattice_member_get_avatar_mxc(was), lattice_member_get_avatar_mxc(member)) == 0;
		}
	}
	if (!same)
		g_list_store_splice(self->people, 0, old, items->pdata, items->len);
}

static void
on_people_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeApp) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GListModel) people = lattice_account_list_people_finish(LATTICE_ACCOUNT(source), result, &error);

	/* another account is active, or the app is going */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || self->people == NULL ||
	    LATTICE_ACCOUNT(source) != lattice_account_manager_get_active(self->accounts))
		return;
	g_clear_object(&self->people_cancel);
	if (people == NULL)
	{
		/* asked again the next time */
		self->people_read = 0;
		g_debug("Could not list the people in the account's rooms: %s", error->message);
		return;
	}
	people_take(self, people);
}

/* the demo's rooms, read at once: there are a dozen */
static void
people_read_demo(
	LatticeApp *self
){
	g_autoptr(LatticePeopleGatherer) gatherer = NULL;
	g_autoptr(GListModel) people = NULL;
	GListModel *rooms = G_LIST_MODEL(self->rooms);
	const gchar *own = lattice_demo_source_get_own_user_id(self->demo);
	guint i;
	guint j;

	gatherer = lattice_people_gatherer_new(own, NULL);
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);
		GListModel *members = lattice_demo_source_get_members(self->demo, lattice_room_list_item_get_room_id(item));
		guint n = members != NULL ? g_list_model_get_n_items(members) : 0;

		if (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE)
			continue;
		for (j = 0; j < n; j++)
		{
			g_autoptr(LatticeMember) member = g_list_model_get_item(members, j);
			const gchar *user_id = lattice_member_get_user_id(member);

			lattice_people_gatherer_add(gatherer, user_id, lattice_member_get_display_name(member),
			                            lattice_member_get_avatar_mxc(member), n);
			if (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_DM)
				lattice_people_gatherer_add_direct(gatherer, user_id, lattice_room_list_item_get_last_activity(item));
		}
	}
	people = lattice_people_gatherer_finish(gatherer);
	people_take(self, people);
}

/**
 * lattice_app_get_people:
 * @self: a #LatticeApp
 *
 * The people the active account shares rooms with, the likeliest first
 * (lattice_account_list_people_async()), for a field that names somebody:
 * lattice_people_match() picks from it.  The first call starts reading
 * them and the list fills shortly after; a later one reads them again
 * when they are older than a few seconds.  Watch
 * #GListModel::items-changed while the field is on show.
 *
 * Returns: (transfer none): a #GListModel of #LatticeMember, the same one
 *   for the life of @self
 */
GListModel *
lattice_app_get_people(
	LatticeApp *self
){
	LatticeAccount *account;
	gint64 now = g_get_monotonic_time();

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->people == NULL)
		self->people = g_list_store_new(LATTICE_TYPE_MEMBER);
	if (self->people_read != 0 && now - self->people_read < PEOPLE_FRESH_US)
		return G_LIST_MODEL(self->people);
	if (self->demo != NULL)
	{
		self->people_read = now;
		people_read_demo(self);
		return G_LIST_MODEL(self->people);
	}
	account = self->accounts != NULL ? lattice_account_manager_get_active(self->accounts) : NULL;
	if (account == NULL || !lattice_account_get_signed_in(account) || self->people_cancel != NULL)
		return G_LIST_MODEL(self->people);
	self->people_read = now;
	self->people_cancel = g_cancellable_new();
	lattice_account_list_people_async(account, self->people_cancel, on_people_listed, g_object_ref(self));
	return G_LIST_MODEL(self->people);
}

/* LatticeChatPeopleFunc */
static GListModel *
people_for_controller(
	gpointer data
){
	return lattice_app_get_people(LATTICE_APP(data));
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
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	if (self->demo != NULL)
		return lattice_demo_source_get_members(self->demo, room_id);
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_members(account, room_id) : NULL;
}

/**
 * lattice_app_get_live_locations:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * The room's running live-location shares (the demo's, or the active
 * account's).
 *
 * Returns: (transfer none) (nullable): a #GListModel of
 *   #LatticeLiveLocation
 */
GListModel *
lattice_app_get_live_locations(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	if (self->demo != NULL)
		return lattice_demo_source_get_live_locations(self->demo, room_id);
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_live_locations(account, room_id) : NULL;
}

/**
 * lattice_app_get_call:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * The room's call (made on first use and kept): whether one is going
 * on, whether it rings, and this session's part in it.  Every joined
 * room has one; lattice_call_get_available() says whether call buttons
 * are offered.
 *
 * Returns: (transfer none) (nullable): the call, %NULL for an unknown
 *   room, an invitation or a space
 */
LatticeCall *
lattice_app_get_call(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	if (self->demo != NULL)
		return lattice_demo_source_get_call_internal(self->demo, room_id, self->config);
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_call(account, room_id) : NULL;
}

/**
 * lattice_app_get_active_call:
 * @self: a #LatticeApp
 *
 * The call this process is in (connecting, connected or reconnecting);
 * there is at most one.
 *
 * Returns: (transfer none) (nullable): the joined call, or %NULL
 */
LatticeCall *
lattice_app_get_active_call(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return lattice_call_get_joined_internal();
}

/**
 * lattice_app_leave_calls:
 * @self: a #LatticeApp
 *
 * A frontend calls this as its window (or terminal) goes for good.  The
 * call of an app that has the accounts itself is hung up: nothing would
 * show it any more.  With a lattice daemon
 * (lattice_app_get_daemon_client()) the call is the daemon's, and another
 * client may show it; the daemon hangs up by itself when the last one that
 * does disconnects.
 */
void
lattice_app_leave_calls(
	LatticeApp *self
){
	LatticeCall *call;

	g_return_if_fail(LATTICE_IS_APP(self));
	if (lattice_app_get_daemon_client(self) != NULL)
		return;
	call = lattice_app_get_active_call(self);
	if (call != NULL)
		lattice_call_hang_up(call);
}

/**
 * lattice_app_demo_ring:
 * @self: a #LatticeApp
 * @room_id: a demo room
 *
 * The offline demo only: makes @room_id's call ring as if its first
 * other member called, and emits #LatticeApp::incoming-call.  For
 * screenshots and trying the prompt; does nothing for a real account.
 *
 * Returns: %TRUE if the call now rings
 */
gboolean
lattice_app_demo_ring(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeCall *call;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	if (self->demo == NULL || room_id == NULL)
		return FALSE;
	call = lattice_demo_source_ring_internal(self->demo, room_id, self->config);
	if (call == NULL || !lattice_call_get_ringing(call))
		return FALSE;
	g_signal_emit(self, signals[SIGNAL_INCOMING_CALL], 0, call);
	return TRUE;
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
	LatticeAccount *account;
	g_autofree gchar *key = NULL;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	account = (self->demo == NULL) ? lattice_account_manager_get_active(self->accounts) : NULL;
	key = g_strdup_printf("%s\n%s", account != NULL ? lattice_account_get_user_id(account) : "demo", room_id);
	controller = g_hash_table_lookup(self->controllers, key);
	if (controller != NULL && lattice_chat_controller_get_timeline(controller) == lattice_app_get_timeline(self, room_id))
		return controller;
	timeline = lattice_app_get_timeline(self, room_id);
	if (timeline == NULL)
		return NULL;
	controller = lattice_chat_controller_new(room_id, timeline, self->config, lattice_app_get_plugins(self));
	lattice_chat_controller_set_members(controller, lattice_app_get_members(self, room_id));
	lattice_chat_controller_set_people_func_internal(controller, people_for_controller, self);
	/* /group, /ungroup, /groups (lattice-app-groups.c) */
	lattice_chat_controller_set_command_hook_internal(controller, lattice_app_run_group_command_internal, self, NULL);
	if (self->demo != NULL)
		lattice_demo_source_attach(self->demo, controller);
	else if (account != NULL)
		lattice_account_attach_controller(account, controller);
	g_hash_table_replace(self->controllers, g_steal_pointer(&key), controller);
	return controller;
}

/**
 * lattice_app_get_notification_settings:
 * @self: a #LatticeApp
 *
 * The notification settings of the active account (push rules on its
 * homeserver), or of the offline demo (kept in memory).
 *
 * Returns: (transfer none) (nullable): the settings, or %NULL when signed
 *   out
 */
LatticeNotificationSettings *
lattice_app_get_notification_settings(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
	{
		if (self->demo_notifications == NULL)
		{
			self->demo_notifications = lattice_notification_settings_new_local();
			/* the demo's showcase: a keyword and a muted room */
			lattice_notification_settings_add_keyword_async(self->demo_notifications, "lattice", NULL, NULL, NULL);
			lattice_notification_settings_add_keyword_async(self->demo_notifications, "release", NULL, NULL, NULL);
			lattice_notification_settings_set_enabled_async(self->demo_notifications,
			                                                LATTICE_NOTIFICATION_TOGGLE_CALLS, FALSE, NULL, NULL,
			                                                NULL);
		}
		return self->demo_notifications;
	}
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_notification_settings(account) : NULL;
}

/* ── threads ─────────────────────────────────────────────────────────── */

/**
 * lattice_app_get_threads:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * The room's threads (the active account's, or the demo's), newest
 * activity first, each with its reply count, newest reply and unread
 * counts.  The list updates itself; lattice_app_refresh_threads() asks
 * the server for threads the loaded history does not show.
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeThread
 */
GListModel *
lattice_app_get_threads(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL)
		return NULL;
	if (self->demo != NULL)
		return lattice_demo_source_get_threads(self->demo, room_id);
	account = lattice_app_get_active_account(self);
	return (account != NULL) ? lattice_account_get_threads(account, room_id) : NULL;
}

/**
 * lattice_app_refresh_threads:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * Asks the server for the room's threads (nothing to do in the demo).
 */
void
lattice_app_refresh_threads(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	account = lattice_app_get_active_account(self);
	if (account != NULL)
		lattice_account_refresh_threads(account, room_id);
}

/**
 * lattice_app_get_thread_timeline:
 * @self: a #LatticeApp
 * @room_id: a room id
 * @root_id: the event id of the thread root (any message can start one)
 *
 * The thread view: the root, then its replies oldest first.
 *
 * Returns: (transfer none) (nullable): the thread's timeline
 */
LatticeTimelineModel *
lattice_app_get_thread_timeline(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
){
	LatticeTimelineModel *timeline;
	LatticeAccount *account;
	g_autofree gchar *mono = NULL;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL || root_id == NULL)
		return NULL;
	if (self->demo != NULL)
		timeline = lattice_demo_source_get_thread_timeline(self->demo, room_id, root_id);
	else
	{
		account = lattice_app_get_active_account(self);
		timeline = (account != NULL) ? lattice_account_get_thread_timeline(account, room_id, root_id) : NULL;
	}
	if (timeline != NULL)
	{
		mono = lattice_config_get_string(self->config, "ui.monospace_font");
		lattice_timeline_model_set_monospace_family(timeline, mono);
	}
	return timeline;
}

/**
 * lattice_app_get_thread_controller:
 * @self: a #LatticeApp
 * @room_id: a room id
 * @root_id: the thread root
 *
 * The composer's actions for one thread: like
 * lattice_app_get_chat_controller(), but bound to the thread view and
 * with #LatticeChatController:thread-root set, so what it sends are
 * replies in the thread.  Made on first use and kept.
 *
 * Returns: (transfer none) (nullable): the controller, %NULL when the
 *   thread has no view
 */
LatticeChatController *
lattice_app_get_thread_controller(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
){
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	LatticeAccount *account;
	g_autofree gchar *key = NULL;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (room_id == NULL || root_id == NULL)
		return NULL;
	account = (self->demo == NULL) ? lattice_account_manager_get_active(self->accounts) : NULL;
	key = g_strdup_printf("%s\n%s\n%s", account != NULL ? lattice_account_get_user_id(account) : "demo", room_id,
	                      root_id);
	timeline = lattice_app_get_thread_timeline(self, room_id, root_id);
	if (timeline == NULL)
		return NULL;
	controller = g_hash_table_lookup(self->controllers, key);
	if (controller != NULL && lattice_chat_controller_get_timeline(controller) == timeline)
		return controller;
	controller = lattice_chat_controller_new(room_id, timeline, self->config, lattice_app_get_plugins(self));
	lattice_chat_controller_set_thread_root(controller, root_id);
	lattice_chat_controller_set_members(controller, lattice_app_get_members(self, room_id));
	lattice_chat_controller_set_people_func_internal(controller, people_for_controller, self);
	if (self->demo != NULL)
		lattice_demo_source_attach(self->demo, controller);
	else if (account != NULL)
		lattice_account_attach_controller(account, controller);
	g_hash_table_replace(self->controllers, g_steal_pointer(&key), controller);
	return controller;
}

/**
 * lattice_app_mark_thread_read:
 * @self: a #LatticeApp
 * @room_id: a room id
 * @root_id: the thread root
 *
 * The thread is on screen: a threaded read receipt, unread counts reset.
 * Does nothing while the app lock is closed (see lattice_app_mark_read()).
 */
void
lattice_app_mark_thread_read(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	/* as lattice_app_mark_read(): nothing is read behind the lock */
	if (lattice_app_get_app_lock(self) != NULL && lattice_app_lock_get_locked(lattice_app_get_app_lock(self)))
		return;
	if (self->demo != NULL)
	{
		lattice_demo_source_mark_thread_read(self->demo, room_id, root_id);
		return;
	}
	account = lattice_app_get_active_account(self);
	if (account != NULL)
		lattice_account_mark_thread_read(account, room_id, root_id);
}

/**
 * lattice_app_can_load_older_thread:
 * @self: a #LatticeApp
 * @room_id: a room id
 * @root_id: the thread root
 *
 * Returns: whether the thread has older replies on the server
 */
gboolean
lattice_app_can_load_older_thread(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	account = lattice_app_get_active_account(self);
	return account != NULL && lattice_account_can_load_older_thread(account, room_id, root_id);
}

/**
 * lattice_app_load_older_thread:
 * @self: a #LatticeApp
 * @room_id: a room id
 * @root_id: the thread root
 *
 * Loads older replies into the thread view.
 */
void
lattice_app_load_older_thread(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	account = lattice_app_get_active_account(self);
	if (account != NULL)
		lattice_account_load_older_thread(account, room_id, root_id);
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
static void
on_drafts_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_draft_store_load_finish(LATTICE_DRAFT_STORE(source), result, &error))
		g_warning("drafts: %s", error->message);
}

LatticeDraftStore *
lattice_app_get_drafts(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->drafts == NULL)
	{
		/* read on the I/O thread; :loaded turns TRUE when it is in */
		self->drafts = lattice_draft_store_new(NULL);
		lattice_draft_store_load_async(self->drafts, NULL, on_drafts_loaded, NULL);
		if (self->accounts != NULL)
			lattice_account_manager_set_drafts_internal(self->accounts, self->drafts);
	}
	return self->drafts;
}

/**
 * lattice_app_get_query_engine:
 * @self: a #LatticeApp
 *
 * The search engine over this app's history (every signed-in account, or
 * the demo), made on first use, with its query history in
 * `$XDG_STATE_HOME/lattice/query-history`.
 *
 * Returns: (transfer none): the engine
 */
LatticeQueryEngine *
lattice_app_get_query_engine(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->query == NULL)
	{
		g_autofree gchar *history = g_build_filename(g_get_user_state_dir(), "lattice", "query-history", NULL);

		self->query = lattice_query_engine_new(self);
		lattice_query_engine_set_history_file(self->query, history);
	}
	return self->query;
}

/**
 * lattice_app_get_ai:
 * @self: a #LatticeApp
 *
 * The AI features over this app's rooms and search index, made on first
 * use.  With AI=1 they ask models through ai-glib; without it every
 * request is refused with %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: (transfer none): the #LatticeAi
 */
LatticeAi *
lattice_app_get_ai(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->ai == NULL)
	{
		self->ai = lattice_ai_new(self, lattice_app_get_config(self));
		/* the smoke tests' echo backend: only on the offline demo, never a
		 * signed-in account, and it reaches no model */
		if (self->demo != NULL && g_strcmp0(g_getenv("LATTICE_AI_SMOKE_ECHO"), "1") == 0)
		{
			g_autoptr(LatticeAiBackend) echo = lattice_ai_backend_new_echo();

			lattice_ai_set_backend(self->ai, echo);
		}
	}
	return self->ai;
}

/**
 * lattice_app_get_widget_registry:
 * @self: a #LatticeApp
 *
 * Every widget type this app can place (dashboards, room sidebars), made
 * on first use with the built-in providers: LQL queries, the Matrix
 * models, and the plugins that are on and granted `widgets`.
 *
 * Returns: (transfer none): the registry
 */
LatticeWidgetRegistry *
lattice_app_get_widget_registry(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->widgets == NULL)
	{
		g_autoptr(LatticeWidgetProvider) lql = NULL;
		g_autoptr(LatticeWidgetProvider) matrix = NULL;
		g_autoptr(LatticeWidgetProvider) plugins = NULL;

		/* built-ins first: a plugin never shadows one of their types */
		self->widgets = lattice_widget_registry_new();
		lql = lattice_widget_lql_provider_new_internal(self);
		matrix = lattice_widget_matrix_provider_new_internal(self);
		lattice_widget_registry_add_provider(self->widgets, lql);
		lattice_widget_registry_add_provider(self->widgets, matrix);
		plugins = lattice_widget_plugin_provider_new_internal(self);
		lattice_widget_registry_add_provider(self->widgets, plugins);
	}
	return self->widgets;
}

/* ── accounts ────────────────────────────────────────────────────────── */

static void
on_account_sync_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	g_object_notify_by_pspec(G_OBJECT(user_data), props[PROP_SYNC_STATE]);
}

static void
on_account_sync_status(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	g_object_notify_by_pspec(G_OBJECT(user_data), props[PROP_SYNC_STATUS]);
}

static void
on_account_sync_fraction(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	g_object_notify_by_pspec(G_OBJECT(user_data), props[PROP_SYNC_FRACTION]);
}

static void
on_account_rooms_changed(
	LatticeAccount *account,
	gpointer        user_data
){
	(void)account;
	g_signal_emit(user_data, signals[SIGNAL_ROOMS_CHANGED], 0);
}

/* Follows the active account: its sync state and its room list. */
static void
on_account_incoming_call(
	LatticeAccount *account,
	LatticeCall    *call,
	gpointer        user_data
){
	(void)account;
	g_signal_emit(user_data, signals[SIGNAL_INCOMING_CALL], 0, call);
}

static void
on_active_account_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeApp *self;
	LatticeAccount *active;

	(void)object;
	(void)pspec;
	self = LATTICE_APP(user_data);
	active = lattice_account_manager_get_active(self->accounts);
	if (self->watched != NULL)
		g_signal_handlers_disconnect_by_data(self->watched, self);
	if (g_set_object(&self->watched, active))
		people_forget(self);
	if (active != NULL)
	{
		g_signal_connect(active, "notify::sync-state", G_CALLBACK(on_account_sync_state), self);
		g_signal_connect(active, "notify::sync-status", G_CALLBACK(on_account_sync_status), self);
		/* the fraction moves with any of these */
		g_signal_connect(active, "notify::sync-loading", G_CALLBACK(on_account_sync_fraction), self);
		g_signal_connect(active, "notify::sync-rooms-loaded", G_CALLBACK(on_account_sync_fraction), self);
		g_signal_connect(active, "notify::sync-rooms-total", G_CALLBACK(on_account_sync_fraction), self);
		g_signal_connect(active, "rooms-changed", G_CALLBACK(on_account_rooms_changed), self);
		g_signal_connect(active, "incoming-call", G_CALLBACK(on_account_incoming_call), self);
	}
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACTIVE_ACCOUNT]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATE]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_STATUS]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SYNC_FRACTION]);
	if (self->demo == NULL)
		g_signal_emit(self, signals[SIGNAL_ROOMS_CHANGED], 0);
}

/**
 * lattice_app_get_accounts:
 * @self: a #LatticeApp
 *
 * The account manager: sign-in, the account list, the active account.
 * A frontend calls lattice_account_manager_load_async() once it is up
 * (after setting its #LatticeSecretPrompt).
 *
 * Returns: (transfer none): the account manager
 */
LatticeAccountManager *
lattice_app_get_accounts(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->accounts;
}

/**
 * lattice_app_get_app_lock:
 * @self: a #LatticeApp
 *
 * The app lock (security.app_lock): frontends report input to it, hide
 * all content while #LatticeAppLock:locked is set and unlock through it.
 *
 * Returns: (transfer none): the app lock
 */
LatticeAppLock *
lattice_app_get_app_lock(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return self->app_lock;
}

/**
 * lattice_app_get_active_account:
 * @self: a #LatticeApp
 *
 * Returns: (transfer none) (nullable): the active account, or %NULL in
 *   the demo or when signed out
 */
LatticeAccount *
lattice_app_get_active_account(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return NULL;
	return lattice_account_manager_get_active(self->accounts);
}

/**
 * lattice_app_set_notifier:
 * @self: a #LatticeApp
 * @notifier: (nullable): the frontend's notifier
 *
 * Where message notifications go (see #LatticeNotifier).
 */
void
lattice_app_set_notifier(
	LatticeApp      *self,
	LatticeNotifier *notifier
){
	g_autoptr(LatticeNotifier) triage = NULL;

	g_return_if_fail(LATTICE_IS_APP(self));
	/* AI triage sits in front of the frontend's notifier; it passes
	 * everything on untouched unless ai.features.triage is on */
	if (notifier != NULL)
		triage = lattice_ai_triage_notifier_new_internal(lattice_app_get_ai(self), notifier);
	lattice_account_manager_set_notifier(self->accounts, triage);
}

/**
 * lattice_app_get_room:
 * @self: a #LatticeApp
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the active account's room, for
 *   settings and moderation (an offline room in the demo)
 */
LatticeRoom *
lattice_app_get_room(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo != NULL)
		return lattice_demo_source_get_room(self->demo, room_id);
	account = lattice_app_get_active_account(self);
	return (account != NULL) ? lattice_account_get_room(account, room_id) : NULL;
}

/**
 * lattice_app_get_room_media_hidden:
 * @self: a #LatticeApp
 * @room_id: a room's id
 *
 * Whether @room_id is in `media.hidden_rooms`: its pictures, stickers and
 * video previews are shown only once they are clicked.
 *
 * Returns: %TRUE if the room's media is hidden here
 *
 * Since: 0.67.7
 */
gboolean
lattice_app_get_room_media_hidden(
	LatticeApp  *self,
	const gchar *room_id
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(room_id != NULL, FALSE);
	return muted_list_has(self, "media.hidden_rooms", room_id);
}

/**
 * lattice_app_set_room_media_hidden:
 * @self: a #LatticeApp
 * @room_id: a room's id
 * @hidden: %TRUE to hide its media, %FALSE to show it
 * @error: return location for a #GError
 *
 * Adds @room_id to `media.hidden_rooms` or takes it out, and saves the
 * configuration in the background.  It is this device's setting.  What was
 * shown with lattice_app_show_media() is hidden again.
 *
 * Returns: %TRUE if the setting is in force
 *
 * Since: 0.67.7
 */
gboolean
lattice_app_set_room_media_hidden(
	LatticeApp   *self,
	const gchar  *room_id,
	gboolean      hidden,
	GError      **error
){
	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(room_id != NULL, FALSE);
	if (*room_id != '!')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room's id");
		return FALSE;
	}
	if (hidden && self->media_shown != NULL)
		g_hash_table_remove_all(self->media_shown);
	return muted_list_set(self, "media.hidden_rooms", room_id, hidden, error);
}

/**
 * lattice_app_get_media_shown:
 * @self: a #LatticeApp
 * @room_id: (nullable): the room @item is in
 * @item: a message
 *
 * What a frontend asks before it draws or downloads anything of a
 * message's picture, sticker, video preview or link preview's picture, its
 * BlurHash included.  An own message still being sent is always shown.
 *
 * Returns: %FALSE when only a stand-in may be drawn, for the user to click
 *   (lattice_app_show_media())
 *
 * Since: 0.67.7
 */
gboolean
lattice_app_get_media_shown(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	g_autofree gchar *key = NULL;
	const gchar *event_id;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), FALSE);
	event_id = lattice_timeline_item_get_event_id(item);
	if (room_id == NULL || event_id == NULL || !lattice_app_get_room_media_hidden(self, room_id))
		return TRUE;
	key = g_strdup_printf("%s\n%s", room_id, event_id);
	return self->media_shown != NULL && g_hash_table_contains(self->media_shown, key);
}

/**
 * lattice_app_show_media:
 * @self: a #LatticeApp
 * @room_id: (nullable): the room @item is in
 * @item: a message whose media is hidden
 *
 * The user clicked it: lattice_app_get_media_shown() is %TRUE for this
 * message until lattice ends or the room's media is hidden again.
 *
 * Since: 0.67.7
 */
void
lattice_app_show_media(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	const gchar *event_id;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(LATTICE_IS_TIMELINE_ITEM(item));
	event_id = lattice_timeline_item_get_event_id(item);
	if (room_id == NULL || event_id == NULL)
		return;
	if (self->media_shown == NULL)
		self->media_shown = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_hash_table_add(self->media_shown, g_strdup_printf("%s\n%s", room_id, event_id));
}

/**
 * lattice_app_can_animate_in_room:
 * @self: a #LatticeApp
 * @room_id: (nullable): the room an image is shown in; %NULL when it is
 *   not a room's (a profile picture)
 *
 * What a frontend asks before it decodes the frames of an animated image:
 * lattice_media_can_animate_in_room() for that room.  One that is not
 * known counts as encrypted.
 *
 * Returns: %TRUE when animations play there; else show the first frame
 *
 * Since: 0.67.1
 */
gboolean
lattice_app_can_animate_in_room(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeRoom *room;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	room = room_id != NULL ? lattice_app_get_room(self, room_id) : NULL;
	return lattice_media_can_animate_in_room(self->config, room == NULL || lattice_room_get_encrypted(room));
}

/**
 * lattice_app_open_room:
 * @self: a #LatticeApp
 * @room_id: (nullable): the room a frontend now shows, or %NULL when it
 *   shows none
 *
 * Tells the active account (the `room_opened` hook, read marker; to the
 * daemon also whose notifications are not needed), see
 * lattice_account_open_room().
 */
void
lattice_app_open_room(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	account = lattice_app_get_active_account(self);
	if (account != NULL)
		lattice_account_open_room(account, room_id);
}

/**
 * lattice_app_mark_read:
 * @self: a #LatticeApp
 * @room_id: a room on screen with new messages
 *
 * Moves the read marker (see lattice_account_mark_read()).  Does
 * nothing while the app lock is closed: nothing is on screen then, and
 * a read marker (and receipt) would tell the sender a message was seen
 * that nobody saw.  Frontends mark the open room read again on unlock.
 *
 * Called from the timeline's #GListModel::items-changed, for messages that
 * arrive while the room is in view, it also keeps the "New messages" row
 * from being shown for them.
 */
void
lattice_app_mark_read(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;
	LatticeTimelineModel *timeline;

	g_return_if_fail(LATTICE_IS_APP(self));
	if (lattice_app_get_app_lock(self) != NULL && lattice_app_lock_get_locked(lattice_app_get_app_lock(self)))
		return;
	account = lattice_app_get_active_account(self);
	/* only one that is there: "Mark all as read" comes by for every room */
	if (self->demo != NULL)
		timeline = lattice_demo_source_get_timeline(self->demo, room_id);
	else
		timeline = account != NULL ? lattice_account_peek_timeline_internal(account, room_id) : NULL;
	if (timeline != NULL)
		lattice_timeline_model_seen_internal(timeline);
	if (self->demo != NULL)
	{
		lattice_demo_source_mark_read(self->demo, room_id);
		return;
	}
	if (account != NULL)
		lattice_account_mark_read(account, room_id);
}

/*
 * mark_unread_threads:
 *
 * Every thread of @room_id with unread replies is marked read (a
 * threaded receipt on its newest reply).  The list is copied first: a
 * thread marked read may resort it.
 *
 * Returns: whether any thread was unread
 */
static gboolean
mark_unread_threads(
	LatticeApp  *self,
	const gchar *room_id
){
	GListModel *threads;
	g_autoptr(GPtrArray) roots = NULL;
	guint i;

	threads = lattice_app_get_threads(self, room_id);
	if (threads == NULL)
		return FALSE;
	roots = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < g_list_model_get_n_items(threads); i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);

		if (lattice_thread_get_unread_count(thread) > 0 || lattice_thread_get_highlight_count(thread) > 0)
			g_ptr_array_add(roots, g_strdup(lattice_thread_get_root_id(thread)));
	}
	for (i = 0; i < roots->len; i++)
		lattice_app_mark_thread_read(self, room_id, roots->pdata[i]);
	return roots->len > 0;
}

/**
 * lattice_app_mark_all_read:
 * @self: a #LatticeApp
 * @space_id: (nullable): a space's room id, or %NULL for every room
 *
 * "Mark all as read": the read marker of every room with unread messages
 * or mentions moves to its newest message (lattice_app_mark_read()), and
 * every thread with unread replies gets its own threaded receipt
 * (lattice_app_mark_thread_read()): all of the active account's rooms,
 * or a space's rooms, its sub-spaces' included
 * (lattice_room_list_model_list_in_space()).  A room whose only unread
 * messages are in threads is marked too; the room list's counts leave
 * thread replies out, so such a room was skipped and its threads stayed
 * unread.  Invitations and the spaces themselves are left alone.
 *
 * Returns: how many rooms were marked
 */
guint
lattice_app_mark_all_read(
	LatticeApp  *self,
	const gchar *space_id
){
	LatticeRoomListModel *rooms;
	g_autoptr(GListModel) list = NULL;
	guint marked = 0;
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), 0);
	rooms = lattice_app_get_rooms(self);
	if (rooms == NULL)
		return 0;
	list = (space_id != NULL) ? lattice_room_list_model_list_in_space(rooms, space_id, FALSE)
	                          : lattice_room_list_model_list_rooms(rooms);
	for (i = 0; list != NULL && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, i);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(item);
		const gchar *room_id = lattice_room_list_item_get_room_id(item);
		gboolean unread;

		if ((flags & (LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE)) != 0)
			continue;
		unread = lattice_room_list_item_get_unread(item);
		/* the threads with unread replies: each gets its threaded receipt */
		if (mark_unread_threads(self, room_id))
			unread = TRUE;
		if (!unread)
			continue;
		lattice_app_mark_read(self, room_id);
		marked++;
	}
	return marked;
}

/**
 * lattice_app_set_typing:
 * @self: a #LatticeApp
 * @room_id: the room whose composer changed
 * @typing: %TRUE on every edit, %FALSE when sent or emptied
 *
 * Debounced typing notifications (see lattice_account_set_typing()).
 */
void
lattice_app_set_typing(
	LatticeApp  *self,
	const gchar *room_id,
	gboolean     typing
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	account = lattice_app_get_active_account(self);
	if (account != NULL)
		lattice_account_set_typing(account, room_id, typing);
}

/**
 * lattice_app_get_typing_label:
 * @self: a #LatticeApp
 * @room_id: a room
 *
 * Returns: (transfer full) (nullable): "Alice is typing…", or %NULL
 */
gchar *
lattice_app_get_typing_label(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	account = lattice_app_get_active_account(self);
	return (account != NULL) ? lattice_account_get_typing_label(account, room_id) : NULL;
}

/**
 * lattice_app_set_status_message:
 * @self: a #LatticeApp
 * @status: (nullable): the status ("at lunch"); %NULL or "" clears it
 * @error: return location for a #GError
 *
 * The active account's status, shared with presence (what `/status`
 * does).  Refused with %LATTICE_ERROR_DENIED while
 * `security.send_presence` is off.
 *
 * |[<!-- language="C" -->
 * if (!lattice_app_set_status_message (app, "at lunch", &error))
 *   show (error->message);
 * ]|
 *
 * Returns: %TRUE if it is being set
 */
gboolean
lattice_app_set_status_message(
	LatticeApp  *self,
	const gchar *status,
	GError     **error
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return lattice_account_set_status_message(account, status, error);
}

/**
 * lattice_app_set_user_active:
 * @self: a #LatticeApp
 * @active: whether the user is at lattice (its window focused)
 *
 * Presence follows the user: with `security.send_presence` on, every
 * signed-in account shows online while @active and away (unavailable)
 * while not.  With it off (the default) nothing is shared.  Frontends call
 * it when their window gains or loses focus:
 *
 * |[<!-- language="C" -->
 * g_signal_connect (window, "notify::is-active", G_CALLBACK (on_active), app);
 * ...
 * lattice_app_set_user_active (app, gtk_window_is_active (window));
 * ]|
 */
void
lattice_app_set_user_active(
	LatticeApp *self,
	gboolean    active
){
	GListModel *accounts;
	guint n;
	guint i;

	g_return_if_fail(LATTICE_IS_APP(self));
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self));
	n = accounts != NULL ? g_list_model_get_n_items(accounts) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		lattice_account_set_user_active(account, active);
	}
}

/* An account was added: it does as the others. */
static void
on_stays_accounts(
	GListModel *accounts,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeApp *self = LATTICE_APP(user_data);
	guint i;

	(void)removed;
	for (i = position; i < position + added; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		lattice_account_set_stays_connected(account, self->stays);
	}
}

/**
 * lattice_app_set_stays_connected:
 * @self: a #LatticeApp
 * @stays: whether the program goes on while the user is away
 *
 * For a frontend on a system that stops a program which is not on the
 * screen (Android), once it arranged that this one goes on: every account,
 * later ones included, then looks after its connection while the user is
 * away, too (lattice_account_set_stays_connected()).
 */
void
lattice_app_set_stays_connected(
	LatticeApp *self,
	gboolean    stays
){
	GListModel *accounts;

	g_return_if_fail(LATTICE_IS_APP(self));
	self->stays = stays != FALSE;
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self));
	if (accounts == NULL)
		return;
	if (!self->stays_followed)
		g_signal_connect_object(accounts, "items-changed", G_CALLBACK(on_stays_accounts), self, 0);
	self->stays_followed = TRUE;
	on_stays_accounts(accounts, 0, 0, g_list_model_get_n_items(accounts), self);
}

/**
 * lattice_app_check_connection:
 * @self: a #LatticeApp
 *
 * Every signed-in account asks its server for news at once, on a new
 * connection (lattice_account_check_connection()).  Call it when the system
 * woke the program while the device sleeps.
 */
void
lattice_app_check_connection(
	LatticeApp *self
){
	GListModel *accounts;
	guint i;

	g_return_if_fail(LATTICE_IS_APP(self));
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self));
	for (i = 0; accounts != NULL && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		lattice_account_check_connection(account);
	}
}

/**
 * lattice_app_get_scheduled_messages:
 * @self: a #LatticeApp
 *
 * The active account's messages waiting to be sent later ("send later":
 * /later, the composer's Send later menu), earliest first.  Each is a
 * #LatticeScheduledMessage; lattice_scheduled_message_describe() gives a
 * line for a list.
 *
 * |[<!-- language="C" -->
 * GListModel *later = lattice_app_get_scheduled_messages (app);
 * guint n = later != NULL ? g_list_model_get_n_items (later) : 0;
 * ]|
 *
 * Returns: (transfer none) (nullable): the list, or %NULL when no
 *   account is signed in (or in the offline demo)
 */
GListModel *
lattice_app_get_scheduled_messages(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	account = lattice_app_get_active_account(self);
	return account != NULL ? lattice_account_get_scheduled_messages(account) : NULL;
}

/**
 * lattice_app_send_scheduled_now:
 * @self: a #LatticeApp
 * @id: a scheduled message's id (lattice_scheduled_message_get_id())
 * @error: return location for a #GError
 *
 * Sends a scheduled message now: lattice sends one it keeps; for one the
 * homeserver holds it asks the server to send it.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_app_send_scheduled_now(
	LatticeApp  *self,
	const gchar *id,
	GError     **error
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return FALSE;
	}
	return lattice_account_send_scheduled_now(account, id, error);
}

/**
 * lattice_app_cancel_scheduled:
 * @self: a #LatticeApp
 * @id: a scheduled message's id
 * @error: return location for a #GError
 *
 * Cancels a scheduled message (on the server too) and returns its text,
 * so "Edit" can put it back in the composer.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL on error
 */
gchar *
lattice_app_cancel_scheduled(
	LatticeApp  *self,
	const gchar *id,
	GError     **error
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "not signed in");
		return NULL;
	}
	return lattice_account_cancel_scheduled(account, id, error);
}

/**
 * lattice_app_retry_decryption:
 * @self: a #LatticeApp
 * @room_id: the room of the message
 * @event_id: an encrypted message shown as "Unable to decrypt"
 *
 * The "Retry decryption" message action: decrypts the message again with
 * the keys this session holds now and asks the key backup for its key
 * again, even when the backup did not hold it before (another session
 * may have backed it up since).  The row updates by itself: it decrypts,
 * or its reason says what the backup answered.
 *
 * |[<!-- language="C" -->
 * if (lattice_timeline_item_get_kind (item) == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
 *   lattice_app_retry_decryption (app, room_id, lattice_timeline_item_get_event_id (item));
 * ]|
 *
 * Returns: %TRUE if it decrypted at once or the backup is being asked;
 *   %FALSE when there is nothing to retry (no account, not encrypted,
 *   already readable, or no backup key on this session)
 */
gboolean
lattice_app_retry_decryption(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *event_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	account = lattice_app_get_active_account(self);
	return account != NULL && lattice_account_retry_decryption(account, room_id, event_id);
}

/**
 * lattice_app_can_load_older:
 * @self: a #LatticeApp
 * @room_id: a room
 *
 * Returns: whether lattice_app_load_older() may find more history
 */
gboolean
lattice_app_can_load_older(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	account = lattice_app_get_active_account(self);
	return account != NULL && lattice_account_can_load_older(account, room_id);
}

static void
on_older_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_account_load_older_finish(LATTICE_ACCOUNT(source), result, &error))
		g_warning("older history not loaded: %s", error->message);
}

/**
 * lattice_app_load_older:
 * @self: a #LatticeApp
 * @room_id: a room scrolled to its top
 *
 * Back-pagination, fire and forget: older events appear at the start of
 * the room's timeline.  A load already running is not repeated.
 */
void
lattice_app_load_older(
	LatticeApp  *self,
	const gchar *room_id
){
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	account = lattice_app_get_active_account(self);
	if (account != NULL && lattice_account_can_load_older(account, room_id))
		lattice_account_load_older_async(account, room_id, 0, NULL, on_older_loaded, NULL);
}

/* The account's page finished: the app's task reports it. */
static void
on_older_loaded_task(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	GError *error = NULL;

	if (!lattice_account_load_older_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		g_warning("older history not loaded: %s", error->message);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_app_load_older_async:
 * @self: a #LatticeApp
 * @room_id: a room of the active account
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): completed with lattice_app_load_older_finish()
 * @user_data: data for @callback
 *
 * Back-pagination with a completion: one page of older events (the store
 * first, then the homeserver) appears at the start of the room's
 * timeline, then @callback runs.  A frontend whose transcript does not
 * fill its view calls it again from @callback until it does, or until
 * lattice_app_can_load_older() is %FALSE; a page may add no visible
 * message (reactions, edits), so it bounds how many such pages it asks for.
 *
 * Example: |[<!-- language="C" -->
 * lattice_app_load_older_async(app, room_id, cancellable, on_page, view);
 * ]|
 *
 * When no account is signed in, or nothing older can be loaded right now
 * (none exists, or a page is already loading), it completes at once with
 * %TRUE and changes nothing.
 */
void
lattice_app_load_older_async(
	LatticeApp          *self,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	g_return_if_fail(room_id != NULL);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_load_older_async);
	account = lattice_app_get_active_account(self);
	if (account == NULL || !lattice_account_can_load_older(account, room_id))
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	lattice_account_load_older_async(account, room_id, 0, cancellable, on_older_loaded_task,
	                                 g_steal_pointer(&task));
}

/**
 * lattice_app_load_older_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the page loaded (or there was nothing to load)
 */
gboolean
lattice_app_load_older_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── end-to-end encryption and media ─────────────────────────────────── */

/**
 * lattice_app_get_security:
 * @self: a #LatticeApp
 *
 * The active account's end-to-end encryption (the demo account's offline
 * one under `--demo`), or %NULL when signed out.  Frontends draw the
 * Security & Privacy page, the verification dialogs and the "verify this
 * session" banner from it.
 *
 * Returns: (transfer none) (nullable): the security center
 */
LatticeSecurityCenter *
lattice_app_get_security(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	if (self->demo_security != NULL)
		return self->demo_security;
	account = lattice_app_get_active_account(self);
	return (account != NULL) ? lattice_account_get_security(account) : NULL;
}

static void
on_app_media(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GBytes *bytes;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	bytes = lattice_account_download_media_finish(LATTICE_ACCOUNT(source), result, NULL, &error);
	if (bytes == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
	g_object_unref(task);
}

/**
 * lattice_app_download_media_async:
 * @self: a #LatticeApp
 * @mxc_uri: an `mxc://` address from a timeline item, room or member
 * @thumbnail_width: a thumbnail width, or 0 for the original
 * @thumbnail_height: a thumbnail height, or 0 for the original
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_download_media_finish()
 * @user_data: data for @callback
 *
 * Media for display or saving, from the active account
 * (lattice_account_download_media_async(): authenticated media,
 * encrypted attachments decrypted and checked) or, under `--demo`, the
 * demo's generated images.  Frontends decode the bytes with
 * lattice_media_decode_image().
 */
void
lattice_app_download_media_async(
	LatticeApp          *self,
	const gchar         *mxc_uri,
	guint                thumbnail_width,
	guint                thumbnail_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_download_media_async);
	if (mxc_uri == NULL || !g_str_has_prefix(mxc_uri, "mxc://"))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an mxc:// address");
		g_object_unref(task);
		return;
	}
	if (self->demo != NULL)
	{
		GError *error = NULL;
		GBytes *bytes = lattice_demo_source_get_media(self->demo, mxc_uri, &error);

		if (bytes == NULL)
			g_task_return_error(task, error);
		else
			g_task_return_pointer(task, bytes, (GDestroyNotify)g_bytes_unref);
		g_object_unref(task);
		return;
	}
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "signed out");
		g_object_unref(task);
		return;
	}
	lattice_account_download_media_async(account, mxc_uri, thumbnail_width, thumbnail_height, cancellable,
	                                     on_app_media, task);
}

/**
 * lattice_app_download_media_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @mimetype: (out) (optional) (transfer full): the type sniffed from the
 *   bytes
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the encoded bytes
 */
GBytes *
lattice_app_download_media_finish(
	LatticeApp  *self,
	GAsyncResult *result,
	gchar      **mimetype,
	GError     **error
){
	GBytes *bytes;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	bytes = g_task_propagate_pointer(G_TASK(result), error);
	if (bytes != NULL && mimetype != NULL)
		*mimetype = lattice_media_sniff_mimetype(bytes, NULL);
	return bytes;
}

/* ── image packs and uploads (lattice-account-emotes.c) ──────────────── */

/* Whether @pack has an image usable as @usage (NONE: any image). */
static gboolean
pack_offers(
	LatticeStickerPack  *pack,
	LatticeStickerUsage  usage
){
	GListModel *stickers;
	guint i;

	stickers = lattice_sticker_pack_get_stickers(pack);
	for (i = 0; i < g_list_model_get_n_items(stickers); i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);

		if (usage == LATTICE_STICKER_USAGE_NONE ||
		    (lattice_sticker_pack_get_sticker_usage(pack, sticker) & usage) != 0)
			return TRUE;
	}
	return FALSE;
}

static void
append_packs(
	GListStore          *out,
	GListModel          *packs,
	LatticeStickerUsage  usage
){
	guint i;

	for (i = 0; packs != NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);

		if (pack_offers(pack, usage))
			g_list_store_append(out, pack);
	}
}

static void
on_stickers_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)user_data;
	(void)lattice_sticker_store_load_finish(LATTICE_STICKER_STORE(source), result, NULL);
}

/**
 * lattice_app_preload:
 * @self: a #LatticeApp
 *
 * Starts reading, on worker threads, what a frontend will soon want and
 * the app otherwise reads on first use: the drafts file and the local
 * sticker packs.  Returns at once.  A frontend calls it as it starts.
 */
void
lattice_app_preload(
	LatticeApp *self
){
	LatticeStickerStore *store;

	g_return_if_fail(LATTICE_IS_APP(self));
	(void)lattice_app_get_drafts(self);
	store = lattice_app_get_stickers(self);
	if (!lattice_sticker_store_is_loaded(store) && !lattice_sticker_store_is_loading(store))
		lattice_sticker_store_load_async(store, NULL, on_stickers_loaded, NULL);
}

/**
 * lattice_app_get_sticker_packs:
 * @self: a #LatticeApp
 * @room_id: (nullable): the room being written in
 * @usage: only packs with images usable this way
 *   (%LATTICE_STICKER_USAGE_STICKER for a sticker picker,
 *   %LATTICE_STICKER_USAGE_EMOTICON for custom emoji,
 *   %LATTICE_STICKER_USAGE_NONE for every pack)
 *
 * What a picker offers in @room_id: the local packs of the sticker store
 * (read on a worker thread on first use; see lattice_app_preload()), then the active account's packs from the server
 * (its personal pack and, with `stickers.show_room_packs`, the room's and
 * the enabled rooms' packs; see lattice_account_get_emote_packs()), or
 * the demo's pack.
 *
 * Returns: (transfer full): a #GListModel of #LatticeStickerPack
 */
GListModel *
lattice_app_get_sticker_packs(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeStickerUsage  usage
){
	LatticeStickerStore *store;
	LatticeAccount *account;
	GListStore *out;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	out = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	store = lattice_app_get_stickers(self);
	/* the local packs are read off the main loop; until then a picker
	 * shows the server's (LatticeStickerStore::loaded says when) */
	if (!lattice_sticker_store_is_loaded(store) && !lattice_sticker_store_is_loading(store))
		lattice_sticker_store_load_async(store, NULL, on_stickers_loaded, NULL);
	append_packs(out, lattice_sticker_store_get_packs(store), usage);
	if (self->demo != NULL)
		append_packs(out, lattice_demo_source_get_emote_packs(self->demo), usage);
	else
	{
		account = lattice_account_manager_get_active(self->accounts);
		if (account != NULL)
			append_packs(out, lattice_account_get_emote_packs(account, room_id), usage);
	}
	return G_LIST_MODEL(out);
}

/**
 * lattice_app_get_upload_limit:
 * @self: a #LatticeApp
 *
 * The active account's upload limit (see
 * lattice_account_get_upload_limit()).
 *
 * Returns: the limit in bytes, 0 when unknown (and in the demo)
 */
guint64
lattice_app_get_upload_limit(
	LatticeApp *self
){
	LatticeAccount *account;

	g_return_val_if_fail(LATTICE_IS_APP(self), 0);
	if (self->demo != NULL)
		return 0;
	account = lattice_account_manager_get_active(self->accounts);
	return (account != NULL) ? lattice_account_get_upload_limit(account) : 0;
}

/* ── account commands (no room open) ─────────────────────────────────── */

/*
 * The commands that need an account but no room: a terminal user with a
 * fresh account has no room to type them in, so the frontend runs them
 * here.  Everything else in the composer's command list acts on the open
 * room and is refused with "needs an open room".
 */
static const gchar *const account_commands[] = { "join", "dm", "createroom", NULL };

/* Splits "/name args" into a static-free name and the trimmed argument. */
static gboolean
split_command(
	const gchar  *line,
	gchar       **name,
	gchar       **argument
){
	const gchar *p;
	const gchar *space;

	if (line == NULL)
		return FALSE;
	while (g_ascii_isspace(*line))
		line++;
	if (line[0] != '/' || line[1] == '/' || line[1] == '\0')
		return FALSE;
	p = line + 1;
	space = strchr(p, ' ');
	*name = (space != NULL) ? g_strndup(p, (gsize)(space - p)) : g_strdup(p);
	*argument = g_strstrip(g_strdup(space != NULL ? space + 1 : ""));
	return TRUE;
}

/**
 * lattice_app_is_account_command:
 * @line: (nullable): a composer line
 *
 * Returns: whether @line is a command lattice_app_run_account_command_async()
 *   runs (/join, /dm, /createroom), which need no open room
 */
gboolean
lattice_app_is_account_command(
	const gchar *line
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *argument = NULL;

	if (!split_command(line, &name, &argument))
		return FALSE;
	return g_strv_contains(account_commands, name);
}

static void
on_account_command_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	gchar *room_id;

	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/**
 * lattice_app_run_account_command_async:
 * @self: a #LatticeApp
 * @line: the composer line: `/join #room:server`, `/dm @user:server` or
 *   `/createroom name`
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_run_account_command_finish()
 * @user_data: data for @callback
 *
 * Runs an account command with the active account, for a frontend with no
 * room open (a fresh account has none to type commands in).  Direct chats
 * and new rooms are end-to-end encrypted and private.  Fails with
 * %LATTICE_ERROR_INVALID (not one of these commands, or no argument; the
 * message names what is missing), %LATTICE_ERROR_NOT_SUPPORTED (demo or
 * signed out), or the server's error.
 */
void
lattice_app_run_account_command_async(
	LatticeApp          *self,
	const gchar         *line,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LatticeAccount *account;
	g_autofree gchar *name = NULL;
	g_autofree gchar *argument = NULL;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_run_account_command_async);
	if (!split_command(line, &name, &argument) || !g_strv_contains(account_commands, name))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "%s needs an open room; without one: /join #room:server, /dm @user:server or "
		                        "/createroom name", name != NULL ? name : "this");
		g_object_unref(task);
		return;
	}
	if (*argument == '\0' || !g_utf8_validate(argument, -1, NULL) || strlen(argument) > 255)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/%s needs an argument", name);
		g_object_unref(task);
		return;
	}
	account = (self->demo == NULL) ? lattice_account_manager_get_active(self->accounts) : NULL;
	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "/%s needs a signed-in account",
		                        name);
		g_object_unref(task);
		return;
	}
	if (g_strcmp0(name, "join") == 0)
		lattice_account_join_room_async(account, argument, cancellable, on_account_command_done, task);
	else if (g_strcmp0(name, "dm") == 0)
		lattice_account_create_dm_async(account, argument, TRUE, cancellable, on_account_command_done, task);
	else
		lattice_account_create_room_async(account, argument, NULL, FALSE, TRUE, NULL, cancellable,
		                                  on_account_command_done, task);
}

/**
 * lattice_app_run_account_command_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the room id to open (joined,
 *   created, or the direct chat), or %NULL with @error set
 */
gchar *
lattice_app_run_account_command_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── one message, fetched ────────────────────────────────────────────── */

static void
on_app_event_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	LatticeApp *self = g_task_get_source_object(task);
	GError *error = NULL;
	g_autoptr(LatticeEventData) data = lattice_account_fetch_event_finish(LATTICE_ACCOUNT(source), result, &error);

	if (data == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, lattice_timeline_item_new_from_event(data, lattice_app_get_own_user_id(self), NULL),
	                      g_object_unref);
}

/**
 * lattice_app_fetch_event_async:
 * @self: a #LatticeApp
 * @room_id: a room
 * @event_id: a message of it
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_fetch_event_finish()
 * @user_data: data for @callback
 *
 * One message as a row shows it, whether or not it is loaded in the
 * room's timeline (lattice_account_fetch_event_async(); the demo's from
 * its own rooms).  A pinned message far back in the history is found
 * this way.
 */
void
lattice_app_fetch_event_async(
	LatticeApp          *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_fetch_event_async);
	if (self->demo != NULL)
	{
		LatticeTimelineModel *timeline = lattice_demo_source_get_timeline(self->demo, room_id);
		LatticeTimelineItem *item = timeline != NULL && event_id != NULL
		                            ? lattice_timeline_model_lookup(timeline, event_id, NULL) : NULL;

		if (item == NULL)
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the message was not found");
		else
			g_task_return_pointer(task, g_object_ref(item), g_object_unref);
		g_object_unref(task);
		return;
	}
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "signed out");
		g_object_unref(task);
		return;
	}
	lattice_account_fetch_event_async(account, room_id, event_id, cancellable, on_app_event_fetched, task);
}

/**
 * lattice_app_fetch_event_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the message as a row
 */
LatticeTimelineItem *
lattice_app_fetch_event_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_app_get_daemon_client:
 * @self: a #LatticeApp
 *
 * Whether this is a client of the lattice daemon
 * (lattice_daemon_client_attach()): the accounts are the daemon's, and so
 * are the notifications and the tray icon.
 *
 * Returns: (transfer none) (nullable) (type LatticeDaemonClient): the
 *   connection, or %NULL when the accounts are this process's own
 */
struct _LatticeDaemonClient *
lattice_app_get_daemon_client(
	LatticeApp *self
){
	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	return lattice_account_manager_get_daemon_client_internal(self->accounts);
}
