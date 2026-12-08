/* lattice-device.c - one session (device) of a Matrix user
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A read-only snapshot the security center builds from matrix-glib's
 * MatrixDevice (keys and trust, from /keys/query) and, for the user's own
 * sessions, the device list of the homeserver (display name and last
 * activity).  Names come from the homeserver: they are control-stripped
 * and length-capped here and are plain text.  The fingerprint is the
 * session's public Ed25519 key in groups of four, for comparing by hand;
 * it is public, not a secret.
 */

#include "lattice.h"
#include "security/lattice-security-private.h"
#include "render/lattice-rich-text-private.h"

/* Longest display name kept, in characters. */
#define DEVICE_NAME_MAX (128)

/**
 * LatticeDevice:
 *
 * One session of a user, as the security center lists it.
 */
struct _LatticeDevice
{
	GObject   parent_instance;

	gchar    *user_id;
	gchar    *device_id;
	gchar    *display_name;
	gchar    *fingerprint;
	gint64    last_seen;
	gboolean  verified;
	gboolean  locally_verified;
	gboolean  blocked;
	gboolean  is_current;
	gboolean  has_keys;
};

G_DEFINE_FINAL_TYPE(LatticeDevice, lattice_device, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_USER_ID,
	PROP_DEVICE_ID,
	PROP_DISPLAY_NAME,
	PROP_LAST_SEEN,
	PROP_VERIFIED,
	PROP_BLOCKED,
	PROP_IS_CURRENT,
	PROP_FINGERPRINT,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_device_finalize(
	GObject *object
){
	LatticeDevice *self;

	self = LATTICE_DEVICE(object);
	g_free(self->user_id);
	g_free(self->device_id);
	g_free(self->display_name);
	g_free(self->fingerprint);
	G_OBJECT_CLASS(lattice_device_parent_class)->finalize(object);
}

static void
lattice_device_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeDevice *self;

	self = LATTICE_DEVICE(object);
	switch (prop_id)
	{
	case PROP_USER_ID:
		g_value_set_string(value, self->user_id);
		break;
	case PROP_DEVICE_ID:
		g_value_set_string(value, self->device_id);
		break;
	case PROP_DISPLAY_NAME:
		g_value_set_string(value, self->display_name);
		break;
	case PROP_LAST_SEEN:
		g_value_set_int64(value, self->last_seen);
		break;
	case PROP_VERIFIED:
		g_value_set_boolean(value, self->verified);
		break;
	case PROP_BLOCKED:
		g_value_set_boolean(value, self->blocked);
		break;
	case PROP_IS_CURRENT:
		g_value_set_boolean(value, self->is_current);
		break;
	case PROP_FINGERPRINT:
		g_value_set_string(value, self->fingerprint);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_device_class_init(
	LatticeDeviceClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_device_finalize;
	object_class->get_property = lattice_device_get_property;

	/**
	 * LatticeDevice:user-id:
	 *
	 * The owner's user id.
	 */
	props[PROP_USER_ID] = g_param_spec_string("user-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeDevice:device-id:
	 *
	 * The device id.
	 */
	props[PROP_DEVICE_ID] = g_param_spec_string("device-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeDevice:display-name:
	 *
	 * The session's name (plain text, set by its owner), or %NULL.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL, ro);
	/**
	 * LatticeDevice:last-seen:
	 *
	 * When the session was last active, in milliseconds since the epoch;
	 * 0 when unknown (only the user's own sessions have it).
	 */
	props[PROP_LAST_SEEN] = g_param_spec_int64("last-seen", NULL, NULL, 0, G_MAXINT64, 0, ro);
	/**
	 * LatticeDevice:verified:
	 *
	 * Whether the session is verified (locally or through cross-signing).
	 */
	props[PROP_VERIFIED] = g_param_spec_boolean("verified", NULL, NULL, FALSE, ro);
	/**
	 * LatticeDevice:blocked:
	 *
	 * Whether the user blocked the session: it never receives keys.
	 */
	props[PROP_BLOCKED] = g_param_spec_boolean("blocked", NULL, NULL, FALSE, ro);
	/**
	 * LatticeDevice:is-current:
	 *
	 * Whether this is the session lattice runs in.
	 */
	props[PROP_IS_CURRENT] = g_param_spec_boolean("is-current", NULL, NULL, FALSE, ro);
	/**
	 * LatticeDevice:fingerprint:
	 *
	 * The session's public Ed25519 key in groups of four, or %NULL when
	 * its keys are not known.
	 */
	props[PROP_FINGERPRINT] = g_param_spec_string("fingerprint", NULL, NULL, NULL, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_device_init(
	LatticeDevice *self
){
}

/* Untrusted short text: valid UTF-8, no controls, bounded; NULL stays NULL. */
static gchar *
clean_name(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	gchar *clean;

	if (text == NULL || *text == '\0')
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	clean = lattice_rich_strip_controls(valid, -1);
	if (g_utf8_strlen(clean, -1) > DEVICE_NAME_MAX)
	{
		gchar *cut;

		cut = g_utf8_substring(clean, 0, DEVICE_NAME_MAX);
		g_free(clean);
		clean = cut;
	}
	return clean;
}

/* "abcd efgh ..." from a public key (unpadded base64, ASCII). */
static gchar *
group_key(
	const gchar *key
){
	GString *out;
	gsize i;

	if (key == NULL || *key == '\0')
		return NULL;
	out = g_string_new(NULL);
	for (i = 0; key[i] != '\0' && i < 64; i++)
	{
		if (i > 0 && i % 4 == 0)
			g_string_append_c(out, ' ');
		g_string_append_c(out, g_ascii_isprint(key[i]) ? key[i] : '?');
	}
	return g_string_free(out, FALSE);
}

/*
 * lattice_device_new_internal:
 *
 * A snapshot; @display_name is untrusted and cleaned here, @ed25519 may
 * be NULL (a session the homeserver lists that has no keys yet).
 */
LatticeDevice *
lattice_device_new_internal(
	const gchar *user_id,
	const gchar *device_id,
	const gchar *display_name,
	const gchar *ed25519,
	gint64       last_seen,
	gboolean     verified,
	gboolean     locally_verified,
	gboolean     blocked,
	gboolean     is_current
){
	LatticeDevice *self;

	self = g_object_new(LATTICE_TYPE_DEVICE, NULL);
	self->user_id = g_strdup(user_id);
	self->device_id = clean_name(device_id);
	self->display_name = clean_name(display_name);
	self->fingerprint = group_key(ed25519);
	self->has_keys = (ed25519 != NULL);
	self->last_seen = MAX(last_seen, 0);
	self->verified = verified;
	self->locally_verified = locally_verified;
	self->blocked = blocked;
	self->is_current = is_current;
	return self;
}

/**
 * lattice_device_get_user_id:
 * @self: a #LatticeDevice
 *
 * Returns: the owner's user id
 */
const gchar *
lattice_device_get_user_id(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), NULL);
	return self->user_id;
}

/**
 * lattice_device_get_device_id:
 * @self: a #LatticeDevice
 *
 * Returns: the device id
 */
const gchar *
lattice_device_get_device_id(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), NULL);
	return self->device_id;
}

/**
 * lattice_device_get_display_name:
 * @self: a #LatticeDevice
 *
 * Returns: (nullable): the session's name, plain text, or %NULL
 */
const gchar *
lattice_device_get_display_name(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), NULL);
	return self->display_name;
}

