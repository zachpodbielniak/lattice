/* lattice-notification-settings.c - an account's push rules as notification settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The settings a user expects from a notification page (mentions, direct
 * chats, group messages, invitations, calls, keywords, and one level per
 * room) are push rules on the homeserver (docs/accounts/index.org,
 * "Notification settings").  This object reads them from matrix-glib's
 * MatrixPushRules and edits them with matrix-glib's editing API; it never
 * speaks HTTP itself.
 *
 * Every edit is a short sequence of requests.  The local rule set changes
 * only when the server's m.push_rules comes back through sync, so the
 * getters always show the server's state; ::changed fires whenever it
 * moves (also when another client edits the rules).
 *
 * Account-wide switches set the *actions* of the server-default rules,
 * as Element and FluffyChat do: disabling the direct-chat underride would
 * only let the next underride (group messages) notify instead, whereas
 * empty actions make the rule match and stay silent.  The mention rules
 * are the other way round: they come first, so a silent one would hide a
 * message that notifies as any message of its chat does.  Mentions off
 * disables them (as Element does, and as the keywords are) and leaves the
 * message to the rules after them.  Turning a switch on also re-enables a
 * disabled rule.
 *
 * A local instance (lattice_notification_settings_new_local(), used by
 * the offline demo) keeps the same state in memory and changes at once.
 */

#include "lattice.h"
#include "ipc/lattice-remote-private.h"
#include "account/lattice-notification-settings-private.h"

#include <string.h>

/* ── enums ───────────────────────────────────────────────────────────── */

GType
lattice_notification_toggle_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, "LATTICE_NOTIFICATION_TOGGLE_MENTIONS", "mentions" },
		{ LATTICE_NOTIFICATION_TOGGLE_DIRECT, "LATTICE_NOTIFICATION_TOGGLE_DIRECT", "direct" },
		{ LATTICE_NOTIFICATION_TOGGLE_GROUP, "LATTICE_NOTIFICATION_TOGGLE_GROUP", "group" },
		{ LATTICE_NOTIFICATION_TOGGLE_INVITES, "LATTICE_NOTIFICATION_TOGGLE_INVITES", "invites" },
		{ LATTICE_NOTIFICATION_TOGGLE_CALLS, "LATTICE_NOTIFICATION_TOGGLE_CALLS", "calls" },
		{ LATTICE_NOTIFICATION_TOGGLE_KEYWORDS, "LATTICE_NOTIFICATION_TOGGLE_KEYWORDS", "keywords" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id,
		                  g_enum_register_static(g_intern_static_string("LatticeNotificationToggle"), values));
	return type_id;
}

GType
lattice_room_notification_level_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_ROOM_NOTIFICATION_DEFAULT, "LATTICE_ROOM_NOTIFICATION_DEFAULT", "default" },
		{ LATTICE_ROOM_NOTIFICATION_ALL, "LATTICE_ROOM_NOTIFICATION_ALL", "all" },
		{ LATTICE_ROOM_NOTIFICATION_MENTIONS, "LATTICE_ROOM_NOTIFICATION_MENTIONS", "mentions" },
		{ LATTICE_ROOM_NOTIFICATION_MUTE, "LATTICE_ROOM_NOTIFICATION_MUTE", "mute" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id,
		                  g_enum_register_static(g_intern_static_string("LatticeRoomNotificationLevel"), values));
	return type_id;
}

/**
 * lattice_notification_toggle_get_label:
 * @toggle: a #LatticeNotificationToggle
 *
 * Returns: (transfer none): the switch's title, for settings pages
 */
const gchar *
lattice_notification_toggle_get_label(
	LatticeNotificationToggle toggle
){
	switch (toggle)
	{
	case LATTICE_NOTIFICATION_TOGGLE_MENTIONS:
		return "Mentions";
	case LATTICE_NOTIFICATION_TOGGLE_DIRECT:
		return "Direct messages";
	case LATTICE_NOTIFICATION_TOGGLE_GROUP:
		return "Group messages";
	case LATTICE_NOTIFICATION_TOGGLE_INVITES:
		return "Invitations";
	case LATTICE_NOTIFICATION_TOGGLE_CALLS:
		return "Calls";
	case LATTICE_NOTIFICATION_TOGGLE_KEYWORDS:
		return "Keywords";
	default:
		return "";
	}
}

/**
 * lattice_notification_toggle_get_description:
 * @toggle: a #LatticeNotificationToggle
 *
 * Returns: (transfer none): one line explaining the switch
 */
const gchar *
lattice_notification_toggle_get_description(
	LatticeNotificationToggle toggle
){
	switch (toggle)
	{
	case LATTICE_NOTIFICATION_TOGGLE_MENTIONS:
		return "Your name, your user name, explicit mentions and @room";
	case LATTICE_NOTIFICATION_TOGGLE_DIRECT:
		return "Every message in a direct chat, encrypted or not";
	case LATTICE_NOTIFICATION_TOGGLE_GROUP:
		return "Every message in group rooms, encrypted or not";
	case LATTICE_NOTIFICATION_TOGGLE_INVITES:
		return "When someone invites you to a room";
	case LATTICE_NOTIFICATION_TOGGLE_CALLS:
		return "When someone calls you";
	case LATTICE_NOTIFICATION_TOGGLE_KEYWORDS:
		return "Messages containing one of your keywords";
	default:
		return "";
	}
}

/**
 * lattice_room_notification_level_get_label:
 * @level: a #LatticeRoomNotificationLevel
 *
 * Returns: (transfer none): the level's name, for menus
 */
