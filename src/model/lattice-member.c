/* lattice-member.c - one member of a room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A read-only member record: the user id, a display name and an avatar.
 * A GListModel of these is what LatticeComposerCompletion takes for
 * @mention completion (it reads the "user-id" and "display-name"
 * properties).  Names come from the homeserver, so they are
 * control-stripped and length-capped here and are plain text.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"

/* Longest display name kept, in characters. */
#define MEMBER_NAME_MAX (256)

/**
 * LatticeMember:
 *
 * A room member as the composer and member lists show it.
 */
struct _LatticeMember
{
	GObject  parent_instance;

	gchar   *user_id;
	gchar   *display_name;
	gchar   *avatar_mxc;
	LatticeMembership membership;
	gint64   power_level;
	LatticeTrustLevel trust;
	LatticePresence   presence;
	gint64            last_active_ts; /* unix ms, or 0 */
	gchar            *status;
};

G_DEFINE_FINAL_TYPE(LatticeMember, lattice_member, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_USER_ID,
	PROP_DISPLAY_NAME,
	PROP_AVATAR_MXC,
	PROP_MEMBERSHIP,
	PROP_POWER_LEVEL,
	PROP_TRUST,
	PROP_PRESENCE,
	PROP_LAST_ACTIVE,
	PROP_STATUS_MESSAGE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

/* Untrusted short text: valid UTF-8, no controls, bounded; NULL stays NULL. */
static gchar *
clean_text(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	gchar *clean;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	clean = lattice_rich_strip_controls(valid, -1);
	if (g_utf8_strlen(clean, -1) > MEMBER_NAME_MAX)
	{
		gchar *cut;

		cut = g_utf8_substring(clean, 0, MEMBER_NAME_MAX);
		g_free(clean);
		clean = cut;
	}
	return clean;
}

static void
lattice_member_finalize(
	GObject *object
){
	LatticeMember *self;

	self = LATTICE_MEMBER(object);
	g_free(self->user_id);
	g_free(self->display_name);
	g_free(self->avatar_mxc);
	g_free(self->status);
	G_OBJECT_CLASS(lattice_member_parent_class)->finalize(object);
}

static void
lattice_member_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeMember *self;

	self = LATTICE_MEMBER(object);
	switch (prop_id)
	{
	case PROP_USER_ID:
		g_value_set_string(value, self->user_id);
		break;
	case PROP_DISPLAY_NAME:
		g_value_set_string(value, self->display_name);
		break;
	case PROP_AVATAR_MXC:
		g_value_set_string(value, self->avatar_mxc);
		break;
	case PROP_MEMBERSHIP:
		g_value_set_enum(value, self->membership);
		break;
	case PROP_POWER_LEVEL:
		g_value_set_int64(value, self->power_level);
		break;
	case PROP_TRUST:
		g_value_set_enum(value, self->trust);
		break;
	case PROP_PRESENCE:
		g_value_set_enum(value, self->presence);
		break;
	case PROP_LAST_ACTIVE:
		g_value_set_int64(value, self->last_active_ts);
		break;
	case PROP_STATUS_MESSAGE:
		g_value_set_string(value, self->status);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_member_class_init(
	LatticeMemberClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_member_finalize;
	object_class->get_property = lattice_member_get_property;

	/**
	 * LatticeMember:user-id:
	 *
	 * The Matrix user id.
	 */
	props[PROP_USER_ID] = g_param_spec_string("user-id", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:display-name:
	 *
	 * The display name (the user id when there is none); plain text.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL,
	                                               G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:avatar-mxc:
	 *
	 * The avatar's `mxc://` URI, if any.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:membership:
	 *
	 * Joined, invited, banned...; %LATTICE_MEMBERSHIP_JOIN unless set.
	 */
	props[PROP_MEMBERSHIP] = g_param_spec_enum("membership", NULL, NULL, LATTICE_TYPE_MEMBERSHIP,
	                                           LATTICE_MEMBERSHIP_JOIN, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:power-level:
	 *
	 * The member's power level in the room (0 unless set).
	 */
	props[PROP_POWER_LEVEL] = g_param_spec_int64("power-level", NULL, NULL, G_MININT64, G_MAXINT64, 0,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:trust:
	 *
	 * The member's shield in an encrypted room: whether all their sessions
	 * are verified, some are not, or their identity changed.
	 */
	props[PROP_TRUST] = g_param_spec_enum("trust", NULL, NULL, LATTICE_TYPE_TRUST_LEVEL, LATTICE_TRUST_LEVEL_NONE,
	                                      G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:presence:
	 *
	 * Whether the member is online, away or offline, as far as their
	 * server shares it (%LATTICE_PRESENCE_UNKNOWN when nothing is known or
	 * `security.show_presence` is off).
	 */
	props[PROP_PRESENCE] = g_param_spec_enum("presence", NULL, NULL, LATTICE_TYPE_PRESENCE, LATTICE_PRESENCE_UNKNOWN,
	                                         G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:last-active:
	 *
	 * When the member was last active, in milliseconds since the Unix
	 * epoch, or 0 when not known.
	 */
	props[PROP_LAST_ACTIVE] = g_param_spec_int64("last-active", NULL, NULL, 0, G_MAXINT64, 0,
	                                             G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeMember:status-message:
	 *
	 * The status the member set ("at lunch"), plain text, or %NULL.
	 */
	props[PROP_STATUS_MESSAGE] = g_param_spec_string("status-message", NULL, NULL, NULL,
	                                                 G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                                 G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_member_init(
	LatticeMember *self
){
	self->membership = LATTICE_MEMBERSHIP_JOIN;
}

GType
lattice_membership_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_MEMBERSHIP_NONE, "LATTICE_MEMBERSHIP_NONE", "none" },
		{ LATTICE_MEMBERSHIP_JOIN, "LATTICE_MEMBERSHIP_JOIN", "join" },
		{ LATTICE_MEMBERSHIP_INVITE, "LATTICE_MEMBERSHIP_INVITE", "invite" },
		{ LATTICE_MEMBERSHIP_LEAVE, "LATTICE_MEMBERSHIP_LEAVE", "leave" },
		{ LATTICE_MEMBERSHIP_BAN, "LATTICE_MEMBERSHIP_BAN", "ban" },
		{ LATTICE_MEMBERSHIP_KNOCK, "LATTICE_MEMBERSHIP_KNOCK", "knock" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeMembership"), values));
	return type_id;
}

/**
 * lattice_member_new:
 * @user_id: the Matrix user id
 * @display_name: (nullable): the display name
 * @avatar_mxc: (nullable): the avatar's `mxc://` URI
 *
 * Returns: (transfer full): a new member record
 */
LatticeMember *
lattice_member_new(
	const gchar *user_id,
	const gchar *display_name,
	const gchar *avatar_mxc
){
	LatticeMember *self;

	g_return_val_if_fail(user_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_MEMBER, NULL);
	self->user_id = clean_text(user_id);
	self->display_name = clean_text((display_name != NULL && *display_name != '\0') ? display_name : user_id);
	self->avatar_mxc = g_strdup(avatar_mxc);
	return self;
}

/**
 * lattice_member_get_user_id:
 * @self: a #LatticeMember
 *
 * Returns: (transfer none): the user id
 */
const gchar *
lattice_member_get_user_id(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), NULL);
	return self->user_id;
}

/**
 * lattice_member_get_display_name:
 * @self: a #LatticeMember
 *
 * Returns: (transfer none): the display name, plain text
 */
const gchar *
lattice_member_get_display_name(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), NULL);
	return self->display_name;
}

/**
 * lattice_member_get_avatar_mxc:
 * @self: a #LatticeMember
 *
 * Returns: (transfer none) (nullable): the avatar's `mxc://` URI
 */
const gchar *
lattice_member_get_avatar_mxc(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_member_get_membership:
 * @self: a #LatticeMember
 *
 * Returns: the membership
 */
LatticeMembership
lattice_member_get_membership(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), LATTICE_MEMBERSHIP_NONE);
	return self->membership;
}

/**
 * lattice_member_get_power_level:
 * @self: a #LatticeMember
 *
 * Returns: the power level
 */
gint64
lattice_member_get_power_level(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), 0);
	return self->power_level;
}

/**
 * lattice_member_set_room_state:
 * @self: a #LatticeMember
 * @membership: the membership
 * @power_level: the power level
 *
 * Sets what the room says about the member (the sync bridge does this
 * when it builds the member list).
 */
void
lattice_member_set_room_state(
	LatticeMember     *self,
	LatticeMembership  membership,
	gint64             power_level
){
	g_return_if_fail(LATTICE_IS_MEMBER(self));
	if (self->membership != membership)
	{
		self->membership = membership;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_MEMBERSHIP]);
	}
	if (self->power_level != power_level)
	{
		self->power_level = power_level;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_POWER_LEVEL]);
	}
}

