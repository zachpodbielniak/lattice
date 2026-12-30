/* lattice-room-list-item.c - one room of the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"
#include "model/lattice-room-list-item-private.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

#define NAME_MAX_CHARS    (256)
#define PREVIEW_MAX_CHARS (200)
#define TOPIC_MAX_CHARS   (1024)

/* ── LatticeRoomFlags ────────────────────────────────────────────────── */

static const GFlagsValue flag_values[] = {
	{ LATTICE_ROOM_FLAGS_NONE, "LATTICE_ROOM_FLAGS_NONE", "none" },
	{ LATTICE_ROOM_FLAGS_DM, "LATTICE_ROOM_FLAGS_DM", "dm" },
	{ LATTICE_ROOM_FLAGS_FAVOURITE, "LATTICE_ROOM_FLAGS_FAVOURITE", "favourite" },
	{ LATTICE_ROOM_FLAGS_LOW_PRIORITY, "LATTICE_ROOM_FLAGS_LOW_PRIORITY", "low-priority" },
	{ LATTICE_ROOM_FLAGS_INVITE, "LATTICE_ROOM_FLAGS_INVITE", "invite" },
	{ LATTICE_ROOM_FLAGS_ENCRYPTED, "LATTICE_ROOM_FLAGS_ENCRYPTED", "encrypted" },
	{ LATTICE_ROOM_FLAGS_SPACE, "LATTICE_ROOM_FLAGS_SPACE", "space" },
	{ LATTICE_ROOM_FLAGS_UNVERIFIED, "LATTICE_ROOM_FLAGS_UNVERIFIED", "unverified" },
	{ LATTICE_ROOM_FLAGS_VERIFIED, "LATTICE_ROOM_FLAGS_VERIFIED", "verified" },
	{ LATTICE_ROOM_FLAGS_IDENTITY_CHANGED, "LATTICE_ROOM_FLAGS_IDENTITY_CHANGED", "identity-changed" },
	{ LATTICE_ROOM_FLAGS_CALL, "LATTICE_ROOM_FLAGS_CALL", "call" },
	{ LATTICE_ROOM_FLAGS_SMART_FOLDER, "LATTICE_ROOM_FLAGS_SMART_FOLDER", "smart-folder" },
	{ LATTICE_ROOM_FLAGS_UNREAD, "LATTICE_ROOM_FLAGS_UNREAD", "unread" },
	{ 0, NULL, NULL }
};

/**
 * lattice_room_flags_get_type:
 *
 * Returns: the #GType of #LatticeRoomFlags
 */
GType
lattice_room_flags_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeRoomFlags"), flag_values));
	return (GType)id;
}

/**
 * lattice_presence_get_type:
 *
 * Returns: the #GType of #LatticePresence
 */
GType
lattice_presence_get_type(void)
{
	static gsize id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_PRESENCE_UNKNOWN, "LATTICE_PRESENCE_UNKNOWN", "unknown" },
		{ LATTICE_PRESENCE_OFFLINE, "LATTICE_PRESENCE_OFFLINE", "offline" },
		{ LATTICE_PRESENCE_UNAVAILABLE, "LATTICE_PRESENCE_UNAVAILABLE", "unavailable" },
		{ LATTICE_PRESENCE_ONLINE, "LATTICE_PRESENCE_ONLINE", "online" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticePresence"), values));
	return (GType)id;
}

/**
 * lattice_presence_describe:
 * @presence: a #LatticePresence
 * @status: (nullable): a status message
 *
 * The words every frontend shows: "Online", "Away", "Offline", with
 * " · status" after them when there is one.
 *
 * |[<!-- language="C" -->
 * g_autofree gchar *line = lattice_presence_describe (lattice_member_get_presence (m),
 *                                                     lattice_member_get_status_message (m));
 * ]|
 *
 * Returns: (transfer full) (nullable): the text, or %NULL for
 *   %LATTICE_PRESENCE_UNKNOWN
 */