const gchar *
lattice_room_notification_level_get_label(
	LatticeRoomNotificationLevel level
){
	switch (level)
	{
	case LATTICE_ROOM_NOTIFICATION_DEFAULT:
		return "Default";
	case LATTICE_ROOM_NOTIFICATION_ALL:
		return "All messages";
	case LATTICE_ROOM_NOTIFICATION_MENTIONS:
		return "Mentions and keywords";
	case LATTICE_ROOM_NOTIFICATION_MUTE:
		return "Mute";
	default:
		return "";
	}
}

/**
 * lattice_room_notification_level_to_string:
 * @level: a #LatticeRoomNotificationLevel
 *
 * Returns: (transfer none): `default`, `all`, `mentions` or `mute`
 */
const gchar *
lattice_room_notification_level_to_string(
	LatticeRoomNotificationLevel level
){
	switch (level)
	{
	case LATTICE_ROOM_NOTIFICATION_ALL:
		return "all";
	case LATTICE_ROOM_NOTIFICATION_MENTIONS:
		return "mentions";
	case LATTICE_ROOM_NOTIFICATION_MUTE:
		return "mute";
	case LATTICE_ROOM_NOTIFICATION_DEFAULT:
	default:
		return "default";
	}
}

/**
 * lattice_room_notification_level_from_string:
 * @text: what the user typed (`/notify` argument): `default`, `all`,
 *   `mentions` (or `keywords`), `mute` (or `off`), any case, surrounding
 *   spaces ignored
 * @level: (out): the level
 * @error: return location for a #GError
 *
 * Returns: %TRUE when @text names a level; otherwise
 *   %LATTICE_ERROR_INVALID
 */
gboolean
lattice_room_notification_level_from_string(
	const gchar                   *text,
	LatticeRoomNotificationLevel  *level,
	GError                       **error
){
	g_autofree gchar *copy = NULL;
	g_autofree gchar *word = NULL;

	g_return_val_if_fail(level != NULL, FALSE);
	if (text == NULL || !g_utf8_validate(text, -1, NULL) || strlen(text) > 32)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "expected all, mentions, mute or default");
		return FALSE;
	}
	copy = g_strstrip(g_strdup(text));
	word = g_ascii_strdown(copy, -1);
	if (g_strcmp0(word, "all") == 0)
		*level = LATTICE_ROOM_NOTIFICATION_ALL;
	else if (g_strcmp0(word, "mentions") == 0 || g_strcmp0(word, "keywords") == 0)
		*level = LATTICE_ROOM_NOTIFICATION_MENTIONS;
	else if (g_strcmp0(word, "mute") == 0 || g_strcmp0(word, "off") == 0)
		*level = LATTICE_ROOM_NOTIFICATION_MUTE;
	else if (g_strcmp0(word, "default") == 0)
		*level = LATTICE_ROOM_NOTIFICATION_DEFAULT;
	else
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "expected all, mentions, mute or default");
		return FALSE;
	}
	return TRUE;
}

/* ── the rules behind each switch ────────────────────────────────────── */

typedef struct
{
	LatticeNotificationToggle  toggle;
	MatrixPushRuleKind         kind;
	const gchar               *rule_id;
	const gchar               *sound;      /* the sound tweak when on, or NULL */
	gboolean                   highlight;  /* the highlight tweak when on */
} RuleSpec;

static const RuleSpec rule_specs[] = {
	{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, MATRIX_PUSH_RULE_KIND_OVERRIDE, ".m.rule.is_user_mention", "default", TRUE },
	{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, MATRIX_PUSH_RULE_KIND_OVERRIDE, ".m.rule.contains_display_name", "default",
	  TRUE },
	{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, MATRIX_PUSH_RULE_KIND_CONTENT, ".m.rule.contains_user_name", "default", TRUE },
	{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, MATRIX_PUSH_RULE_KIND_OVERRIDE, ".m.rule.is_room_mention", NULL, TRUE },
	{ LATTICE_NOTIFICATION_TOGGLE_MENTIONS, MATRIX_PUSH_RULE_KIND_OVERRIDE, ".m.rule.roomnotif", NULL, TRUE },
	{ LATTICE_NOTIFICATION_TOGGLE_DIRECT, MATRIX_PUSH_RULE_KIND_UNDERRIDE, ".m.rule.room_one_to_one", "default", FALSE },
	{ LATTICE_NOTIFICATION_TOGGLE_DIRECT, MATRIX_PUSH_RULE_KIND_UNDERRIDE, ".m.rule.encrypted_room_one_to_one", "default",
	  FALSE },
	{ LATTICE_NOTIFICATION_TOGGLE_GROUP, MATRIX_PUSH_RULE_KIND_UNDERRIDE, ".m.rule.message", NULL, FALSE },
	{ LATTICE_NOTIFICATION_TOGGLE_GROUP, MATRIX_PUSH_RULE_KIND_UNDERRIDE, ".m.rule.encrypted", NULL, FALSE },
	{ LATTICE_NOTIFICATION_TOGGLE_INVITES, MATRIX_PUSH_RULE_KIND_OVERRIDE, ".m.rule.invite_for_me", "default", FALSE },
	{ LATTICE_NOTIFICATION_TOGGLE_CALLS, MATRIX_PUSH_RULE_KIND_UNDERRIDE, ".m.rule.call", "ring", FALSE },
};

/* The actions a notifying rule gets: notify, then its tweaks. */
static JsonArray *
notify_actions(
	const gchar *sound,
	gboolean     highlight
){
	JsonArray *actions;

	actions = json_array_new();
	json_array_add_string_element(actions, "notify");
	if (sound != NULL)
	{
		JsonObject *tweak = json_object_new();

		json_object_set_string_member(tweak, "set_tweak", "sound");
		json_object_set_string_member(tweak, "value", sound);
		json_array_add_object_element(actions, tweak);
	}
	if (highlight)
	{
		JsonObject *tweak = json_object_new();

		json_object_set_string_member(tweak, "set_tweak", "highlight");
		json_array_add_object_element(actions, tweak);
	}
	return actions;
}

