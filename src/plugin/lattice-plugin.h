/* lattice-plugin.h - one plugin: its manifest, grants and state
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PLUGIN_H
#define LATTICE_PLUGIN_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LATTICE_PLUGIN_MANIFEST:
 *
 * The file name of a plugin's manifest inside its directory.
 */
#define LATTICE_PLUGIN_MANIFEST "plugin.yaml"

/**
 * LATTICE_PLUGIN_MANIFEST_MAX_BYTES:
 *
 * Largest manifest read, in bytes; a bigger file is refused unread.
 */
#define LATTICE_PLUGIN_MANIFEST_MAX_BYTES (64 * 1024)

/**
 * LATTICE_PLUGIN_ENTRY_MAX_BYTES:
 *
 * Largest entry script loaded, in bytes.
 */
#define LATTICE_PLUGIN_ENTRY_MAX_BYTES (1024 * 1024)

/**
 * LatticePluginState:
 * @LATTICE_PLUGIN_STATE_UNLOADED: discovered and valid, not loaded (yet)
 * @LATTICE_PLUGIN_STATE_LOADED: loaded and receiving hooks
 * @LATTICE_PLUGIN_STATE_DISABLED: switched off by `plugins.disabled`
 * @LATTICE_PLUGIN_STATE_FAILED: failed to load, or was disabled after a
 *   crash, a runaway loop or a memory overrun; the reason says which
 *
 * Where a plugin is in its life.  New values are only ever appended.
 */
typedef enum
{
	LATTICE_PLUGIN_STATE_UNLOADED,
	LATTICE_PLUGIN_STATE_LOADED,
	LATTICE_PLUGIN_STATE_DISABLED,
	LATTICE_PLUGIN_STATE_FAILED
} LatticePluginState;

GType
lattice_plugin_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PLUGIN_STATE (lattice_plugin_state_get_type ())

/**
 * LatticePluginSettingType:
 * @LATTICE_PLUGIN_SETTING_TEXT: a line of text (a text box)
 * @LATTICE_PLUGIN_SETTING_CHOICE: one of the manifest's choices (a drop-down)
 * @LATTICE_PLUGIN_SETTING_TOGGLE: on or off, "true" or "false" (a check box)
 * @LATTICE_PLUGIN_SETTING_SECRET: a credential (a password box): kept in
 *   the secret store, never in the configuration and never given to the
 *   plugin; lattice sends it itself, as a request header, to the site of
 *   the origin setting it is `for` (lattice_plugin_manager_set_secret_async())
 *
 * What kind of value a plugin setting holds, and so which widget edits
 * it.  New values are only ever appended.
 */
typedef enum
{
	LATTICE_PLUGIN_SETTING_TEXT,
	LATTICE_PLUGIN_SETTING_CHOICE,
	LATTICE_PLUGIN_SETTING_TOGGLE,
	LATTICE_PLUGIN_SETTING_SECRET
} LatticePluginSettingType;

GType
lattice_plugin_setting_type_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PLUGIN_SETTING_TYPE (lattice_plugin_setting_type_get_type ())

/**
 * LATTICE_PLUGIN_MAX_SETTINGS:
 * The most settings a manifest may declare.
 */
#define LATTICE_PLUGIN_MAX_SETTINGS (16)

/**
 * LATTICE_PLUGIN_SETTING_MAX_BYTES:
 * The longest value a text setting takes, in bytes.
 */
#define LATTICE_PLUGIN_SETTING_MAX_BYTES (512)

/* the most widgets one plugin declares */
#define LATTICE_PLUGIN_MAX_WIDGETS (8)

/* the shortest refresh interval of a plugin's widget, in seconds */
#define LATTICE_PLUGIN_WIDGET_MIN_REFRESH (60)

/**
 * LATTICE_PLUGIN_SECRET_SAVED:
 * What the configuration holds for a secret setting that has a value in
 * the secret store (the value itself never is in the configuration).
 */
#define LATTICE_PLUGIN_SECRET_SAVED "saved"

/**
 * LATTICE_PLUGIN_SECRET_MAX_BYTES:
 * The longest credential a secret setting takes, in bytes.
 */
#define LATTICE_PLUGIN_SECRET_MAX_BYTES (4096)