gchar *
lattice_presence_describe(
	LatticePresence  presence,
	const gchar     *status
){
	const gchar *word = presence == LATTICE_PRESENCE_ONLINE ? "Online"
	                  : presence == LATTICE_PRESENCE_UNAVAILABLE ? "Away"
	                  : presence == LATTICE_PRESENCE_OFFLINE ? "Offline" : NULL;

	if (word == NULL)
		return NULL;
	if (status != NULL && *status != '\0')
		return g_strdup_printf("%s \xc2\xb7 %s", word, status);
	return g_strdup(word);
}

/* ── LatticeRoomData ─────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(LatticeRoomData, lattice_room_data, lattice_room_data_copy, lattice_room_data_free)

/**
 * lattice_room_data_new:
 * @room_id: the room id
 * @name: (nullable): the display name
 *
 * Returns: (transfer full): new room data, everything else empty
 */
LatticeRoomData *
lattice_room_data_new(
	const gchar *room_id,
	const gchar *name
){
	LatticeRoomData *data;

	data = g_new0(LatticeRoomData, 1);
	data->room_id = g_strdup(room_id);
	data->name = g_strdup(name);
	return data;
}

/**
 * lattice_room_data_copy:
 * @data: room data
 *
 * Returns: (transfer full): a deep copy
 */
LatticeRoomData *
lattice_room_data_copy(
	const LatticeRoomData *data
){
	LatticeRoomData *copy;

	g_return_val_if_fail(data != NULL, NULL);
	copy = g_new0(LatticeRoomData, 1);
	*copy = *data;
	copy->room_id = g_strdup(data->room_id);
	copy->name = g_strdup(data->name);
	copy->canonical_alias = g_strdup(data->canonical_alias);
	copy->avatar_mxc = g_strdup(data->avatar_mxc);
	copy->topic = g_strdup(data->topic);
	copy->last_message = g_strdup(data->last_message);
	copy->spaces = g_strdupv(data->spaces);
	copy->tags = g_strdupv(data->tags);
	return copy;
}

/**
 * lattice_room_data_free:
 * @data: (nullable): room data
 *
 * Frees @data.
 */
void
lattice_room_data_free(
	LatticeRoomData *data
){
	if (data == NULL)
		return;
	g_free(data->room_id);
	g_free(data->name);
	g_free(data->canonical_alias);
	g_free(data->avatar_mxc);
	g_free(data->topic);
	g_free(data->last_message);
	g_strfreev(data->spaces);
	g_strfreev(data->tags);
	g_free(data);
}

static void
replace_string(
	gchar       **slot,
	const gchar  *value
){
	gchar *copy;

	copy = g_strdup(value);
	g_free(*slot);
	*slot = copy;
}

/**
 * lattice_room_data_set_alias:
 * @data: room data
 * @canonical_alias: (nullable): the canonical alias
 *
 * Sets the canonical alias.
 */
void
lattice_room_data_set_alias(
	LatticeRoomData *data,
	const gchar     *canonical_alias
){
	g_return_if_fail(data != NULL);
	replace_string(&data->canonical_alias, canonical_alias);
}

/**
 * lattice_room_data_set_details:
 * @data: room data
 * @avatar_mxc: (nullable): the avatar
 * @topic: (nullable): the topic
 *
 * Sets the avatar and topic.
 */
void
lattice_room_data_set_details(
	LatticeRoomData *data,
	const gchar     *avatar_mxc,
	const gchar     *topic
){
	g_return_if_fail(data != NULL);
	replace_string(&data->avatar_mxc, avatar_mxc);
	replace_string(&data->topic, topic);
}

/**
 * lattice_room_data_set_activity:
 * @data: room data
 * @last_activity_ms: timestamp of the latest activity
 * @last_message: (nullable): a plain preview of the latest message
 *
 * Sets the latest activity.
 */
void
lattice_room_data_set_activity(
	LatticeRoomData *data,
	gint64           last_activity_ms,
	const gchar     *last_message
){
	g_return_if_fail(data != NULL);
	data->last_activity_ms = last_activity_ms;
	replace_string(&data->last_message, last_message);
}