/* ── one request of an edit ──────────────────────────────────────────── */

typedef enum
{
	STEP_ACTIONS,
	STEP_ENABLED,
	STEP_ADD_RULE,
	STEP_DELETE_RULE,
	STEP_MUTE,
	STEP_ADD_KEYWORD,
	STEP_REMOVE_KEYWORD
} StepType;

typedef struct
{
	StepType            type;
	MatrixPushRuleKind  kind;
	gchar              *id;          /* rule id, room id or keyword */
	JsonArray          *actions;     /* STEP_ACTIONS, STEP_ADD_RULE */
	gboolean            flag;        /* STEP_ENABLED, STEP_MUTE */
	gboolean            tolerate;    /* a failure does not stop the edit */
} Step;

static void
step_free(
	gpointer data
){
	Step *step;

	step = data;
	g_free(step->id);
	if (step->actions != NULL)
		json_array_unref(step->actions);
	g_free(step);
}

static Step *
step_new(
	StepType            type,
	MatrixPushRuleKind  kind,
	const gchar        *id,
	JsonArray          *actions,
	gboolean            flag
){
	Step *step;

	step = g_new0(Step, 1);
	step->type = type;
	step->kind = kind;
	step->id = g_strdup(id);
	step->actions = actions;
	step->flag = flag;
	return step;
}

typedef struct
{
	GPtrArray *steps;
	guint      next;
} Edit;

static void
edit_free(
	gpointer data
){
	Edit *edit;

	edit = data;
	g_ptr_array_unref(edit->steps);
	g_free(edit);
}

/* ── the object ──────────────────────────────────────────────────────── */

/**
 * LatticeNotificationSettings:
 *
 * One account's notification settings, kept as push rules on the
 * homeserver (or, for the offline demo, in memory).
 */
struct _LatticeNotificationSettings
{
	GObject          parent_instance;

	MatrixClient    *client;      /* ref, or NULL: local */
	MatrixPushRules *rules;       /* ref, or NULL: local */
	gulong           rules_id;

	/* the local state (demo) */
	gboolean         local;
	gboolean         local_enabled[LATTICE_NOTIFICATION_N_TOGGLES];
	GPtrArray       *local_keywords;
	GHashTable      *local_levels; /* room id -> level */

	/* a client of the daemon: read as the local state, edited there */
	LatticeAccount  *account;      /* weak, or NULL */
	gboolean         server_default;
};

