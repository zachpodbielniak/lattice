/* lattice-call-participant.c - one person (device) in a call
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a call tile draws: who (the room member's display name and
 * avatar, never the SFU's self-declared name), whether they send audio
 * and video, mute and speaking state, whether their media is end-to-end
 * encrypted and how far their device is trusted.
 *
 * Video frames.  The call sources decode video into RGBA buffers (an
 * appsink on GStreamer's streaming thread).  push_frame_internal() keeps
 * only the newest frame under a lock and schedules ONE idle on the main
 * context, which emits ::frame; a frontend then copies the frame into its
 * toolkit (a GdkMemoryTexture, say) with lattice_call_participant_get_frame().
 * Slow frontends therefore drop frames instead of queueing them.  Frames
 * larger than LATTICE_CALL_MAX_FRAME_SIDE per side, or whose buffer is
 * shorter than stride * height, are refused: the sender is a stranger.
 *
 * Screen sharing.  A participant who shares a screen has a second frame
 * slot, filled and drawn the same way (::screen-frame,
 * lattice_call_participant_get_screen_frame()); the camera slot never
 * carries a shared screen.
 */

#include "lattice.h"
#include "call/lattice-call-private.h"

/* One video picture: the newest frame of a stream (under frame_lock). */
typedef struct
{
	GBytes *bytes;
	guint   width;
	guint   height;
	guint   stride;
	guint   idle;    /* an emission is scheduled */
} FrameSlot;

enum
{
	SLOT_CAMERA,
	SLOT_SCREEN
};

/**
 * LatticeCallParticipant:
 *
 * One device in a call, as a tile shows it.
 */
struct _LatticeCallParticipant
{
	GObject            parent_instance;

	gchar             *key;          /* identity within the call */
	gchar             *user_id;
	gchar             *device_id;
	gchar             *display_name;
	gchar             *avatar_mxc;
	gboolean           is_local;
	gboolean           has_audio;
	gboolean           has_video;
	gboolean           audio_muted;
	gboolean           video_muted;
	gboolean           speaking;
	gboolean           encrypted;
	gboolean           has_screen_share;
	LatticeTrustLevel  trust;

	GMutex             frame_lock;   /* guards both slots */
	FrameSlot          slots[2];     /* SLOT_CAMERA, SLOT_SCREEN */
};