/**
 * lattice_room_data_set_counts:
 * @data: room data
 * @unread_count: unread notifications
 * @highlight_count: unread highlights
 *
 * Sets the unread counts.
 */
void
lattice_room_data_set_counts(
	LatticeRoomData *data,
	guint            unread_count,
	guint            highlight_count
){
	g_return_if_fail(data != NULL);
	data->unread_count = unread_count;
	data->highlight_count = highlight_count;
}

/**
 * lattice_room_data_set_flags:
 * @data: room data
 * @flags: the room's flags
 *
 * Sets the flags.
 */
void
lattice_room_data_set_flags(
	LatticeRoomData  *data,
	LatticeRoomFlags  flags
){
	g_return_if_fail(data != NULL);
	data->flags = flags;
}

/**
 * lattice_room_data_set_spaces:
 * @data: room data
 * @spaces: (array zero-terminated=1) (nullable): the spaces the room is in
 *
 * Sets the parent spaces.
 */
void
lattice_room_data_set_spaces(
	LatticeRoomData     *data,
	const gchar * const *spaces
){
	g_return_if_fail(data != NULL);
	g_strfreev(data->spaces);
	data->spaces = g_strdupv((gchar **)spaces);
}

/**
 * lattice_room_data_set_tags:
 * @data: room data
 * @tags: (array zero-terminated=1) (nullable): the room's tags
 *
 * Sets the room's tags (`m.tag`), which decide its group in the list.
 */
void
lattice_room_data_set_tags(
	LatticeRoomData     *data,
	const gchar * const *tags
){
	g_return_if_fail(data != NULL);
	g_strfreev(data->tags);
	data->tags = g_strdupv((gchar **)tags);
}

/* ── LatticeRoomListItem ─────────────────────────────────────────────── */

/**
 * LatticeRoomListItem:
 *
 * One row of a #LatticeRoomListModel.  Read-only; strings from the
 * homeserver have control characters removed but are plain text: escape
 * them for markup.
 */
struct _LatticeRoomListItem
{
	GObject           parent_instance;