G_DEFINE_FINAL_TYPE(LatticeNotificationSettings, lattice_notification_settings, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_notification_settings_dispose(
	GObject *object
){
	lattice_notification_settings_unbind_internal(LATTICE_NOTIFICATION_SETTINGS(object));
	G_OBJECT_CLASS(lattice_notification_settings_parent_class)->dispose(object);
}

static void
lattice_notification_settings_finalize(
	GObject *object
){
	LatticeNotificationSettings *self;

	self = LATTICE_NOTIFICATION_SETTINGS(object);
	g_clear_weak_pointer(&self->account);
	g_ptr_array_unref(self->local_keywords);
	g_hash_table_unref(self->local_levels);
	G_OBJECT_CLASS(lattice_notification_settings_parent_class)->finalize(object);
}

static void
lattice_notification_settings_class_init(
	LatticeNotificationSettingsClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_notification_settings_dispose;
	object_class->finalize = lattice_notification_settings_finalize;

	/**
	 * LatticeNotificationSettings::changed:
	 * @self: the settings
	 *
	 * The push rules changed (the server confirmed an edit, another client
	 * edited them, or the first m.push_rules arrived): read the switches,
	 * keywords and room levels again.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_notification_settings_init(
	LatticeNotificationSettings *self
){
	guint i;

	for (i = 0; i < LATTICE_NOTIFICATION_N_TOGGLES; i++)
		self->local_enabled[i] = TRUE;
	self->local_keywords = g_ptr_array_new_with_free_func(g_free);
	self->local_levels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

static void
on_rules_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	g_signal_emit(user_data, signals[SIGNAL_CHANGED], 0);
}

/*
 * lattice_notification_settings_new_internal:
 * @client: the account's signed-in client
 *
 * Settings over @client's push rules, following them as sync changes them.
 */
LatticeNotificationSettings *
lattice_notification_settings_new_internal(
	MatrixClient *client
){
	LatticeNotificationSettings *self;

	self = g_object_new(LATTICE_TYPE_NOTIFICATION_SETTINGS, NULL);
	self->client = g_object_ref(client);
	self->rules = g_object_ref(matrix_client_get_push_rules(client));
	self->rules_id = g_signal_connect(self->rules, "items-changed", G_CALLBACK(on_rules_changed), self);
	return self;
}

/*
 * lattice_notification_settings_unbind_internal:
 *
 * The account signed out: forget the client (edits then fail with
 * LATTICE_ERROR_FAILED, getters show the defaults).
 */
void
lattice_notification_settings_unbind_internal(
	LatticeNotificationSettings *self
){
	if (self->rules != NULL)
		g_clear_signal_handler(&self->rules_id, self->rules);
	g_clear_object(&self->rules);
	g_clear_object(&self->client);
}

/**
 * lattice_notification_settings_new_local:
 *
 * Settings kept in memory only, with every switch on: what the offline
 * demo uses, and what tools without a homeserver may use.  Edits apply at
 * once.
 *
 * Returns: (transfer full): new settings
 */
LatticeNotificationSettings *
lattice_notification_settings_new_local(void)
{
	LatticeNotificationSettings *self;

	self = g_object_new(LATTICE_TYPE_NOTIFICATION_SETTINGS, NULL);
	self->local = TRUE;
	return self;
}

/* ── a client of the daemon ──────────────────────────────────────────── */

LatticeNotificationSettings *
lattice_notification_settings_new_remote_internal(
	LatticeAccount *account
){
	LatticeNotificationSettings *self = lattice_notification_settings_new_local();

	g_set_weak_pointer(&self->account, account);
	/* until the daemon said what there is */
	self->server_default = TRUE;
	return self;
}

JsonObject *
lattice_notification_settings_to_json_internal(
	LatticeNotificationSettings *self,
	LatticeRoomListModel        *rooms
){
	JsonObject *object = json_object_new();
	JsonObject *levels = json_object_new();
	JsonArray *enabled = json_array_new();
	g_auto(GStrv) keywords = lattice_notification_settings_get_keywords(self);
	g_autoptr(GListModel) list = lattice_room_list_model_list_rooms(rooms);
	GEnumClass *toggles = g_type_class_ref(LATTICE_TYPE_NOTIFICATION_TOGGLE);
	guint i;

	for (i = 0; i < toggles->n_values; i++)
		if (lattice_notification_settings_get_enabled(self, (LatticeNotificationToggle)toggles->values[i].value))
			json_array_add_string_element(enabled, toggles->values[i].value_nick);
	g_type_class_unref(toggles);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(list, i);
		const gchar *room_id = lattice_room_list_item_get_room_id(item);
		LatticeRoomNotificationLevel level = lattice_notification_settings_get_room_level(self, room_id);

		if (level != LATTICE_ROOM_NOTIFICATION_DEFAULT)
			json_object_set_string_member(levels, room_id, lattice_room_notification_level_to_string(level));
	}
	json_object_set_array_member(object, "enabled", enabled);
	json_object_set_object_member(object, "rooms", levels);
	lattice_ipc_set_strv(object, "keywords", (const gchar * const *)keywords);
	json_object_set_boolean_member(object, "server_default", lattice_notification_settings_get_server_default(self));
	return object;
}

void
lattice_notification_settings_apply_json_internal(
	LatticeNotificationSettings *self,
	JsonObject                  *object
){
	g_auto(GStrv) enabled = lattice_ipc_get_strv(object, "enabled");
	g_auto(GStrv) keywords = lattice_ipc_get_strv(object, "keywords");
	JsonObject *levels = lattice_ipc_get_object(object, "rooms");
	GEnumClass *toggles = g_type_class_ref(LATTICE_TYPE_NOTIFICATION_TOGGLE);
	guint i;

	for (i = 0; i < toggles->n_values; i++)
		if (toggles->values[i].value < LATTICE_NOTIFICATION_N_TOGGLES)
			self->local_enabled[toggles->values[i].value] =
				enabled != NULL && g_strv_contains((const gchar * const *)enabled, toggles->values[i].value_nick);
	g_type_class_unref(toggles);
	g_ptr_array_set_size(self->local_keywords, 0);
	for (i = 0; keywords != NULL && keywords[i] != NULL; i++)
		g_ptr_array_add(self->local_keywords, g_strdup(keywords[i]));
	g_hash_table_remove_all(self->local_levels);
	if (levels != NULL)
	{
		GList *members = json_object_get_members(levels);
		GList *l;

		for (l = members; l != NULL; l = l->next)
		{
			LatticeRoomNotificationLevel level;

			if (lattice_room_notification_level_from_string(lattice_ipc_get_string(levels, l->data), &level, NULL))
				g_hash_table_replace(self->local_levels, g_strdup(l->data), GUINT_TO_POINTER(level));
		}
		g_list_free(members);
	}
	self->server_default = lattice_ipc_get_bool(object, "server_default");
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* ── reading ─────────────────────────────────────────────────────────── */

/* Whether a rule exists, is enabled and notifies. */
static gboolean
rule_notifies(
	LatticeNotificationSettings *self,
	MatrixPushRuleKind           kind,
	const gchar                 *rule_id,
	gboolean                    *found
){
	MatrixPushRule *rule;

	rule = matrix_push_rules_lookup(self->rules, kind, rule_id);
	if (found != NULL)
		*found = (rule != NULL);
	return rule != NULL && matrix_push_rule_is_enabled(rule) && matrix_push_rule_get_notify(rule);
}

/**
 * lattice_notification_settings_get_enabled:
 * @self: a #LatticeNotificationSettings
 * @toggle: which switch
 *
 * Whether the switch is on: its first server-default rule (or, for
 * keywords, any keyword rule) is enabled and notifies.  With no keywords
 * the keyword switch reads as on (there is nothing to silence).
 *
 * Returns: the switch's state as the server has it
 */
gboolean
lattice_notification_settings_get_enabled(
	LatticeNotificationSettings *self,
	LatticeNotificationToggle    toggle
){
	guint i;

	g_return_val_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self), FALSE);
	if ((guint)toggle >= LATTICE_NOTIFICATION_N_TOGGLES)
		return FALSE;
	if (self->local)
		return self->local_enabled[toggle];
	if (self->rules == NULL)
		return FALSE;
	if (toggle == LATTICE_NOTIFICATION_TOGGLE_KEYWORDS)
	{
		g_auto(GStrv) keywords = matrix_push_rules_get_keywords(self->rules);

		if (keywords == NULL || keywords[0] == NULL)
			return TRUE;
		for (i = 0; keywords[i] != NULL; i++)
			if (rule_notifies(self, MATRIX_PUSH_RULE_KIND_CONTENT, keywords[i], NULL))
				return TRUE;
		return FALSE;
	}
	for (i = 0; i < G_N_ELEMENTS(rule_specs); i++)
	{
		gboolean found;
		gboolean on;

		if (rule_specs[i].toggle != toggle)
			continue;
		on = rule_notifies(self, rule_specs[i].kind, rule_specs[i].rule_id, &found);
		if (found)
			return on;
	}
	return FALSE;
}