/**
 * lattice_device_dup_label:
 * @self: a #LatticeDevice
 *
 * What a list shows as the title: the name, else the device id.
 *
 * Returns: (transfer full): the label
 */
gchar *
lattice_device_dup_label(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), NULL);
	return g_strdup(self->display_name != NULL ? self->display_name : self->device_id);
}

/**
 * lattice_device_get_last_seen:
 * @self: a #LatticeDevice
 *
 * Returns: when the session was last active (ms since the epoch), or 0
 */
gint64
lattice_device_get_last_seen(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), 0);
	return self->last_seen;
}

/**
 * lattice_device_get_verified:
 * @self: a #LatticeDevice
 *
 * Returns: whether the session is verified (locally or by cross-signing)
 */
gboolean
lattice_device_get_verified(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), FALSE);
	return self->verified;
}

/**
 * lattice_device_get_locally_verified:
 * @self: a #LatticeDevice
 *
 * Returns: whether this session verified it itself (SAS, QR)
 */
gboolean
lattice_device_get_locally_verified(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), FALSE);
	return self->locally_verified;
}

/**
 * lattice_device_get_blocked:
 * @self: a #LatticeDevice
 *
 * Returns: whether the session is blocked
 */
gboolean
lattice_device_get_blocked(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), FALSE);
	return self->blocked;
}

/**
 * lattice_device_get_is_current:
 * @self: a #LatticeDevice
 *
 * Returns: whether this is the session lattice runs in
 */
gboolean
lattice_device_get_is_current(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), FALSE);
	return self->is_current;
}

/**
 * lattice_device_get_has_keys:
 * @self: a #LatticeDevice
 *
 * Returns: whether the session published encryption keys (one without
 *   them cannot be verified or read encrypted messages)
 */
gboolean
lattice_device_get_has_keys(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), FALSE);
	return self->has_keys;
}

/**
 * lattice_device_get_fingerprint:
 * @self: a #LatticeDevice
 *
 * Returns: (nullable): the public Ed25519 key in groups of four, or %NULL
 */
const gchar *
lattice_device_get_fingerprint(
	LatticeDevice *self
){
	g_return_val_if_fail(LATTICE_IS_DEVICE(self), NULL);
	return self->fingerprint;
}