/**
 * lattice_member_get_trust:
 * @self: a #LatticeMember
 *
 * Returns: the member's shield (%LATTICE_TRUST_LEVEL_NONE outside
 *   encrypted rooms)
 */
LatticeTrustLevel
lattice_member_get_trust(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), LATTICE_TRUST_LEVEL_NONE);
	return self->trust;
}

/**
 * lattice_member_set_trust:
 * @self: a #LatticeMember
 * @trust: the member's shield
 *
 * Sets the shield (the sync bridge does this from the member's devices).
 */
void
lattice_member_set_trust(
	LatticeMember     *self,
	LatticeTrustLevel  trust
){
	g_return_if_fail(LATTICE_IS_MEMBER(self));
	if (self->trust == trust)
		return;
	self->trust = trust;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TRUST]);
}

/**
 * lattice_member_get_presence:
 * @self: a #LatticeMember
 *
 * Returns: the member's #LatticePresence
 */
LatticePresence
lattice_member_get_presence(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), LATTICE_PRESENCE_UNKNOWN);
	return self->presence;
}

/**
 * lattice_member_get_last_active:
 * @self: a #LatticeMember
 *
 * Returns: when the member was last active (Unix ms), or 0
 */
gint64
lattice_member_get_last_active(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), 0);
	return self->last_active_ts;
}