	gchar            *room_id;
	gchar            *name;
	gchar            *canonical_alias;
	gchar            *avatar_mxc;
	gchar            *topic;
	gchar            *last_message;
	gint64            last_activity;
	guint             unread_count;
	guint             highlight_count;
	LatticeRoomFlags  flags;
	GStrv             spaces;
	GStrv             tags;
	gchar            *search_key;
	gchar            *sort_name;
	gchar            *ai_mark;     /* AI triage: "reply", "spam", "reply,spam" or NULL */
	LatticePresence   presence;    /* a direct chat's other person */
	gchar            *status;      /* their status message, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeRoomListItem, lattice_room_list_item, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_NAME,
	PROP_CANONICAL_ALIAS,
	PROP_AVATAR_MXC,
	PROP_TOPIC,
	PROP_LAST_MESSAGE,
	PROP_LAST_ACTIVITY,
	PROP_UNREAD_COUNT,
	PROP_HIGHLIGHT_COUNT,
	PROP_FLAGS,
	PROP_IS_DM,
	PROP_IS_FAVOURITE,
	PROP_IS_INVITE,
	PROP_IS_ENCRYPTED,
	PROP_AI_MARK,
	PROP_PRESENCE,
	PROP_STATUS_MESSAGE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_room_list_item_finalize(
	GObject *object
){
	LatticeRoomListItem *self;

	self = LATTICE_ROOM_LIST_ITEM(object);
	g_free(self->room_id);
	g_free(self->name);
	g_free(self->canonical_alias);
	g_free(self->avatar_mxc);
	g_free(self->topic);
	g_free(self->last_message);
	g_strfreev(self->spaces);
	g_strfreev(self->tags);
	g_free(self->search_key);
	g_free(self->sort_name);
	g_free(self->ai_mark);
	g_free(self->status);
	G_OBJECT_CLASS(lattice_room_list_item_parent_class)->finalize(object);
}

static void
lattice_room_list_item_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeRoomListItem *self;

	self = LATTICE_ROOM_LIST_ITEM(object);
	switch (prop_id)
	{
	case PROP_ROOM_ID:
		g_value_set_string(value, self->room_id);
		break;
	case PROP_NAME:
		g_value_set_string(value, self->name);
		break;
	case PROP_CANONICAL_ALIAS:
		g_value_set_string(value, self->canonical_alias);
		break;
	case PROP_AVATAR_MXC:
		g_value_set_string(value, self->avatar_mxc);
		break;
	case PROP_TOPIC:
		g_value_set_string(value, self->topic);
		break;
	case PROP_LAST_MESSAGE:
		g_value_set_string(value, self->last_message);
		break;
	case PROP_LAST_ACTIVITY:
		g_value_set_int64(value, self->last_activity);
		break;
	case PROP_UNREAD_COUNT:
		g_value_set_uint(value, self->unread_count);
		break;
	case PROP_HIGHLIGHT_COUNT:
		g_value_set_uint(value, self->highlight_count);
		break;
	case PROP_FLAGS:
		g_value_set_flags(value, self->flags);
		break;
	case PROP_IS_DM:
		g_value_set_boolean(value, (self->flags & LATTICE_ROOM_FLAGS_DM) != 0);
		break;
	case PROP_IS_FAVOURITE:
		g_value_set_boolean(value, (self->flags & LATTICE_ROOM_FLAGS_FAVOURITE) != 0);
		break;
	case PROP_IS_INVITE:
		g_value_set_boolean(value, (self->flags & LATTICE_ROOM_FLAGS_INVITE) != 0);
		break;
	case PROP_IS_ENCRYPTED:
		g_value_set_boolean(value, (self->flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0);
		break;
	case PROP_AI_MARK:
		g_value_set_string(value, self->ai_mark);
		break;
	case PROP_PRESENCE:
		g_value_set_enum(value, self->presence);
		break;
	case PROP_STATUS_MESSAGE:
		g_value_set_string(value, self->status);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

#define RO (G_PARAM_READABLE | G_PARAM_STATIC_STRINGS)

static void
lattice_room_list_item_class_init(
	LatticeRoomListItemClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_room_list_item_finalize;
	object_class->get_property = lattice_room_list_item_get_property;

	/**
	 * LatticeRoomListItem:room-id:
	 *
	 * The room id.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:name:
	 *
	 * The display name (the alias or the id when there is none).
	 */
	props[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:canonical-alias:
	 *
	 * The canonical alias, or %NULL.
	 */
	props[PROP_CANONICAL_ALIAS] = g_param_spec_string("canonical-alias", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:avatar-mxc:
	 *
	 * The avatar, or %NULL.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:topic:
	 *
	 * The topic, or %NULL.
	 */
	props[PROP_TOPIC] = g_param_spec_string("topic", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:last-message:
	 *
	 * A preview of the latest message, or %NULL.
	 */
	props[PROP_LAST_MESSAGE] = g_param_spec_string("last-message", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:last-activity:
	 *
	 * Timestamp of the latest activity in milliseconds.
	 */
	props[PROP_LAST_ACTIVITY] = g_param_spec_int64("last-activity", NULL, NULL, G_MININT64, G_MAXINT64, 0, RO);
	/**
	 * LatticeRoomListItem:unread-count:
	 *
	 * Unread notifications.
	 */
	props[PROP_UNREAD_COUNT] = g_param_spec_uint("unread-count", NULL, NULL, 0, G_MAXUINT, 0, RO);
	/**
	 * LatticeRoomListItem:highlight-count:
	 *
	 * Unread highlights.
	 */
	props[PROP_HIGHLIGHT_COUNT] = g_param_spec_uint("highlight-count", NULL, NULL, 0, G_MAXUINT, 0, RO);
	/**
	 * LatticeRoomListItem:flags:
	 *
	 * The room's #LatticeRoomFlags.
	 */
	props[PROP_FLAGS] = g_param_spec_flags("flags", NULL, NULL, LATTICE_TYPE_ROOM_FLAGS, LATTICE_ROOM_FLAGS_NONE,
	                                       RO);
	/**
	 * LatticeRoomListItem:is-dm:
	 *
	 * Whether it is a direct chat.
	 */
	props[PROP_IS_DM] = g_param_spec_boolean("is-dm", NULL, NULL, FALSE, RO);
	/**
	 * LatticeRoomListItem:is-favourite:
	 *
	 * Whether it is a favourite.
	 */
	props[PROP_IS_FAVOURITE] = g_param_spec_boolean("is-favourite", NULL, NULL, FALSE, RO);
	/**
	 * LatticeRoomListItem:is-invite:
	 *
	 * Whether it is an invitation.
	 */
	props[PROP_IS_INVITE] = g_param_spec_boolean("is-invite", NULL, NULL, FALSE, RO);
	/**
	 * LatticeRoomListItem:is-encrypted:
	 *
	 * Whether it is encrypted.
	 */
	props[PROP_IS_ENCRYPTED] = g_param_spec_boolean("is-encrypted", NULL, NULL, FALSE, RO);
	/**
	 * LatticeRoomListItem:ai-mark:
	 *
	 * What AI notification triage made of the room's latest notified
	 * message: "reply" (it seems to need your reply), "spam" (spam or a
	 * scam), both comma-separated, or %NULL.  Cleared once the room has
	 * nothing unread.
	 */
	props[PROP_AI_MARK] = g_param_spec_string("ai-mark", NULL, NULL, NULL, RO);
	/**
	 * LatticeRoomListItem:presence:
	 *
	 * In a direct chat, whether the other person is online, away or
	 * offline (#LatticePresence); %LATTICE_PRESENCE_UNKNOWN elsewhere, when
	 * nothing is known, or with `security.show_presence` off.
	 */
	props[PROP_PRESENCE] = g_param_spec_enum("presence", NULL, NULL, LATTICE_TYPE_PRESENCE, LATTICE_PRESENCE_UNKNOWN,
	                                         RO);
	/**
	 * LatticeRoomListItem:status-message:
	 *
	 * In a direct chat, the status the other person set ("at lunch"), as
	 * plain text without control characters, or %NULL.
	 */
	props[PROP_STATUS_MESSAGE] = g_param_spec_string("status-message", NULL, NULL, NULL, RO);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_room_list_item_init(
	LatticeRoomListItem *self
){
}

/* Untrusted room text: valid UTF-8, no controls, bounded, or NULL. */
static gchar *
clean(
	const gchar *text,
	glong        max_chars
){
	g_autofree gchar *valid = NULL;
	gchar *stripped;

	if (text == NULL || *text == '\0')
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	stripped = lattice_rich_strip_controls(valid, -1);
	if (g_utf8_strlen(stripped, -1) > max_chars)
	{
		gchar *cut;

		cut = g_utf8_substring(stripped, 0, max_chars);
		g_free(stripped);
		stripped = cut;
	}
	return stripped;
}

/* Swaps in a new string; TRUE if it differs. */
static gboolean
take_string(
	gchar **slot,
	gchar  *value
){
	if (g_strcmp0(*slot, value) == 0)
	{
		g_free(value);
		return FALSE;
	}
	g_free(*slot);
	*slot = value;
	return TRUE;
}

/* g_strv_equal() with NULL meaning empty. */
static gboolean
strv_equal_nullable(
	gchar **a,
	gchar **b
){
	guint i;

	for (i = 0; a != NULL && a[i] != NULL; i++)
	{
		if (b == NULL || b[i] == NULL || strcmp(a[i], b[i]) != 0)
			return FALSE;
	}
	return b == NULL || b[i] == NULL;
}

gboolean
lattice_room_list_item_update(
	LatticeRoomListItem   *self,
	const LatticeRoomData *data
){
	gboolean changed;
	gboolean flags_changed;
	gchar *name;
	g_autofree gchar *folded_name = NULL;
	g_autofree gchar *folded_alias = NULL;
	g_autofree gchar *folded_id = NULL;

	changed = take_string(&self->room_id, g_strdup(data->room_id));
	name = clean(data->name, NAME_MAX_CHARS);
	if (name == NULL)
		name = clean(data->canonical_alias, NAME_MAX_CHARS);
	if (name == NULL)
		name = clean(data->room_id, NAME_MAX_CHARS);
	if (name == NULL)
		name = g_strdup("");
	changed |= take_string(&self->name, name);
	changed |= take_string(&self->canonical_alias, clean(data->canonical_alias, NAME_MAX_CHARS));
	changed |= take_string(&self->avatar_mxc, g_strdup(data->avatar_mxc));
	changed |= take_string(&self->topic, clean(data->topic, TOPIC_MAX_CHARS));
	changed |= take_string(&self->last_message, clean(data->last_message, PREVIEW_MAX_CHARS));
	if (self->last_activity != data->last_activity_ms || self->unread_count != data->unread_count ||
	    self->highlight_count != data->highlight_count || self->flags != data->flags)
		changed = TRUE;
	self->last_activity = data->last_activity_ms;
	self->unread_count = data->unread_count;
	self->highlight_count = data->highlight_count;
	flags_changed = self->flags != data->flags;
	self->flags = data->flags;
	if (!strv_equal_nullable(self->spaces, data->spaces) || !strv_equal_nullable(self->tags, data->tags))
		changed = TRUE;
	/* read: the triage mark has served its purpose */
	if (self->ai_mark != NULL && data->unread_count == 0 && data->highlight_count == 0 &&
	    (data->flags & LATTICE_ROOM_FLAGS_UNREAD) == 0)
	{
		g_clear_pointer(&self->ai_mark, g_free);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_AI_MARK]);
		changed = TRUE;
	}
	if (!changed)
		return FALSE;
	g_strfreev(self->spaces);
	self->spaces = g_strdupv(data->spaces);
	g_strfreev(self->tags);
	self->tags = g_strdupv(data->tags);

	/* keys for sorting and filtering, case-folded once per update */
	folded_name = g_utf8_casefold(self->name, -1);
	folded_alias = g_utf8_casefold(self->canonical_alias != NULL ? self->canonical_alias : "", -1);
	folded_id = g_utf8_casefold(self->room_id != NULL ? self->room_id : "", -1);
	g_free(self->search_key);
	self->search_key = g_strdup_printf("%s\n%s\n%s", folded_name, folded_alias, folded_id);
	g_free(self->sort_name);
	self->sort_name = g_utf8_collate_key(folded_name, -1);
	g_object_notify(G_OBJECT(self), "name");
	/* an open room's header follows its shield */
	if (flags_changed)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_FLAGS]);
	return TRUE;
}

LatticeRoomListItem *
lattice_room_list_item_new_from_data(
	const LatticeRoomData *data
){
	LatticeRoomListItem *self;

	self = g_object_new(LATTICE_TYPE_ROOM_LIST_ITEM, NULL);
	lattice_room_list_item_update(self, data);
	return self;
}

const gchar *
lattice_room_list_item_get_search_key(
	LatticeRoomListItem *self
){
	return self->search_key;
}

const gchar *
lattice_room_list_item_get_sort_name(
	LatticeRoomListItem *self
){
	return self->sort_name;
}

/**
 * lattice_room_list_item_get_room_id:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_room_list_item_get_room_id(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->room_id;
}

/**
 * lattice_room_list_item_get_name:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none): the display name
 */
const gchar *
lattice_room_list_item_get_name(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->name;
}

/**
 * lattice_room_list_item_get_canonical_alias:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): the canonical alias
 */
const gchar *
lattice_room_list_item_get_canonical_alias(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->canonical_alias;
}

/**
 * lattice_room_list_item_get_avatar_mxc:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): the avatar
 */
const gchar *
lattice_room_list_item_get_avatar_mxc(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_room_list_item_get_topic:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): the topic
 */
const gchar *
lattice_room_list_item_get_topic(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->topic;
}

/**
 * lattice_room_list_item_get_last_message:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): a preview of the latest message
 */
const gchar *
lattice_room_list_item_get_last_message(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->last_message;
}

/**
 * lattice_room_list_item_get_last_activity:
 * @self: a #LatticeRoomListItem
 *
 * Returns: the latest activity in milliseconds
 */
gint64
lattice_room_list_item_get_last_activity(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), 0);
	return self->last_activity;
}