/**
 * LatticePluginHook:
 * @LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED: a message was added to a timeline
 *   (needs `read_messages`); Lua `on_message_received`, Tallow
 *   `on_message_received`
 * @LATTICE_PLUGIN_HOOK_BEFORE_SEND: the user is sending from the composer
 *   (needs `read_messages`); may return replacement text or veto
 * @LATTICE_PLUGIN_HOOK_COMMAND: the user typed a `/command` the plugin
 *   registered (needs `commands`); may return text to show
 * @LATTICE_PLUGIN_HOOK_ROOM_OPENED: a frontend opened a room
 * @LATTICE_PLUGIN_HOOK_TIMER: a timer fired
 * @LATTICE_PLUGIN_HOOK_HTTP_RESPONSE: a lattice.http_get() or http_post()
 *   answered (needs the `network` capability)
 * @LATTICE_PLUGIN_HOOK_FILE_RESULT: a lattice.file_*() call finished
 *   (needs the `files` capability)
 * @LATTICE_PLUGIN_HOOK_WIDGET: one of the plugin's widgets is drawn (needs
 *   `widgets`); the hook returns the widget's data as JSON, or nothing and
 *   calls lattice.widget_update() later
 * @LATTICE_PLUGIN_HOOK_WIDGET_ACTION: the user activated a plugin action
 *   in one of the plugin's widgets (needs `widgets`)
 * @LATTICE_PLUGIN_HOOK_MEDIA_MORE: the user asked one of the plugin's
 *   pickers for more of a group (needs `media` or `choices`); `ev.name` the
 *   picker, `ev.args` the group, `ev.body` the group's next-page token
 * @LATTICE_PLUGIN_HOOK_CHOICE: the user picked an action on a card in one
 *   of the plugin's pickers (needs `choices`); `ev.name` the picker,
 *   `ev.args` the card's token, `ev.body` the action's name (Since: 0.76.0)
 *
 * The typed hooks a plugin can declare in its manifest.  Each is a
 * function `on_<name>(event)` in the plugin.  New values are only ever
 * appended.
 */
typedef enum
{
	LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED,
	LATTICE_PLUGIN_HOOK_BEFORE_SEND,
	LATTICE_PLUGIN_HOOK_COMMAND,
	LATTICE_PLUGIN_HOOK_ROOM_OPENED,
	LATTICE_PLUGIN_HOOK_TIMER,
	LATTICE_PLUGIN_HOOK_HTTP_RESPONSE,
	LATTICE_PLUGIN_HOOK_FILE_RESULT,
	LATTICE_PLUGIN_HOOK_WIDGET,
	LATTICE_PLUGIN_HOOK_WIDGET_ACTION,
	LATTICE_PLUGIN_HOOK_MEDIA_MORE,
	LATTICE_PLUGIN_HOOK_CHOICE
} LatticePluginHook;

/* the last hook, for loops over all of them */
#define LATTICE_PLUGIN_HOOK_LAST LATTICE_PLUGIN_HOOK_CHOICE

GType
lattice_plugin_hook_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PLUGIN_HOOK (lattice_plugin_hook_get_type ())

const gchar *
lattice_plugin_hook_to_string(
	LatticePluginHook hook
);

gboolean
lattice_plugin_hook_from_string(
	const gchar       *name,
	LatticePluginHook *hook
);

const gchar *
lattice_plugin_hook_get_function(
	LatticePluginHook hook
);

gboolean
lattice_plugin_capability_is_known(
	const gchar *capability
);

#define LATTICE_TYPE_PLUGIN (lattice_plugin_get_type ())

G_DECLARE_FINAL_TYPE(LatticePlugin, lattice_plugin, LATTICE, PLUGIN, GObject)

LatticePlugin *
lattice_plugin_new_from_dir(
	const gchar  *dir,
	GError      **error
);

gboolean
lattice_plugin_validate_id(
	const gchar  *id,
	GError      **error
);

const gchar *
lattice_plugin_get_id(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_name(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_version(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_description(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_runtime(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_dir(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_entry_path(
	LatticePlugin *self
);

LatticePluginState
lattice_plugin_get_state(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_state_reason(
	LatticePlugin *self
);

gchar **
lattice_plugin_get_requested_capabilities(
	LatticePlugin *self
);

gchar **
lattice_plugin_get_granted_capabilities(
	LatticePlugin *self
);

gboolean
lattice_plugin_has_capability(
	LatticePlugin *self,
	const gchar   *capability
);

gchar **
lattice_plugin_get_capability_scope(
	LatticePlugin *self,
	const gchar   *capability
);

gchar *
lattice_plugin_get_capability_digest(
	LatticePlugin *self,
	const gchar   *capability
);

gchar **
lattice_plugin_get_setting_keys(
	LatticePlugin *self
);

gboolean
lattice_plugin_has_setting(
	LatticePlugin *self,
	const gchar   *key
);

LatticePluginSettingType
lattice_plugin_get_setting_type(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_get_setting_label(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_get_setting_description(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_get_setting_placeholder(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_get_setting_default(
	LatticePlugin *self,
	const gchar   *key
);

gchar **
lattice_plugin_get_setting_choices(
	LatticePlugin *self,
	const gchar   *key
);

gboolean
lattice_plugin_get_setting_is_origin(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_get_setting(
	LatticePlugin *self,
	const gchar   *key
);

gboolean
lattice_plugin_check_setting(
	LatticePlugin  *self,
	const gchar    *key,
	const gchar    *value,
	gchar         **normalized,
	GError        **error
);

gboolean
lattice_plugin_has_hook(
	LatticePlugin     *self,
	LatticePluginHook  hook
);

gchar **
lattice_plugin_get_commands(
	LatticePlugin *self
);

const gchar *
lattice_plugin_get_suite(
	LatticePlugin *self
);

gboolean
lattice_plugin_get_setting_shared(
	LatticePlugin *self,
	const gchar   *key
);

GPtrArray *
lattice_plugin_get_widget_types(
	LatticePlugin *self
);

const gchar *
lattice_plugin_widget_type_to_widget_id(
	LatticePlugin *self,
	const gchar   *type_id
);

G_END_DECLS

#endif /* LATTICE_PLUGIN_H */