/**
 * lattice_notification_settings_get_keywords:
 * @self: a #LatticeNotificationSettings
 *
 * Returns: (transfer full) (array zero-terminated=1): the user's keywords
 *   (non-default content rules)
 */
gchar **
lattice_notification_settings_get_keywords(
	LatticeNotificationSettings *self
){
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self), NULL);
	if (!self->local)
	{
		gchar **keywords = (self->rules != NULL) ? matrix_push_rules_get_keywords(self->rules) : NULL;

		return (keywords != NULL) ? keywords : g_new0(gchar *, 1);
	}
	out = g_ptr_array_new();
	for (i = 0; i < self->local_keywords->len; i++)
		g_ptr_array_add(out, g_strdup(self->local_keywords->pdata[i]));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * lattice_notification_settings_get_room_level:
 * @self: a #LatticeNotificationSettings
 * @room_id: a room id
 *
 * Returns: the room's level: %LATTICE_ROOM_NOTIFICATION_MUTE for an
 *   enabled silent override rule, %LATTICE_ROOM_NOTIFICATION_ALL or
 *   %LATTICE_ROOM_NOTIFICATION_MENTIONS for an enabled room rule that does
 *   or does not notify, %LATTICE_ROOM_NOTIFICATION_DEFAULT otherwise
 */
LatticeRoomNotificationLevel
lattice_notification_settings_get_room_level(
	LatticeNotificationSettings *self,
	const gchar                 *room_id
){
	MatrixPushRule *rule;

	g_return_val_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self), LATTICE_ROOM_NOTIFICATION_DEFAULT);
	if (room_id == NULL)
		return LATTICE_ROOM_NOTIFICATION_DEFAULT;
	if (self->local)
		return (LatticeRoomNotificationLevel)GPOINTER_TO_UINT(g_hash_table_lookup(self->local_levels, room_id));
	if (self->rules == NULL)
		return LATTICE_ROOM_NOTIFICATION_DEFAULT;
	/* an enabled silent override named after the room (what
	 * matrix_client_set_room_muted_async() makes); a silent *room* rule is
	 * "mentions and keywords", not a mute */
	rule = matrix_push_rules_lookup(self->rules, MATRIX_PUSH_RULE_KIND_OVERRIDE, room_id);
	if (rule != NULL && matrix_push_rule_is_enabled(rule) && !matrix_push_rule_get_notify(rule))
		return LATTICE_ROOM_NOTIFICATION_MUTE;
	rule = matrix_push_rules_lookup(self->rules, MATRIX_PUSH_RULE_KIND_ROOM, room_id);
	if (rule == NULL || !matrix_push_rule_is_enabled(rule))
		return LATTICE_ROOM_NOTIFICATION_DEFAULT;
	return matrix_push_rule_get_notify(rule) ? LATTICE_ROOM_NOTIFICATION_ALL : LATTICE_ROOM_NOTIFICATION_MENTIONS;
}

/**
 * lattice_notification_settings_get_server_default:
 * @self: a #LatticeNotificationSettings
 *
 * Returns: %TRUE while the server's rules have not arrived yet (the
 *   specification's defaults are shown); always %FALSE for local settings
 */
gboolean
lattice_notification_settings_get_server_default(
	LatticeNotificationSettings *self
){
	g_return_val_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self), FALSE);
	if (self->account != NULL)
		return self->server_default;
	return self->rules != NULL && matrix_push_rules_is_server_default(self->rules);
}

static const gchar *
nick_of_toggle(
	LatticeNotificationToggle toggle
){
	GEnumClass *klass = g_type_class_ref(LATTICE_TYPE_NOTIFICATION_TOGGLE);
	GEnumValue *value = g_enum_get_value(klass, (gint)toggle);
	const gchar *nick = value != NULL ? value->value_nick : NULL;

	/* the class of a static type stays: so does the nick */
	g_type_class_unref(klass);
	return nick;
}

/* ── editing ─────────────────────────────────────────────────────────── */

static void run_next(GTask *task);

static void
on_step_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	Edit *edit;
	Step *step;
	MatrixClient *client;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	task = G_TASK(user_data);
	edit = g_task_get_task_data(task);
	step = edit->steps->pdata[edit->next - 1];
	client = MATRIX_CLIENT(source);
	switch (step->type)
	{
	case STEP_ACTIONS:
		ok = matrix_client_set_push_rule_actions_finish(client, result, &error);
		break;
	case STEP_ENABLED:
		ok = matrix_client_set_push_rule_enabled_finish(client, result, &error);
		break;
	case STEP_ADD_RULE:
		ok = matrix_client_add_push_rule_finish(client, result, &error);
		break;
	case STEP_DELETE_RULE:
		ok = matrix_client_delete_push_rule_finish(client, result, &error);
		break;
	case STEP_MUTE:
		ok = matrix_client_set_room_muted_finish(client, result, &error);
		break;
	case STEP_ADD_KEYWORD:
		ok = matrix_client_add_push_keyword_finish(client, result, &error);
		break;
	case STEP_REMOVE_KEYWORD:
	default:
		ok = matrix_client_remove_push_keyword_finish(client, result, &error);
		break;
	}
	if (!ok && !step->tolerate)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the server refused the change: %s",
		                        error->message);
		g_object_unref(task);
		return;
	}
	run_next(task);
}