/**
 * lattice_room_list_item_get_unread:
 * @self: a #LatticeRoomListItem
 *
 * Whether the room holds messages the user has not read.  The counts say
 * how many of them notify or mention the user; a room that is muted, or
 * notifies for mentions only, can be unread with both at 0, and frontends
 * then show a dot instead of a number.
 *
 * Returns: %TRUE while something in the room is unread
 */
gboolean
lattice_room_list_item_get_unread(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), FALSE);
	return self->unread_count > 0 || self->highlight_count > 0 || (self->flags & LATTICE_ROOM_FLAGS_UNREAD) != 0;
}

/**
 * lattice_room_list_item_get_unread_count:
 * @self: a #LatticeRoomListItem
 *
 * Returns: unread notifications
 */
guint
lattice_room_list_item_get_unread_count(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), 0);
	return self->unread_count;
}

/**
 * lattice_room_list_item_get_ai_mark:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): the AI triage mark ("reply",
 *   "spam" or "reply,spam"), or %NULL
 */
const gchar *
lattice_room_list_item_get_ai_mark(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->ai_mark;
}

/* Sets the triage mark; TRUE if it changed. */
gboolean
lattice_room_list_item_set_ai_mark_internal(
	LatticeRoomListItem *self,
	const gchar         *mark
){
	if (mark != NULL && *mark == '\0')
		mark = NULL;
	if (g_strcmp0(self->ai_mark, mark) == 0)
		return FALSE;
	g_free(self->ai_mark);
	self->ai_mark = g_strdup(mark);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_AI_MARK]);
	return TRUE;
}