/**
 * lattice_member_get_status_message:
 * @self: a #LatticeMember
 *
 * Returns: (transfer none) (nullable): the member's status
 */
const gchar *
lattice_member_get_status_message(
	LatticeMember *self
){
	g_return_val_if_fail(LATTICE_IS_MEMBER(self), NULL);
	return self->status;
}

/**
 * lattice_member_set_presence:
 * @self: a #LatticeMember
 * @presence: online, away, offline or unknown
 * @last_active: when last active (Unix ms), or 0
 * @status: (nullable): the status the member set
 *
 * Sets the member's presence (the sync bridge does this as presence
 * arrives).  The status is cleaned like every room text (valid UTF-8, no
 * control characters, bounded).
 */
void
lattice_member_set_presence(
	LatticeMember   *self,
	LatticePresence  presence,
	gint64           last_active,
	const gchar     *status
){
	g_autofree gchar *clean = NULL;

	g_return_if_fail(LATTICE_IS_MEMBER(self));
	clean = (status != NULL && *status != '\0') ? clean_text(status) : NULL;
	g_object_freeze_notify(G_OBJECT(self));
	if (self->presence != presence)
	{
		self->presence = presence;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PRESENCE]);
	}
	if (self->last_active_ts != MAX(last_active, 0))
	{
		self->last_active_ts = MAX(last_active, 0);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LAST_ACTIVE]);
	}
	if (g_strcmp0(self->status, clean) != 0)
	{
		g_free(self->status);
		self->status = g_steal_pointer(&clean);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATUS_MESSAGE]);
	}
	g_object_thaw_notify(G_OBJECT(self));
}