/* Sends the edit's next request, or completes it. */
static void
run_next(
	GTask *task
){
	LatticeNotificationSettings *self;
	Edit *edit;
	Step *step;
	GCancellable *cancellable;

	self = g_task_get_source_object(task);
	edit = g_task_get_task_data(task);
	if (edit->next >= edit->steps->len)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the account is signed out");
		g_object_unref(task);
		return;
	}
	step = edit->steps->pdata[edit->next++];
	cancellable = g_task_get_cancellable(task);
	switch (step->type)
	{
	case STEP_ACTIONS:
		matrix_client_set_push_rule_actions_async(self->client, step->kind, step->id, step->actions, cancellable,
		                                          on_step_done, task);
		break;
	case STEP_ENABLED:
		matrix_client_set_push_rule_enabled_async(self->client, step->kind, step->id, step->flag, cancellable,
		                                          on_step_done, task);
		break;
	case STEP_ADD_RULE:
		matrix_client_add_push_rule_async(self->client, step->kind, step->id, NULL, NULL, step->actions, NULL, NULL,
		                                  cancellable, on_step_done, task);
		break;
	case STEP_DELETE_RULE:
		matrix_client_delete_push_rule_async(self->client, step->kind, step->id, cancellable, on_step_done, task);
		break;
	case STEP_MUTE:
		matrix_client_set_room_muted_async(self->client, step->id, step->flag, cancellable, on_step_done, task);
		break;
	case STEP_ADD_KEYWORD:
		matrix_client_add_push_keyword_async(self->client, step->id, cancellable, on_step_done, task);
		break;
	case STEP_REMOVE_KEYWORD:
	default:
		matrix_client_remove_push_keyword_async(self->client, step->id, cancellable, on_step_done, task);
		break;
	}
}

/* A task carrying an empty edit. */
static GTask *
edit_task(
	LatticeNotificationSettings *self,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data,
	gpointer                     tag
){
	GTask *task;
	Edit *edit;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	edit = g_new0(Edit, 1);
	edit->steps = g_ptr_array_new_with_free_func(step_free);
	g_task_set_task_data(task, edit, edit_free);
	return task;
}

static void
fail_task(
	GTask       *task,
	gint         code,
	const gchar *message
){
	g_task_return_new_error(task, LATTICE_ERROR, code, "%s", message);
	g_object_unref(task);
}

/* Local settings changed: complete at once and tell the listeners. */
static void
finish_local(
	LatticeNotificationSettings *self,
	GTask                       *task
){
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
add_step(
	GTask *task,
	Step  *step
){
	Edit *edit;

	edit = g_task_get_task_data(task);
	g_ptr_array_add(edit->steps, step);
}

/**
 * lattice_notification_settings_set_enabled_async: (finish-func finish)
 * @self: a #LatticeNotificationSettings
 * @toggle: which switch
 * @enabled: on or off
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_notification_settings_finish()
 * @user_data: data for @callback
 *
 * Turns a switch on or off: the actions of each of its rules become
 * "notify" with the rule's usual tweaks, or empty (match silently); a
 * disabled rule is enabled again when turned on.  The keyword switch
 * enables or disables every keyword rule.  The new state shows once sync
 * brings the rules back (#LatticeNotificationSettings::changed).
 */
void
lattice_notification_settings_set_enabled_async(
	LatticeNotificationSettings *self,
	LatticeNotificationToggle    toggle,
	gboolean                     enabled,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
){
	GTask *task;
	guint i;

	g_return_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self));
	if (lattice_remote_ask_internal(self->account, self, lattice_notification_settings_set_enabled_async, NULL, NULL, cancellable, callback, user_data,
	                                "notifications.set_enabled",
	                                "toggle", 's', nick_of_toggle(toggle),
	                                "enabled", 'b', enabled, NULL))
		return;
	task = edit_task(self, cancellable, callback, user_data, lattice_notification_settings_set_enabled_async);
	if ((guint)toggle >= LATTICE_NOTIFICATION_N_TOGGLES)
	{
		fail_task(task, LATTICE_ERROR_INVALID, "no such notification setting");
		return;
	}
	if (self->local)
	{
		self->local_enabled[toggle] = enabled;
		finish_local(self, task);
		return;
	}
	if (self->rules == NULL)
	{
		fail_task(task, LATTICE_ERROR_FAILED, "the account is signed out");
		return;
	}
	if (toggle == LATTICE_NOTIFICATION_TOGGLE_KEYWORDS)
	{
		g_auto(GStrv) keywords = matrix_push_rules_get_keywords(self->rules);

		for (i = 0; keywords != NULL && keywords[i] != NULL; i++)
			add_step(task, step_new(STEP_ENABLED, MATRIX_PUSH_RULE_KIND_CONTENT, keywords[i], NULL, enabled));
		run_next(task);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(rule_specs); i++)
	{
		MatrixPushRule *rule;
		const RuleSpec *spec;

		spec = &rule_specs[i];
		if (spec->toggle != toggle)
			continue;
		rule = matrix_push_rules_lookup(self->rules, spec->kind, spec->rule_id);
		if (rule == NULL)
			continue;
		if (!enabled && toggle == LATTICE_NOTIFICATION_TOGGLE_MENTIONS)
		{
			add_step(task, step_new(STEP_ENABLED, spec->kind, spec->rule_id, NULL, FALSE));
			continue;
		}
		add_step(task, step_new(STEP_ACTIONS, spec->kind, spec->rule_id,
		                        enabled ? notify_actions(spec->sound, spec->highlight) : json_array_new(), FALSE));
		if (enabled && !matrix_push_rule_is_enabled(rule))
			add_step(task, step_new(STEP_ENABLED, spec->kind, spec->rule_id, NULL, TRUE));
	}
	run_next(task);
}