/**
 * lattice_room_list_item_get_presence:
 * @self: a #LatticeRoomListItem
 *
 * Returns: the direct chat partner's #LatticePresence
 */
LatticePresence
lattice_room_list_item_get_presence(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), LATTICE_PRESENCE_UNKNOWN);
	return self->presence;
}

/**
 * lattice_room_list_item_get_status_message:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable): the direct chat partner's status
 */
const gchar *
lattice_room_list_item_get_status_message(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return self->status;
}

/* Sets the partner's presence and status; TRUE if either changed. */
gboolean
lattice_room_list_item_set_presence_internal(
	LatticeRoomListItem *self,
	LatticePresence      presence,
	const gchar         *status
){
	gboolean changed = FALSE;

	if (status != NULL && *status == '\0')
		status = NULL;
	g_object_freeze_notify(G_OBJECT(self));
	if (self->presence != presence)
	{
		self->presence = presence;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PRESENCE]);
		changed = TRUE;
	}
	if (g_strcmp0(self->status, status) != 0)
	{
		g_free(self->status);
		self->status = g_strdup(status);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATUS_MESSAGE]);
		changed = TRUE;
	}
	g_object_thaw_notify(G_OBJECT(self));
	return changed;
}

/**
 * lattice_room_list_item_get_highlight_count:
 * @self: a #LatticeRoomListItem
 *
 * Returns: unread highlights
 */