G_DEFINE_FINAL_TYPE(LatticeCallParticipant, lattice_call_participant, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_USER_ID,
	PROP_DEVICE_ID,
	PROP_DISPLAY_NAME,
	PROP_AVATAR_MXC,
	PROP_IS_LOCAL,
	PROP_HAS_AUDIO,
	PROP_HAS_VIDEO,
	PROP_AUDIO_MUTED,
	PROP_VIDEO_MUTED,
	PROP_SPEAKING,
	PROP_ENCRYPTED,
	PROP_TRUST,
	PROP_HAS_FRAME,
	PROP_HAS_SCREEN_SHARE,
	PROP_HAS_SCREEN_FRAME,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_FRAME,
	SIGNAL_SCREEN_FRAME,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_call_participant_dispose(
	GObject *object
){
	LatticeCallParticipant *self;
	guint i;

	self = LATTICE_CALL_PARTICIPANT(object);
	g_mutex_lock(&self->frame_lock);
	for (i = 0; i < G_N_ELEMENTS(self->slots); i++)
	{
		if (self->slots[i].idle != 0)
		{
			g_source_remove(self->slots[i].idle);
			self->slots[i].idle = 0;
		}
		g_clear_pointer(&self->slots[i].bytes, g_bytes_unref);
	}
	g_mutex_unlock(&self->frame_lock);
	G_OBJECT_CLASS(lattice_call_participant_parent_class)->dispose(object);
}

static void
lattice_call_participant_finalize(
	GObject *object
){
	LatticeCallParticipant *self;

	self = LATTICE_CALL_PARTICIPANT(object);
	g_free(self->key);
	g_free(self->user_id);
	g_free(self->device_id);
	g_free(self->display_name);
	g_free(self->avatar_mxc);
	g_mutex_clear(&self->frame_lock);
	G_OBJECT_CLASS(lattice_call_participant_parent_class)->finalize(object);
}

static void
lattice_call_participant_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeCallParticipant *self;

	self = LATTICE_CALL_PARTICIPANT(object);
	switch (prop_id)
	{
	case PROP_USER_ID:      g_value_set_string(value, self->user_id); break;
	case PROP_DEVICE_ID:    g_value_set_string(value, self->device_id); break;
	case PROP_DISPLAY_NAME: g_value_set_string(value, self->display_name); break;
	case PROP_AVATAR_MXC:   g_value_set_string(value, self->avatar_mxc); break;
	case PROP_IS_LOCAL:     g_value_set_boolean(value, self->is_local); break;
	case PROP_HAS_AUDIO:    g_value_set_boolean(value, self->has_audio); break;
	case PROP_HAS_VIDEO:    g_value_set_boolean(value, self->has_video); break;
	case PROP_AUDIO_MUTED:  g_value_set_boolean(value, self->audio_muted); break;
	case PROP_VIDEO_MUTED:  g_value_set_boolean(value, self->video_muted); break;
	case PROP_SPEAKING:     g_value_set_boolean(value, self->speaking); break;
	case PROP_ENCRYPTED:    g_value_set_boolean(value, self->encrypted); break;
	case PROP_TRUST:        g_value_set_enum(value, self->trust); break;
	case PROP_HAS_FRAME:    g_value_set_boolean(value, lattice_call_participant_get_has_frame(self)); break;
	case PROP_HAS_SCREEN_SHARE: g_value_set_boolean(value, self->has_screen_share); break;
	case PROP_HAS_SCREEN_FRAME:
		g_value_set_boolean(value, lattice_call_participant_get_has_screen_frame(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_call_participant_class_init(
	LatticeCallParticipantClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_call_participant_dispose;
	object_class->finalize = lattice_call_participant_finalize;
	object_class->get_property = lattice_call_participant_get_property;

	/**
	 * LatticeCallParticipant:user-id:
	 *
	 * The Matrix user id.
	 */
	props[PROP_USER_ID] = g_param_spec_string("user-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeCallParticipant:device-id:
	 *
	 * The device id, when the call names one.
	 */
	props[PROP_DEVICE_ID] = g_param_spec_string("device-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeCallParticipant:display-name:
	 *
	 * The room member's display name (else the user id), one clean line.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL, ro);
	/**
	 * LatticeCallParticipant:avatar-mxc:
	 *
	 * The member's avatar (`mxc://` only), or %NULL.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL, ro);
	/**
	 * LatticeCallParticipant:is-local:
	 *
	 * Whether this is this session (the preview tile).
	 */
	props[PROP_IS_LOCAL] = g_param_spec_boolean("is-local", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:has-audio:
	 *
	 * Whether they publish a microphone track.
	 */
	props[PROP_HAS_AUDIO] = g_param_spec_boolean("has-audio", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:has-video:
	 *
	 * Whether they publish a camera track.
	 */
	props[PROP_HAS_VIDEO] = g_param_spec_boolean("has-video", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:audio-muted:
	 *
	 * Whether their microphone is muted (or absent).
	 */
	props[PROP_AUDIO_MUTED] = g_param_spec_boolean("audio-muted", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:video-muted:
	 *
	 * Whether their camera is off (or absent).
	 */
	props[PROP_VIDEO_MUTED] = g_param_spec_boolean("video-muted", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:speaking:
	 *
	 * Whether they are speaking now.
	 */
	props[PROP_SPEAKING] = g_param_spec_boolean("speaking", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:encrypted:
	 *
	 * Whether this session holds their media key (their media is
	 * end-to-end encrypted to us).
	 */
	props[PROP_ENCRYPTED] = g_param_spec_boolean("encrypted", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:trust:
	 *
	 * How far their device is trusted: %LATTICE_TRUST_LEVEL_VERIFIED only
	 * when matrix-glib reports the device verified; none in an
	 * unencrypted call.
	 */
	props[PROP_TRUST] = g_param_spec_enum("trust", NULL, NULL, LATTICE_TYPE_TRUST_LEVEL, LATTICE_TRUST_LEVEL_NONE,
	                                      ro);
	/**
	 * LatticeCallParticipant:has-frame:
	 *
	 * Whether a video frame is available (lattice_call_participant_get_frame()).
	 */
	props[PROP_HAS_FRAME] = g_param_spec_boolean("has-frame", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:has-screen-share:
	 *
	 * Whether they share a screen or window (for this session: whether we
	 * do).
	 */
	props[PROP_HAS_SCREEN_SHARE] = g_param_spec_boolean("has-screen-share", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCallParticipant:has-screen-frame:
	 *
	 * Whether a frame of their shared screen is available
	 * (lattice_call_participant_get_screen_frame()).
	 */
	props[PROP_HAS_SCREEN_FRAME] = g_param_spec_boolean("has-screen-frame", NULL, NULL, FALSE, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeCallParticipant::frame:
	 * @self: the participant
	 *
	 * A new video frame is ready (emitted on the main context, at most
	 * once per frame the frontend can keep up with).
	 */
	signals[SIGNAL_FRAME] = g_signal_new("frame", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                     G_TYPE_NONE, 0);
	/**
	 * LatticeCallParticipant::screen-frame:
	 * @self: the participant
	 *
	 * A new frame of their shared screen is ready, or the share stopped
	 * (emitted on the main context, as ::frame is).
	 */
	signals[SIGNAL_SCREEN_FRAME] = g_signal_new("screen-frame", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                            NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_call_participant_init(
	LatticeCallParticipant *self
){
	g_mutex_init(&self->frame_lock);
	self->audio_muted = TRUE;
	self->video_muted = TRUE;
}

/* ── internal ────────────────────────────────────────────────────────── */

LatticeCallParticipant *
lattice_call_participant_new_internal(
	const gchar *key,
	const gchar *user_id,
	const gchar *device_id,
	gboolean     is_local
){
	LatticeCallParticipant *self;

	self = g_object_new(LATTICE_TYPE_CALL_PARTICIPANT, NULL);
	self->key = g_strdup(key);
	self->user_id = lattice_call_clean_name_internal(user_id != NULL ? user_id : "");
	self->device_id = (device_id != NULL) ? lattice_call_clean_name_internal(device_id) : NULL;
	self->display_name = g_strdup(self->user_id);
	self->is_local = is_local;
	return self;
}

const gchar *
lattice_call_participant_get_key_internal(
	LatticeCallParticipant *self
){
	return self->key;
}

/* Sets one boolean property, notifying only on change. */
static void
set_flag(
	LatticeCallParticipant *self,
	gboolean               *field,
	gboolean                value,
	guint                   prop
){
	value = value != FALSE;
	if (*field == value)
		return;
	*field = value;
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
}

void
lattice_call_participant_set_profile_internal(
	LatticeCallParticipant *self,
	const gchar            *display_name,
	const gchar            *avatar_mxc
){
	g_autofree gchar *name = NULL;

	name = lattice_call_clean_name_internal((display_name != NULL && *display_name != '\0') ? display_name
	                                                                                        : self->user_id);
	if (g_strcmp0(name, self->display_name) != 0)
	{
		g_free(self->display_name);
		self->display_name = g_steal_pointer(&name);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_DISPLAY_NAME]);
	}
	/* avatars are mxc:// only: never a URL that leaks our address */
	if (avatar_mxc != NULL && !g_str_has_prefix(avatar_mxc, "mxc://"))
		avatar_mxc = NULL;
	if (g_strcmp0(avatar_mxc, self->avatar_mxc) != 0)
	{
		g_free(self->avatar_mxc);
		self->avatar_mxc = g_strdup(avatar_mxc);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_AVATAR_MXC]);
	}
}

void
lattice_call_participant_set_media_internal(
	LatticeCallParticipant *self,
	gboolean                has_audio,
	gboolean                has_video,
	gboolean                audio_muted,
	gboolean                video_muted,
	gboolean                encrypted
){
	g_object_freeze_notify(G_OBJECT(self));
	set_flag(self, &self->has_audio, has_audio, PROP_HAS_AUDIO);
	set_flag(self, &self->has_video, has_video, PROP_HAS_VIDEO);
	set_flag(self, &self->audio_muted, audio_muted || !has_audio, PROP_AUDIO_MUTED);
	set_flag(self, &self->video_muted, video_muted || !has_video, PROP_VIDEO_MUTED);
	set_flag(self, &self->encrypted, encrypted, PROP_ENCRYPTED);
	g_object_thaw_notify(G_OBJECT(self));
	/* a stopped camera keeps no stale picture */
	if (self->video_muted)
		lattice_call_participant_clear_frame_internal(self);
}

void
lattice_call_participant_set_speaking_internal(
	LatticeCallParticipant *self,
	gboolean                speaking
){
	set_flag(self, &self->speaking, speaking, PROP_SPEAKING);
}

void
lattice_call_participant_set_trust_internal(
	LatticeCallParticipant *self,
	LatticeTrustLevel       trust
){
	if (self->trust == trust)
		return;
	self->trust = trust;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TRUST]);
}

/* The scheduled main-context half of push_frame: one ::frame (or
 * ::screen-frame) per batch. */
static gboolean
emit_slot(
	LatticeCallParticipant *self,
	guint                   slot
){
	gboolean first;

	g_mutex_lock(&self->frame_lock);
	self->slots[slot].idle = 0;
	first = self->slots[slot].bytes != NULL;
	g_mutex_unlock(&self->frame_lock);
	if (first)
	{
		g_object_notify_by_pspec(G_OBJECT(self), props[slot == SLOT_SCREEN ? PROP_HAS_SCREEN_FRAME : PROP_HAS_FRAME]);
		g_signal_emit(self, signals[slot == SLOT_SCREEN ? SIGNAL_SCREEN_FRAME : SIGNAL_FRAME], 0);
	}
	return G_SOURCE_REMOVE;
}

static gboolean
emit_frame(
	gpointer user_data
){
	return emit_slot(LATTICE_CALL_PARTICIPANT(user_data), SLOT_CAMERA);
}

static gboolean
emit_screen_frame(
	gpointer user_data
){
	return emit_slot(LATTICE_CALL_PARTICIPANT(user_data), SLOT_SCREEN);
}

/* Any thread: keeps @rgba in @slot when its geometry is sane. */
static gboolean
push_slot(
	LatticeCallParticipant *self,
	guint                   slot,
	GBytes                 *rgba,
	guint                   width,
	guint                   height,
	guint                   stride
){
	FrameSlot *s;
	gsize size;

	if (rgba == NULL || width == 0 || height == 0 || width > LATTICE_CALL_MAX_FRAME_SIDE ||
	    height > LATTICE_CALL_MAX_FRAME_SIDE || stride < width * 4)
		return FALSE;
	size = g_bytes_get_size(rgba);
	if ((guint64)stride * height > size)
		return FALSE;
	g_mutex_lock(&self->frame_lock);
	s = &self->slots[slot];
	g_clear_pointer(&s->bytes, g_bytes_unref);
	s->bytes = g_bytes_ref(rgba);
	s->width = width;
	s->height = height;
	s->stride = stride;
	if (s->idle == 0)
		s->idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, slot == SLOT_SCREEN ? emit_screen_frame : emit_frame,
		                          g_object_ref(self), g_object_unref);
	g_mutex_unlock(&self->frame_lock);
	return TRUE;
}

static void
clear_slot(
	LatticeCallParticipant *self,
	guint                   slot
){
	gboolean had;

	g_mutex_lock(&self->frame_lock);
	had = self->slots[slot].bytes != NULL;
	g_clear_pointer(&self->slots[slot].bytes, g_bytes_unref);
	g_mutex_unlock(&self->frame_lock);
	if (had)
	{
		g_object_notify_by_pspec(G_OBJECT(self), props[slot == SLOT_SCREEN ? PROP_HAS_SCREEN_FRAME : PROP_HAS_FRAME]);
		g_signal_emit(self, signals[slot == SLOT_SCREEN ? SIGNAL_SCREEN_FRAME : SIGNAL_FRAME], 0);
	}
}

/*
 * lattice_call_participant_push_frame_internal:
 *
 * Any thread.  Keeps @rgba (a ref is taken) as the newest camera frame
 * when its geometry is sane, and schedules a ::frame emission unless one
 * is already pending.  Returns FALSE for a refused frame.
 */
gboolean
lattice_call_participant_push_frame_internal(
	LatticeCallParticipant *self,
	GBytes                 *rgba,
	guint                   width,
	guint                   height,
	guint                   stride
){
	return push_slot(self, SLOT_CAMERA, rgba, width, height, stride);
}

void
lattice_call_participant_clear_frame_internal(
	LatticeCallParticipant *self
){
	clear_slot(self, SLOT_CAMERA);
}

/* As push_frame_internal(), for the shared screen (::screen-frame); a
 * frame arriving while the participant is not sharing is refused. */
gboolean
lattice_call_participant_push_screen_frame_internal(
	LatticeCallParticipant *self,
	GBytes                 *rgba,
	guint                   width,
	guint                   height,
	guint                   stride
){
	if (!g_atomic_int_get(&self->has_screen_share))
		return FALSE;
	return push_slot(self, SLOT_SCREEN, rgba, width, height, stride);
}

void
lattice_call_participant_clear_screen_frame_internal(
	LatticeCallParticipant *self
){
	clear_slot(self, SLOT_SCREEN);
}

/* Main context: whether they share a screen; stopping drops the picture. */
void
lattice_call_participant_set_screen_share_internal(
	LatticeCallParticipant *self,
	gboolean                sharing
){
	sharing = sharing != FALSE;
	if (self->has_screen_share == sharing)
		return;
	g_atomic_int_set(&self->has_screen_share, sharing);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_SCREEN_SHARE]);
	if (!sharing)
		clear_slot(self, SLOT_SCREEN);
}

/* A reference to @slot's frame and its geometry. */
static GBytes *
get_slot(
	LatticeCallParticipant *self,
	guint                   slot,
	guint                  *width,
	guint                  *height,
	guint                  *stride
){
	GBytes *frame;

	g_mutex_lock(&self->frame_lock);
	frame = (self->slots[slot].bytes != NULL) ? g_bytes_ref(self->slots[slot].bytes) : NULL;
	if (width != NULL)
		*width = self->slots[slot].width;
	if (height != NULL)
		*height = self->slots[slot].height;
	if (stride != NULL)
		*stride = self->slots[slot].stride;
	g_mutex_unlock(&self->frame_lock);
	return frame;
}

/* ── public ──────────────────────────────────────────────────────────── */

/**
 * lattice_call_participant_get_user_id:
 * @self: a #LatticeCallParticipant
 *
 * Returns: (transfer none): the Matrix user id
 */
const gchar *
lattice_call_participant_get_user_id(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return self->user_id;
}

/**
 * lattice_call_participant_get_device_id:
 * @self: a #LatticeCallParticipant
 *
 * Returns: (transfer none) (nullable): the device id, if known
 */
const gchar *
lattice_call_participant_get_device_id(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return self->device_id;
}

/**
 * lattice_call_participant_get_display_name:
 * @self: a #LatticeCallParticipant
 *
 * Returns: (transfer none): the display name, one line of plain text
 */
const gchar *
lattice_call_participant_get_display_name(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return self->display_name;
}

/**
 * lattice_call_participant_get_avatar_mxc:
 * @self: a #LatticeCallParticipant
 *
 * Returns: (transfer none) (nullable): the avatar's `mxc://` URI
 */
const gchar *
lattice_call_participant_get_avatar_mxc(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_call_participant_get_is_local:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether this is this session
 */
gboolean
lattice_call_participant_get_is_local(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->is_local;
}

/**
 * lattice_call_participant_get_has_audio:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether they publish a microphone track
 */
gboolean
lattice_call_participant_get_has_audio(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->has_audio;
}

/**
 * lattice_call_participant_get_has_video:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether they publish a camera track
 */
gboolean
lattice_call_participant_get_has_video(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->has_video;
}

/**
 * lattice_call_participant_get_audio_muted:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether their microphone is muted or absent
 */
gboolean
lattice_call_participant_get_audio_muted(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), TRUE);
	return self->audio_muted;
}

/**
 * lattice_call_participant_get_video_muted:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether their camera is off or absent
 */
gboolean
lattice_call_participant_get_video_muted(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), TRUE);
	return self->video_muted;
}

/**
 * lattice_call_participant_get_speaking:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether they are speaking now
 */
gboolean
lattice_call_participant_get_speaking(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->speaking;
}

/**
 * lattice_call_participant_get_encrypted:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether their media is end-to-end encrypted to this session
 */
gboolean
lattice_call_participant_get_encrypted(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_call_participant_get_trust:
 * @self: a #LatticeCallParticipant
 *
 * Returns: how far their device is trusted
 */
LatticeTrustLevel
lattice_call_participant_get_trust(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), LATTICE_TRUST_LEVEL_NONE);
	return self->trust;
}

/**
 * lattice_call_participant_get_has_frame:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether a video frame is available
 */
gboolean
lattice_call_participant_get_has_frame(
	LatticeCallParticipant *self
){
	gboolean has;

	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	g_mutex_lock(&self->frame_lock);
	has = self->slots[SLOT_CAMERA].bytes != NULL;
	g_mutex_unlock(&self->frame_lock);
	return has;
}

/**
 * lattice_call_participant_get_frame:
 * @self: a #LatticeCallParticipant
 * @width: (out) (optional): the frame width in pixels
 * @height: (out) (optional): the frame height in pixels
 * @stride: (out) (optional): bytes per row (at least 4 * @width)
 *
 * The newest video frame: RGBA, 8 bits per channel, rows @stride bytes
 * apart, at least @stride * @height bytes.  Toolkit-free: a GTK frontend
 * wraps it in a GdkMemoryTexture.
 *
 * Returns: (transfer full) (nullable): the frame, or %NULL without one
 */
GBytes *
lattice_call_participant_get_frame(
	LatticeCallParticipant *self,
	guint                  *width,
	guint                  *height,
	guint                  *stride
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return get_slot(self, SLOT_CAMERA, width, height, stride);
}

/**
 * lattice_call_participant_get_has_screen_share:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether they share a screen or window (for this session's own
 *   tile: whether we do)
 */
gboolean
lattice_call_participant_get_has_screen_share(
	LatticeCallParticipant *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	return self->has_screen_share;
}

/**
 * lattice_call_participant_get_has_screen_frame:
 * @self: a #LatticeCallParticipant
 *
 * Returns: whether a frame of their shared screen is available
 */
gboolean
lattice_call_participant_get_has_screen_frame(
	LatticeCallParticipant *self
){
	gboolean has;

	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), FALSE);
	g_mutex_lock(&self->frame_lock);
	has = self->slots[SLOT_SCREEN].bytes != NULL;
	g_mutex_unlock(&self->frame_lock);
	return has;
}

/**
 * lattice_call_participant_get_screen_frame:
 * @self: a #LatticeCallParticipant
 * @width: (out) (optional): the frame width in pixels
 * @height: (out) (optional): the frame height in pixels
 * @stride: (out) (optional): bytes per row (at least 4 * @width)
 *
 * The newest frame of their shared screen, in the layout of
 * lattice_call_participant_get_frame() (RGBA, at most
 * %LATTICE_CALL_MAX_FRAME_SIDE per side).
 *
 * Returns: (transfer full) (nullable): the frame, or %NULL without one
 */
GBytes *
lattice_call_participant_get_screen_frame(
	LatticeCallParticipant *self,
	guint                  *width,
	guint                  *height,
	guint                  *stride
){
	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	return get_slot(self, SLOT_SCREEN, width, height, stride);
}

/**
 * lattice_call_participant_dup_status:
 * @self: a #LatticeCallParticipant
 *
 * A short plain-text status for terminals and tooltips: "speaking",
 * "muted", "camera on", "sharing screen" joined with " · ", or an empty
 * string.
 *
 * Returns: (transfer full): the status
 */
gchar *
lattice_call_participant_dup_status(
	LatticeCallParticipant *self
){
	GString *out;

	g_return_val_if_fail(LATTICE_IS_CALL_PARTICIPANT(self), NULL);
	out = g_string_new(NULL);
	if (self->speaking && !self->audio_muted)
		g_string_append(out, "speaking");
	if (self->audio_muted)
		g_string_append(out, "muted");
	if (self->has_video && !self->video_muted)
		g_string_append_printf(out, "%scamera on", out->len > 0 ? " \xc2\xb7 " : "");
	if (self->has_screen_share)
		g_string_append_printf(out, "%ssharing screen", out->len > 0 ? " \xc2\xb7 " : "");
	if (self->trust == LATTICE_TRUST_LEVEL_UNVERIFIED)
		g_string_append_printf(out, "%sunverified", out->len > 0 ? " \xc2\xb7 " : "");
	return g_string_free(out, FALSE);
}