/**
 * lattice_notification_settings_check_keyword:
 * @keyword: what the user typed
 * @normalized: (out) (optional) (transfer full): the keyword as it will be
 *   stored (surrounding white space removed)
 * @error: return location for a #GError
 *
 * Validates a keyword before anything is sent: valid UTF-8, not empty,
 * at most %LATTICE_NOTIFICATION_KEYWORD_MAX bytes, no control characters,
 * not starting with `.` (reserved for server-default rule ids), and no
 * glob characters (`*`, `?`), so a keyword always matches itself.
 *
 * Returns: %TRUE when @keyword is usable; otherwise %LATTICE_ERROR_INVALID
 */
gboolean
lattice_notification_settings_check_keyword(
	const gchar  *keyword,
	gchar       **normalized,
	GError      **error
){
	g_autofree gchar *clean = NULL;
	const gchar *p;

	if (keyword == NULL || !g_utf8_validate(keyword, -1, NULL) || strlen(keyword) > 4 * 1024)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a keyword must be valid text");
		return FALSE;
	}
	clean = g_strstrip(g_strdup(keyword));
	if (*clean == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a keyword cannot be empty");
		return FALSE;
	}
	if (strlen(clean) > LATTICE_NOTIFICATION_KEYWORD_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a keyword has at most %d bytes",
		            LATTICE_NOTIFICATION_KEYWORD_MAX);
		return FALSE;
	}
	if (*clean == '.')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a keyword cannot start with a dot");
		return FALSE;
	}
	for (p = clean; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c) || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) ||
		    (c >= 0x2066 && c <= 0x2069))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "a keyword cannot contain control characters");
			return FALSE;
		}
		if (c == '*' || c == '?')
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a keyword cannot contain * or ?");
			return FALSE;
		}
	}
	if (normalized != NULL)
		*normalized = g_steal_pointer(&clean);
	return TRUE;
}

/* Whether @keyword is one of the keywords (exactly). */
static gboolean
has_keyword(
	LatticeNotificationSettings *self,
	const gchar                 *keyword
){
	g_auto(GStrv) keywords = lattice_notification_settings_get_keywords(self);

	return g_strv_contains((const gchar * const *)keywords, keyword);
}

/**
 * lattice_notification_settings_add_keyword_async: (finish-func finish)
 * @self: a #LatticeNotificationSettings
 * @keyword: the keyword (checked with
 *   lattice_notification_settings_check_keyword())
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_notification_settings_finish()
 * @user_data: data for @callback
 *
 * Adds a keyword: a content rule that notifies, highlights and plays the
 * default sound.  An invalid keyword, one already present, or more than
 * %LATTICE_NOTIFICATION_MAX_KEYWORDS fail with %LATTICE_ERROR_INVALID and
 * send nothing.
 */
void
lattice_notification_settings_add_keyword_async(
	LatticeNotificationSettings *self,
	const gchar                 *keyword,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
){
	GTask *task;
	g_autofree gchar *clean = NULL;
	g_auto(GStrv) keywords = NULL;
	GError *error;

	g_return_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self));
	if (lattice_remote_ask_internal(self->account, self, lattice_notification_settings_add_keyword_async, NULL, NULL, cancellable, callback, user_data,
	                                "notifications.add_keyword",
	                                "keyword", 's', keyword, NULL))
		return;
	task = edit_task(self, cancellable, callback, user_data, lattice_notification_settings_add_keyword_async);
	error = NULL;
	if (!lattice_notification_settings_check_keyword(keyword, &clean, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	keywords = lattice_notification_settings_get_keywords(self);
	if (g_strv_contains((const gchar * const *)keywords, clean))
	{
		fail_task(task, LATTICE_ERROR_INVALID, "that keyword is already set");
		return;
	}
	if (g_strv_length(keywords) >= LATTICE_NOTIFICATION_MAX_KEYWORDS)
	{
		fail_task(task, LATTICE_ERROR_INVALID, "too many keywords");
		return;
	}
	if (self->local)
	{
		g_ptr_array_add(self->local_keywords, g_steal_pointer(&clean));
		finish_local(self, task);
		return;
	}
	add_step(task, step_new(STEP_ADD_KEYWORD, MATRIX_PUSH_RULE_KIND_CONTENT, clean, NULL, FALSE));
	run_next(task);
}

/**
 * lattice_notification_settings_remove_keyword_async: (finish-func finish)
 * @self: a #LatticeNotificationSettings
 * @keyword: one of lattice_notification_settings_get_keywords()
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_notification_settings_finish()
 * @user_data: data for @callback
 *
 * Removes a keyword (deletes its content rule).  A keyword that is not
 * set fails with %LATTICE_ERROR_NOT_FOUND and sends nothing.
 */
void
lattice_notification_settings_remove_keyword_async(
	LatticeNotificationSettings *self,
	const gchar                 *keyword,
	GCancellable                *cancellable,
	GAsyncReadyCallback          callback,
	gpointer                     user_data
){
	GTask *task;
	guint index;

	g_return_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self));
	if (lattice_remote_ask_internal(self->account, self, lattice_notification_settings_remove_keyword_async, NULL, NULL, cancellable, callback, user_data,
	                                "notifications.remove_keyword",
	                                "keyword", 's', keyword, NULL))
		return;
	task = edit_task(self, cancellable, callback, user_data, lattice_notification_settings_remove_keyword_async);
	if (keyword == NULL || !has_keyword(self, keyword))
	{
		fail_task(task, LATTICE_ERROR_NOT_FOUND, "no such keyword");
		return;
	}
	if (self->local)
	{
		if (g_ptr_array_find_with_equal_func(self->local_keywords, keyword, g_str_equal, &index))
			g_ptr_array_remove_index(self->local_keywords, index);
		finish_local(self, task);
		return;
	}
	add_step(task, step_new(STEP_REMOVE_KEYWORD, MATRIX_PUSH_RULE_KIND_CONTENT, keyword, NULL, FALSE));
	run_next(task);
}