guint
lattice_room_list_item_get_highlight_count(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), 0);
	return self->highlight_count;
}

/**
 * lattice_room_list_item_get_flags:
 * @self: a #LatticeRoomListItem
 *
 * Returns: the room's flags
 */
LatticeRoomFlags
lattice_room_list_item_get_flags(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), LATTICE_ROOM_FLAGS_NONE);
	return self->flags;
}

/**
 * lattice_room_list_item_in_space:
 * @self: a #LatticeRoomListItem
 * @space_id: a space's room id
 *
 * Returns: whether the room is in @space_id
 */
gboolean
lattice_room_list_item_in_space(
	LatticeRoomListItem *self,
	const gchar         *space_id
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), FALSE);
	return space_id != NULL && self->spaces != NULL &&
	       g_strv_contains((const gchar * const *)self->spaces, space_id);
}

/**
 * lattice_room_list_item_get_spaces:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the
 *   spaces this room is directly in (its parents and the spaces that list
 *   it as a child)
 */
const gchar * const *
lattice_room_list_item_get_spaces(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return (const gchar * const *)self->spaces;
}

/**
 * lattice_room_list_item_get_smart_folder_id:
 * @self: a #LatticeRoomListItem
 *
 * A smart folder's row (%LATTICE_ROOM_FLAGS_SMART_FOLDER) is not a room:
 * its room id is %LATTICE_SMART_FOLDER_ID_PREFIX and the folder's id, its
 * name the folder's, its unread count the folder's new matches.  Open
 * it with lattice_smart_folders_run_async(), never as a room.
 *
 * |[<!-- language="C" -->
 * const gchar *folder = lattice_room_list_item_get_smart_folder_id(item);
 *
 * if (folder != NULL)
 *     open_folder(folder);
 * else
 *     open_room(lattice_room_list_item_get_room_id(item));
 * ]|
 *
 * Returns: (transfer none) (nullable): the folder's id, or %NULL for a
 *   room
 */
