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
};

G_DEFINE_FINAL_TYPE(LatticeMember, lattice_member, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_USER_ID,
	PROP_DISPLAY_NAME,
	PROP_AVATAR_MXC,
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
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_member_init(
	LatticeMember *self
){
	(void)self;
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