/* A plausible room id: `!`, printable ASCII, bounded. */
static gboolean
valid_room_id(
	const gchar *room_id
){
	const gchar *p;

	if (room_id == NULL || room_id[0] != '!' || strlen(room_id) > 255 || strchr(room_id, ':') == NULL)
		return FALSE;
	for (p = room_id; *p != '\0'; p++)
		if ((guchar)*p <= 0x20 || (guchar)*p >= 0x7f)
			return FALSE;
	return TRUE;
}

/**
 * lattice_notification_settings_set_room_level_async: (finish-func finish)
 * @self: a #LatticeNotificationSettings
 * @room_id: a room id
 * @level: the new level
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_notification_settings_finish()
 * @user_data: data for @callback
 *
 * Sets a room's level: unmutes when leaving %LATTICE_ROOM_NOTIFICATION_MUTE,
 * then puts a room rule that notifies with sound
 * (%LATTICE_ROOM_NOTIFICATION_ALL) or has no actions
 * (%LATTICE_ROOM_NOTIFICATION_MENTIONS: mentions and keywords still
 * notify, since their override and content rules come first), mutes with
 * an override rule (%LATTICE_ROOM_NOTIFICATION_MUTE: mentions included),
 * or removes the room rule (%LATTICE_ROOM_NOTIFICATION_DEFAULT).  An
 * invalid room id fails with %LATTICE_ERROR_INVALID and sends nothing.
 */
void
lattice_notification_settings_set_room_level_async(
	LatticeNotificationSettings  *self,
	const gchar                  *room_id,
	LatticeRoomNotificationLevel  level,
	GCancellable                 *cancellable,
	GAsyncReadyCallback           callback,
	gpointer                      user_data
){
	GTask *task;
	LatticeRoomNotificationLevel current;
	gboolean has_room_rule;

	g_return_if_fail(LATTICE_IS_NOTIFICATION_SETTINGS(self));
	if (lattice_remote_ask_internal(self->account, self, lattice_notification_settings_set_room_level_async, NULL, NULL, cancellable, callback, user_data,
	                                "notifications.set_room_level",
	                                "room", 's', room_id,
	                                "level", 's', lattice_room_notification_level_to_string(level), NULL))
		return;
	task = edit_task(self, cancellable, callback, user_data, lattice_notification_settings_set_room_level_async);
	if (!valid_room_id(room_id) || (guint)level > LATTICE_ROOM_NOTIFICATION_MUTE)
	{
		fail_task(task, LATTICE_ERROR_INVALID, "invalid room or level");
		return;
	}
	if (self->local)
	{
		if (level == LATTICE_ROOM_NOTIFICATION_DEFAULT)
			g_hash_table_remove(self->local_levels, room_id);
		else
			g_hash_table_replace(self->local_levels, g_strdup(room_id), GUINT_TO_POINTER(level));
		finish_local(self, task);
		return;
	}
	current = lattice_notification_settings_get_room_level(self, room_id);
	has_room_rule = self->rules != NULL &&
	                matrix_push_rules_lookup(self->rules, MATRIX_PUSH_RULE_KIND_ROOM, room_id) != NULL;

	/* leave the mute first: the override rule would hide everything else */
	if (current == LATTICE_ROOM_NOTIFICATION_MUTE && level != LATTICE_ROOM_NOTIFICATION_MUTE)
		add_step(task, step_new(STEP_MUTE, MATRIX_PUSH_RULE_KIND_OVERRIDE, room_id, NULL, FALSE));
	switch (level)
	{
	case LATTICE_ROOM_NOTIFICATION_ALL:
		add_step(task, step_new(STEP_ADD_RULE, MATRIX_PUSH_RULE_KIND_ROOM, room_id,
		                        notify_actions("default", FALSE), FALSE));
		break;
	case LATTICE_ROOM_NOTIFICATION_MENTIONS:
		add_step(task, step_new(STEP_ADD_RULE, MATRIX_PUSH_RULE_KIND_ROOM, room_id, json_array_new(), FALSE));
		break;
	case LATTICE_ROOM_NOTIFICATION_MUTE:
		if (current != LATTICE_ROOM_NOTIFICATION_MUTE)
			add_step(task, step_new(STEP_MUTE, MATRIX_PUSH_RULE_KIND_OVERRIDE, room_id, NULL, TRUE));
		break;
	case LATTICE_ROOM_NOTIFICATION_DEFAULT:
	default:
		if (has_room_rule)
		{
			Step *step = step_new(STEP_DELETE_RULE, MATRIX_PUSH_RULE_KIND_ROOM, room_id, NULL, FALSE);

			/* already gone on the server is fine */
			step->tolerate = TRUE;
			add_step(task, step);
		}
		break;
	}
	run_next(task);
}

/**
 * lattice_notification_settings_finish:
 * @self: a #LatticeNotificationSettings
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes any of the editing calls.
 *
 * Returns: %TRUE when every request of the edit was accepted
 */
gboolean
lattice_notification_settings_finish(
	LatticeNotificationSettings  *self,
	GAsyncResult                 *result,
	GError                      **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}