const gchar *
lattice_room_list_item_get_smart_folder_id(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	if (!(self->flags & LATTICE_ROOM_FLAGS_SMART_FOLDER) ||
	    !g_str_has_prefix(self->room_id, LATTICE_SMART_FOLDER_ID_PREFIX))
		return NULL;
	return self->room_id + strlen(LATTICE_SMART_FOLDER_ID_PREFIX);
}

/**
 * lattice_room_list_item_get_tags:
 * @self: a #LatticeRoomListItem
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the
 *   room's tags (`m.tag`); its group is the model's
 *   (lattice_room_list_model_get_group_id())
 */
const gchar * const *
lattice_room_list_item_get_tags(
	LatticeRoomListItem *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_ITEM(self), NULL);
	return (const gchar * const *)self->tags;
}

/**
 * lattice_room_flags_get_trust:
 * @flags: a room's flags
 *
 * The room's shield, from its flags: an identity reset outranks an
 * unverified session, which outranks "all verified"; an unencrypted room
 * has none.
 *
 * Returns: the shield to draw
 */
LatticeTrustLevel
lattice_room_flags_get_trust(
	LatticeRoomFlags flags
){
	if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) == 0)
		return LATTICE_TRUST_LEVEL_NONE;
	if ((flags & LATTICE_ROOM_FLAGS_IDENTITY_CHANGED) != 0)
		return LATTICE_TRUST_LEVEL_IDENTITY_CHANGED;
	if ((flags & LATTICE_ROOM_FLAGS_UNVERIFIED) != 0)
		return LATTICE_TRUST_LEVEL_UNVERIFIED;
	if ((flags & LATTICE_ROOM_FLAGS_VERIFIED) != 0)
		return LATTICE_TRUST_LEVEL_VERIFIED;
	return LATTICE_TRUST_LEVEL_UNVERIFIED;
}

/* The room as plain data again; presence and marks are not part of it. */
LatticeRoomData *
lattice_room_list_item_dup_data_internal(
	LatticeRoomListItem *self
){
	LatticeRoomData *data = lattice_room_data_new(self->room_id, self->name);

	lattice_room_data_set_alias(data, self->canonical_alias);
	lattice_room_data_set_details(data, self->avatar_mxc, self->topic);
	lattice_room_data_set_activity(data, self->last_activity, self->last_message);
	lattice_room_data_set_counts(data, self->unread_count, self->highlight_count);
	lattice_room_data_set_flags(data, self->flags);
	lattice_room_data_set_spaces(data, (const gchar * const *)self->spaces);
	lattice_room_data_set_tags(data, (const gchar * const *)self->tags);
	return data;
}
