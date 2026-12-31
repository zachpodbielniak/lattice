/* lattice-call.c - a room's MatrixRTC call as the frontends draw it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One LatticeCall per room, made by the account's bridge (or the demo)
 * and kept while the room is.  It is what both frontends draw: the room
 * header's call buttons, the "call in progress" banner, the incoming-call
 * prompt, the in-call grid, the terminal's status line.  Every decision
 * lives here or in the sources (docs/calls/index.org):
 *
 *   availability   CALLS=1 build, calls.enabled, a joined room
 *   encryption     a call in an encrypted room is end-to-end encrypted;
 *                  when this session cannot encrypt (no crypto machine
 *                  yet) joining is refused (LATTICE_ERROR_DENIED) unless
 *                  calls.allow_unencrypted (a SECURITY option) is on, and
 *                  then needs a per-call confirmation
 *                  (LATTICE_ERROR_NEEDS_CONFIRMATION until
 *                  lattice_call_confirm_unencrypted())
 *   call server    a legacy call whose oldest member names another JWT
 *                  service (MSC4143 oldest_membership) is joined through
 *                  it only after the user agreed, per call
 *                  (LATTICE_ERROR_NEEDS_CONFIRMATION naming the host until
 *                  lattice_call_confirm_call_server(), or
 *                  lattice_call_use_own_call_server() to stay on ours):
 *                  that service learns the user's Matrix ID
 *   proxy          a call's sound and pictures cannot go through
 *                  matrix.proxy; with one set a call with media is joined
 *                  only after the user agreed, per call, that it connects
 *                  directly (LATTICE_ERROR_NEEDS_CONFIRMATION until
 *                  lattice_call_confirm_direct_media())
 *   hanging up     wins over every step of a join that is still under way:
 *                  the microphone and the camera never open afterwards
 *   one call       at most one joined call per process
 *                  (LATTICE_ERROR_CONFLICT)
 *   camera         never on by itself: a video join turns it on because
 *                  the user asked for video; accepting a ring turns it on
 *                  only with calls.default_camera_on
 *   ringing        a live MSC4075 ring for us rings for at most
 *                  calls.ring_timeout seconds (and never past the ring's
 *                  own lifetime), then counts as missed
 *   screen share   only while connected with media, only when the user
 *                  asks (the desktop's portal shows its picker every
 *                  time; the demo shares a test pattern); a remote
 *                  share is shown large (lattice_call_get_presenter())
 *   commands       /call /videocall /hangup /mute /camera /screenshare
 *                  /answer /decline
 */

#include "lattice.h"
#include "call/lattice-call-private.h"
#include "call/lattice-screen-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#ifdef LATTICE_HAVE_CALLS
#include <gst/gst.h>
#endif

#include <string.h>

/* The one joined call in this process (a weak pointer), or NULL. */
static LatticeCall *joined_call;

/* In a client of the daemon: the call the daemon is in. */
static LatticeCall *joined_remote;

static const GEnumValue state_values[] = {
	{ LATTICE_CALL_STATE_IDLE, "LATTICE_CALL_STATE_IDLE", "idle" },
	{ LATTICE_CALL_STATE_CONNECTING, "LATTICE_CALL_STATE_CONNECTING", "connecting" },
	{ LATTICE_CALL_STATE_CONNECTED, "LATTICE_CALL_STATE_CONNECTED", "connected" },
	{ LATTICE_CALL_STATE_RECONNECTING, "LATTICE_CALL_STATE_RECONNECTING", "reconnecting" },
	{ LATTICE_CALL_STATE_ENDED, "LATTICE_CALL_STATE_ENDED", "ended" },
	{ LATTICE_CALL_STATE_FAILED, "LATTICE_CALL_STATE_FAILED", "failed" },
	{ 0, NULL, NULL }
};

static const GEnumValue intent_values[] = {
	{ LATTICE_CALL_INTENT_AUDIO, "LATTICE_CALL_INTENT_AUDIO", "audio" },
	{ LATTICE_CALL_INTENT_VIDEO, "LATTICE_CALL_INTENT_VIDEO", "video" },
	{ 0, NULL, NULL }
};

GType
lattice_call_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCallState"), state_values));
	return id;
}

GType
lattice_call_intent_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCallIntent"), intent_values));
	return id;
}

/**
 * LatticeCall:
 *
 * A room's call: whether one is going on, whether it rings for us, and
 * this session's part in it.
 */
G_DEFINE_FINAL_TYPE(LatticeCall, lattice_call, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_STATE,
	PROP_JOINED,
	PROP_INTENT,
	PROP_ERROR_MESSAGE,
	PROP_ONGOING,
	PROP_RINGING,
	PROP_CALLER_NAME,
	PROP_ENCRYPTED,
	PROP_MICROPHONE_MUTED,
	PROP_CAMERA_ENABLED,
	PROP_SCREEN_SHARING,
	PROP_RECORDING,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_RECORDING_FINISHED,
	N_CALL_SIGNALS
};

static guint call_signals[N_CALL_SIGNALS];

static void recording_drop(LatticeCall *self);

static void
lattice_call_dispose(
	GObject *object
){
	LatticeCall *self;

	self = LATTICE_CALL(object);
	/* before the shutdown, which would stop it the waiting way */
	recording_drop(self);
	lattice_call_shutdown_internal(self);
	g_clear_weak_pointer(&self->account);
	g_clear_object(&self->participants);
	g_clear_object(&self->microphones);
	g_clear_object(&self->cameras);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lattice_call_parent_class)->dispose(object);
}

static void
lattice_call_finalize(
	GObject *object
){
	LatticeCall *self;

	self = LATTICE_CALL(object);
	g_free(self->remote_unavailable);
	if (joined_call == self)
		joined_call = NULL;
	if (joined_remote == self)
		joined_remote = NULL;
	g_free(self->room_id);
	g_free(self->error_message);
	g_free(self->caller_id);
	g_free(self->caller_name);
	g_free(self->ring_event_id);
	g_free(self->foreign_service);
	g_free(self->foreign_host);
	g_free(self->call_server_confirmed);
	G_OBJECT_CLASS(lattice_call_parent_class)->finalize(object);
}

static void
lattice_call_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeCall *self;

	self = LATTICE_CALL(object);
	switch (prop_id)
	{
	case PROP_ROOM_ID:          g_value_set_string(value, self->room_id); break;
	case PROP_STATE:            g_value_set_enum(value, self->state); break;
	case PROP_JOINED:           g_value_set_boolean(value, lattice_call_get_joined(self)); break;
	case PROP_INTENT:           g_value_set_enum(value, self->intent); break;
	case PROP_ERROR_MESSAGE:    g_value_set_string(value, self->error_message); break;
	case PROP_ONGOING:          g_value_set_boolean(value, self->ongoing); break;
	case PROP_RINGING:          g_value_set_boolean(value, self->ringing); break;
	case PROP_CALLER_NAME:      g_value_set_string(value, self->caller_name); break;
	case PROP_ENCRYPTED:        g_value_set_boolean(value, self->encrypted); break;
	case PROP_MICROPHONE_MUTED: g_value_set_boolean(value, self->mic_muted); break;
	case PROP_CAMERA_ENABLED:   g_value_set_boolean(value, self->camera_enabled); break;
	case PROP_SCREEN_SHARING:   g_value_set_boolean(value, self->screen_sharing); break;
	case PROP_RECORDING:        g_value_set_boolean(value, self->recorder != NULL); break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_call_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeCall *self;

	self = LATTICE_CALL(object);
	switch (prop_id)
	{
	case PROP_MICROPHONE_MUTED:
		lattice_call_set_microphone_muted(self, g_value_get_boolean(value));
		break;
	case PROP_CAMERA_ENABLED:
		lattice_call_set_camera_enabled(self, g_value_get_boolean(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_call_class_init(
	LatticeCallClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;
	const GParamFlags rw = G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_call_dispose;
	object_class->finalize = lattice_call_finalize;
	object_class->get_property = lattice_call_get_property;
	object_class->set_property = lattice_call_set_property;

	/**
	 * LatticeCall:room-id:
	 *
	 * The room this call belongs to.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeCall:state:
	 *
	 * This session's part in the call.
	 */
	props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, LATTICE_TYPE_CALL_STATE, LATTICE_CALL_STATE_IDLE, ro);
	/**
	 * LatticeCall:joined:
	 *
	 * Whether this session is in the call (connecting, connected or
	 * reconnecting).
	 */
	props[PROP_JOINED] = g_param_spec_boolean("joined", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCall:intent:
	 *
	 * Voice or video, as last joined.
	 */
	props[PROP_INTENT] = g_param_spec_enum("intent", NULL, NULL, LATTICE_TYPE_CALL_INTENT,
	                                       LATTICE_CALL_INTENT_AUDIO, ro);
	/**
	 * LatticeCall:error-message:
	 *
	 * Why the call failed (plain text, no secrets), or %NULL.
	 */
	props[PROP_ERROR_MESSAGE] = g_param_spec_string("error-message", NULL, NULL, NULL, ro);
	/**
	 * LatticeCall:ongoing:
	 *
	 * Whether someone else is in the room's call.
	 */
	props[PROP_ONGOING] = g_param_spec_boolean("ongoing", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCall:ringing:
	 *
	 * Whether an incoming call rings for us now.
	 */
	props[PROP_RINGING] = g_param_spec_boolean("ringing", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCall:caller-name:
	 *
	 * Who rings (display name, one clean line), or %NULL.
	 */
	props[PROP_CALLER_NAME] = g_param_spec_string("caller-name", NULL, NULL, NULL, ro);
	/**
	 * LatticeCall:encrypted:
	 *
	 * Whether the call is (or, before joining, would be) end-to-end
	 * encrypted.
	 */
	props[PROP_ENCRYPTED] = g_param_spec_boolean("encrypted", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCall:microphone-muted:
	 *
	 * Whether this session's microphone is muted.
	 */
	props[PROP_MICROPHONE_MUTED] = g_param_spec_boolean("microphone-muted", NULL, NULL, FALSE, rw);
	/**
	 * LatticeCall:camera-enabled:
	 *
	 * Whether this session's camera sends (video calls only).
	 */
	props[PROP_CAMERA_ENABLED] = g_param_spec_boolean("camera-enabled", NULL, NULL, FALSE, rw);
	/**
	 * LatticeCall:screen-sharing:
	 *
	 * Whether this session shares a screen or window in the call
	 * (lattice_call_set_screen_share_enabled_async()).
	 */
	props[PROP_SCREEN_SHARING] = g_param_spec_boolean("screen-sharing", NULL, NULL, FALSE, ro);
	/**
	 * LatticeCall:recording:
	 *
	 * Whether this session is recording the call's audio for AI call
	 * notes (lattice_call_start_recording_async()).  Frontends show it
	 * plainly while it is %TRUE.
	 */
	props[PROP_RECORDING] = g_param_spec_boolean("recording", NULL, NULL, FALSE, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeCall::recording-finished:
	 * @self: the call
	 * @path: (nullable): the finished recording (a WAV file in a private
	 *   directory), or %NULL when it failed
	 * @message: (nullable): why it failed, or %NULL
	 *
	 * A recording ended: stopped, the call left, or the length limit
	 * (ai.transcribe.max_minutes) reached.  A handler that keeps the file
	 * takes its directory with lattice_call_take_recording_dir(); one
	 * nobody takes is wiped once the signal returns.
	 */
	call_signals[SIGNAL_RECORDING_FINISHED] = g_signal_new("recording-finished", G_TYPE_FROM_CLASS(klass),
	                                                       G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
	                                                       G_TYPE_STRING, G_TYPE_STRING);
}

static void
lattice_call_init(
	LatticeCall *self
){
	self->participants = g_list_store_new(LATTICE_TYPE_CALL_PARTICIPANT);
	self->media_enabled = TRUE;
}

/* ── internal ────────────────────────────────────────────────────────── */

LatticeCall *
lattice_call_new_internal(
	const gchar   *room_id,
	LatticeConfig *config,
	gboolean       room_encrypted,
	gboolean       is_direct
){
	LatticeCall *self;

	self = g_object_new(LATTICE_TYPE_CALL, NULL);
	self->room_id = g_strdup(room_id);
	self->config = (config != NULL) ? g_object_ref(config) : lattice_config_new();
	self->room_encrypted = room_encrypted;
	self->encrypted = room_encrypted;
	self->is_direct = is_direct;
	return self;
}

/* One line of untrusted text, bounded. */
gchar *
lattice_call_clean_name_internal(
	const gchar *text
){
	return lattice_convert_clean_line(text != NULL ? text : "", LATTICE_CALL_NAME_MAX);
}

static gboolean
state_is_joined(
	LatticeCallState state
){
	return state == LATTICE_CALL_STATE_CONNECTING || state == LATTICE_CALL_STATE_CONNECTED ||
	       state == LATTICE_CALL_STATE_RECONNECTING;
}

/* Every per-call answer the user gave is forgotten. */
void
lattice_call_forget_consent_internal(
	LatticeCall *self
){
	self->unencrypted_confirmed = FALSE;
	g_clear_pointer(&self->call_server_confirmed, g_free);
	self->call_server_declined = FALSE;
	self->direct_media_confirmed = FALSE;
}

GError *
lattice_call_join_cancelled_error_internal(void)
{
	return g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Left the call before it was joined");
}

GError *
lattice_call_direct_media_error_internal(void)
{
	return g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
	                           "A proxy is set (matrix.proxy), but the sound and pictures of a call cannot go through it: "
	                           "the call server will see this computer's own IP address. Join and connect directly?");
}

/*
 * lattice_call_service_url_equal_internal:
 *
 * Whether two JWT service URLs name the same service: equal but for
 * trailing slashes (matrix-glib compares them the same way).
 */
gboolean
lattice_call_service_url_equal_internal(
	const gchar *a,
	const gchar *b
){
	gsize la;
	gsize lb;

	if (a == NULL || b == NULL)
		return FALSE;
	la = strlen(a);
	lb = strlen(b);
	while (la > 0 && a[la - 1] == '/')
		la--;
	while (lb > 0 && b[lb - 1] == '/')
		lb--;
	return la == lb && strncmp(a, b, la) == 0;
}

/*
 * lattice_call_set_foreign_service_internal:
 * @service: (nullable): the JWT service the call's oldest member
 *   proposes, when it is not ours; %NULL when there is none, it is ours,
 *   or ours is not known yet
 *
 * Kept with its host (from a room event: cleaned to one short line
 * before anyone shows it).
 */
void
lattice_call_set_foreign_service_internal(
	LatticeCall *self,
	const gchar *service
){
	g_autoptr(GUri) uri = NULL;

	if (g_strcmp0(self->foreign_service, service) == 0)
		return;
	g_clear_pointer(&self->foreign_service, g_free);
	g_clear_pointer(&self->foreign_host, g_free);
	if (service == NULL)
		return;
	uri = g_uri_parse(service, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0')
		return;
	self->foreign_service = g_strdup(service);
	self->foreign_host = lattice_convert_clean_line(g_uri_get_host(uri), LATTICE_CALL_NAME_MAX);
}

/* The call-server question is open: another service is proposed and the
 * user has not answered for it in this call. */
static gboolean
call_server_pending(
	LatticeCall *self
){
	return self->foreign_service != NULL && !self->call_server_declined &&
	       !lattice_call_service_url_equal_internal(self->call_server_confirmed, self->foreign_service);
}

/* The call would carry media and the account has a proxy, which no media
 * can go through, and the user has not agreed to go around it in this call. */
static gboolean
direct_media_pending(
	LatticeCall *self
){
	if (!self->media_enabled || self->direct_media_confirmed || self->demo)
		return FALSE;
	return self->remote ? self->remote_proxied : self->rtc != NULL && lattice_call_rtc_is_proxied(self->rtc);
}

void
lattice_call_set_state_internal(
	LatticeCall      *self,
	LatticeCallState  state,
	const gchar      *error_message
){
	gboolean was_joined;

	was_joined = state_is_joined(self->state);
	g_object_freeze_notify(G_OBJECT(self));
	if (g_strcmp0(self->error_message, error_message) != 0)
	{
		g_free(self->error_message);
		self->error_message = g_strdup(error_message);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ERROR_MESSAGE]);
	}
	if (self->state != state)
	{
		self->state = state;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
	}
	{
		LatticeCall **joined = self->remote ? &joined_remote : &joined_call;

		if (state_is_joined(state))
			*joined = self;
		else if (*joined == self)
			*joined = NULL;
	}
	/* agreeing to an unencrypted call, to another call server (or to
	 * staying on ours) or to going around the proxy holds for that call only: however it ends (left,
	 * or failed), the next join asks again */
	if (state == LATTICE_CALL_STATE_ENDED || state == LATTICE_CALL_STATE_FAILED)
		lattice_call_forget_consent_internal(self);
	/* a share never outlives the call */
	if (!state_is_joined(state) && self->screen_sharing)
	{
		self->screen_sharing = FALSE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SCREEN_SHARING]);
	}
	if (was_joined != state_is_joined(state))
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_JOINED]);
	/* a recording never outlives the call */
	if (!state_is_joined(state) && self->recorder != NULL)
		lattice_call_stop_recording(self);
	g_object_thaw_notify(G_OBJECT(self));
}

void
lattice_call_set_ongoing_internal(
	LatticeCall *self,
	gboolean     ongoing
){
	ongoing = ongoing != FALSE;
	if (self->ongoing == ongoing)
		return;
	self->ongoing = ongoing;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ONGOING]);
	/* the caller hung up before we answered */
	if (!ongoing && self->ringing)
		lattice_call_stop_ringing_internal(self);
}

void
lattice_call_set_encrypted_internal(
	LatticeCall *self,
	gboolean     room_encrypted,
	gboolean     encrypted
){
	self->room_encrypted = room_encrypted;
	if (self->encrypted == (encrypted != FALSE))
		return;
	self->encrypted = encrypted != FALSE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ENCRYPTED]);
}

static gboolean
on_ring_timeout(
	gpointer user_data
){
	LatticeCall *self;

	self = LATTICE_CALL(user_data);
	self->ring_timeout_id = 0;
	lattice_call_stop_ringing_internal(self);
	return G_SOURCE_REMOVE;
}

void
lattice_call_start_ringing_internal(
	LatticeCall       *self,
	const gchar       *caller_id,
	const gchar       *caller_name,
	const gchar       *event_id,
	LatticeCallIntent  intent,
	gint64             expires_in_ms
){
	gint64 timeout_ms;

	/* already in it (another device of ours may have rung), or ringing */
	if (state_is_joined(self->state) || expires_in_ms <= 0)
		return;
	timeout_ms = lattice_config_get_int(self->config, "calls.ring_timeout") * 1000;
	if (timeout_ms <= 0 || timeout_ms > expires_in_ms)
		timeout_ms = expires_in_ms;
	g_free(self->caller_id);
	self->caller_id = lattice_call_clean_name_internal(caller_id);
	g_free(self->caller_name);
	self->caller_name = lattice_call_clean_name_internal((caller_name != NULL && *caller_name != '\0')
	                                                     ? caller_name : caller_id);
	g_free(self->ring_event_id);
	self->ring_event_id = g_strdup(event_id);
	self->ring_intent = intent;
	if (self->ring_timeout_id != 0)
		g_source_remove(self->ring_timeout_id);
	self->ring_timeout_id = g_timeout_add_full(G_PRIORITY_DEFAULT, (guint)timeout_ms, on_ring_timeout,
	                                           g_object_ref(self), g_object_unref);
	g_object_freeze_notify(G_OBJECT(self));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CALLER_NAME]);
	if (!self->ringing)
	{
		self->ringing = TRUE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RINGING]);
	}
	g_object_thaw_notify(G_OBJECT(self));
}

void
lattice_call_stop_ringing_internal(
	LatticeCall *self
){
	if (self->ring_timeout_id != 0)
	{
		g_source_remove(self->ring_timeout_id);
		self->ring_timeout_id = 0;
	}
	if (!self->ringing)
		return;
	self->ringing = FALSE;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RINGING]);
}

void
lattice_call_set_mic_internal(
	LatticeCall *self,
	gboolean     muted
){
	muted = muted != FALSE;
	if (self->mic_muted == muted)
		return;
	self->mic_muted = muted;
#ifdef LATTICE_HAVE_CALLS
	/* what is muted in the call is not recorded either */
	if (self->recorder != NULL)
		lattice_call_recorder_set_mic_muted(self->recorder, muted);
#endif
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_MICROPHONE_MUTED]);
}

void
lattice_call_set_camera_internal(
	LatticeCall *self,
	gboolean     enabled
){
	enabled = enabled != FALSE;
	if (self->camera_enabled == enabled)
		return;
	self->camera_enabled = enabled;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CAMERA_ENABLED]);
}

/* This session's share started or stopped: the property and our tile. */
void
lattice_call_set_screen_sharing_internal(
	LatticeCall *self,
	gboolean     sharing
){
	LatticeCallParticipant *local;

	sharing = sharing != FALSE;
	local = lattice_call_get_local_participant(self);
	if (local != NULL)
		lattice_call_participant_set_screen_share_internal(local, sharing);
	if (self->screen_sharing == sharing)
		return;
	self->screen_sharing = sharing;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SCREEN_SHARING]);
}

/*
 * lattice_call_shutdown_internal:
 *
 * The room is gone or the account signs out: leave a joined call (the
 * server's delayed leave covers us if this cannot finish), stop ringing,
 * drop the sources.  Idempotent.
 */
void
lattice_call_shutdown_internal(
	LatticeCall *self
){
	self->join_epoch++;
	lattice_call_stop_ringing_internal(self);
	if (self->recorder != NULL)
		lattice_call_stop_recording(self);
	if (self->rtc != NULL)
	{
		lattice_call_rtc_free(self->rtc);
		self->rtc = NULL;
	}
	if (self->demo_media != NULL)
	{
		lattice_call_demo_free(self->demo_media);
		self->demo_media = NULL;
	}
	if (state_is_joined(self->state))
		lattice_call_set_state_internal(self, LATTICE_CALL_STATE_ENDED, NULL);
	lattice_call_set_screen_sharing_internal(self, FALSE);
	if (joined_call == self)
		joined_call = NULL;
	if (joined_remote == self)
		joined_remote = NULL;
}

LatticeCall *
lattice_call_get_joined_internal(void)
{
	return joined_remote != NULL ? joined_remote : joined_call;
}

/* ── public: state ───────────────────────────────────────────────────── */

/**
 * lattice_call_is_supported:
 *
 * Whether this liblattice was built with calls (`CALLS=1`: matrix-glib's
 * MatrixRTC library and GStreamer).  Without them every #LatticeCall of
 * a signed-in account is unavailable and joining fails with
 * %LATTICE_ERROR_NOT_SUPPORTED; the offline demo still shows its call.
 *
 * Returns: whether real calls can be made
 */
gboolean
lattice_call_is_supported(void)
{
#ifdef LATTICE_HAVE_CALLS
	return TRUE;
#else
	return FALSE;
#endif
}

/**
 * lattice_call_get_room_id:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_call_get_room_id(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return self->room_id;
}

/**
 * lattice_call_get_unavailable_reason:
 * @self: a #LatticeCall
 *
 * Why calls cannot be made here (for a tooltip or a status line).
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL when they can
 */
const gchar *
lattice_call_get_unavailable_reason(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (self->remote)
		return self->remote_unavailable;
	if (self->demo)
		return NULL;
	if (!lattice_call_is_supported())
		return "This build has no calls (CALLS=0)";
	if (!lattice_config_get_boolean(self->config, "calls.enabled"))
		return "Calls are turned off (calls.enabled)";
	if (self->rtc == NULL)
		return "Calls are not available in this room";
	return NULL;
}

/**
 * lattice_call_get_available:
 * @self: a #LatticeCall
 *
 * Whether the frontends offer call buttons for this room.
 *
 * Returns: whether calls can be made here
 */
gboolean
lattice_call_get_available(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return lattice_call_get_unavailable_reason(self) == NULL;
}

/**
 * lattice_call_get_state:
 * @self: a #LatticeCall
 *
 * Returns: this session's part in the call
 */
LatticeCallState
lattice_call_get_state(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), LATTICE_CALL_STATE_IDLE);
	return self->state;
}

/**
 * lattice_call_get_joined:
 * @self: a #LatticeCall
 *
 * Returns: whether this session is connecting to, in, or reconnecting to
 *   the call
 */
gboolean
lattice_call_get_joined(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return state_is_joined(self->state);
}

/**
 * lattice_call_get_intent:
 * @self: a #LatticeCall
 *
 * Returns: voice or video, as last joined
 */
LatticeCallIntent
lattice_call_get_intent(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), LATTICE_CALL_INTENT_AUDIO);
	return self->intent;
}

/**
 * lattice_call_get_error_message:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none) (nullable): why the call failed, or %NULL
 */
const gchar *
lattice_call_get_error_message(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return self->error_message;
}

/**
 * lattice_call_get_ongoing:
 * @self: a #LatticeCall
 *
 * Returns: whether someone else is in the room's call (the room list's
 *   call icon, the "join call" banner)
 */
gboolean
lattice_call_get_ongoing(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->ongoing;
}

/**
 * lattice_call_get_ringing:
 * @self: a #LatticeCall
 *
 * Returns: whether an incoming call rings for us now
 */
gboolean
lattice_call_get_ringing(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->ringing;
}

/**
 * lattice_call_get_caller_id:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none) (nullable): who rings (user id), or %NULL
 */
const gchar *
lattice_call_get_caller_id(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return self->ringing ? self->caller_id : NULL;
}

/**
 * lattice_call_get_caller_name:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none) (nullable): who rings (display name), or %NULL
 */
const gchar *
lattice_call_get_caller_name(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return self->ringing ? self->caller_name : NULL;
}

/**
 * lattice_call_get_ring_intent:
 * @self: a #LatticeCall
 *
 * Returns: whether the ringing call is a voice or a video call
 */
LatticeCallIntent
lattice_call_get_ring_intent(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), LATTICE_CALL_INTENT_AUDIO);
	return self->ring_intent;
}

/**
 * lattice_call_get_encrypted:
 * @self: a #LatticeCall
 *
 * Returns: whether the call is (or would be) end-to-end encrypted
 */
gboolean
lattice_call_get_encrypted(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_call_get_encryption_label:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none): "End-to-end encrypted", or why not
 */
const gchar *
lattice_call_get_encryption_label(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (self->encrypted)
		return "End-to-end encrypted";
	if (self->room_encrypted)
		return "Not encrypted: this session cannot encrypt calls";
	return "Not encrypted: the room is not encrypted";
}

/**
 * lattice_call_get_participants:
 * @self: a #LatticeCall
 *
 * Who is in the call.  Before joining: the members holding a call
 * membership (no media state).  Joined: every device in the call, this
 * session first, with media, speaking and trust state.
 *
 * Returns: (transfer none): a #GListModel of #LatticeCallParticipant
 */
GListModel *
lattice_call_get_participants(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return G_LIST_MODEL(self->participants);
}

/**
 * lattice_call_get_local_participant:
 * @self: a #LatticeCall
 *
 * Returns: (transfer none) (nullable): this session's tile while joined
 */
LatticeCallParticipant *
lattice_call_get_local_participant(
	LatticeCall *self
){
	g_autoptr(LatticeCallParticipant) first = NULL;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (g_list_model_get_n_items(G_LIST_MODEL(self->participants)) == 0)
		return NULL;
	first = g_list_model_get_item(G_LIST_MODEL(self->participants), 0);
	/* the store keeps its own reference */
	return lattice_call_participant_get_is_local(first) ? first : NULL;
}

/* "Alice", "Alice and Carol", "Alice, Carol and Eve", "Alice, Carol and 2 others". */
static gchar *
names_phrase(
	LatticeCall *self,
	gboolean     skip_local
){
	GPtrArray *names;
	GString *out;
	guint i;
	guint n;
	guint shown;

	names = g_ptr_array_new_with_free_func(g_free);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		if (skip_local && lattice_call_participant_get_is_local(p))
			continue;
		g_ptr_array_add(names, g_strdup(lattice_call_participant_get_display_name(p)));
	}
	out = g_string_new(NULL);
	shown = MIN(names->len, 3u);
	if (names->len > 3)
		shown = 2;
	for (i = 0; i < shown; i++)
	{
		if (i > 0)
			g_string_append(out, (i == shown - 1 && names->len == shown) ? " and " : ", ");
		g_string_append(out, g_ptr_array_index(names, i));
	}
	if (names->len > shown)
		g_string_append_printf(out, " and %u others", names->len - shown);
	g_ptr_array_unref(names);
	return g_string_free(out, FALSE);
}

/**
 * lattice_call_dup_summary:
 * @self: a #LatticeCall
 *
 * One line for a banner: "Alice is calling (video)", "Alice and Carol
 * are in the call", "In the call with Alice", "No call".
 *
 * Returns: (transfer full): the summary, plain text
 */
gchar *
lattice_call_dup_summary(
	LatticeCall *self
){
	g_autofree gchar *names = NULL;
	guint others;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (self->ringing)
		return g_strdup_printf("%s is calling%s", self->caller_name,
		                       self->ring_intent == LATTICE_CALL_INTENT_VIDEO ? " (video)" : "");
	names = names_phrase(self, TRUE);
	others = (*names != '\0') ? 1 : 0;
	if (state_is_joined(self->state))
		return g_strdup_printf("%s%s%s", self->recorder != NULL ? "\xe2\x97\x8f Recording \xc2\xb7 " : "",
		                       others > 0 ? "In the call with " : "In the call, waiting for others",
		                       others > 0 ? names : "");
	if (self->ongoing && others > 0)
	{
		guint n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));

		return g_strdup_printf("%s %s in the call", names, n == 1 ? "is" : "are");
	}
	if (self->ongoing)
		return g_strdup("A call is in progress");
	return g_strdup("No call");
}

/**
 * lattice_call_dup_status_line:
 * @self: a #LatticeCall
 *
 * The terminal's in-call line: state, encryption and every participant
 * with a speaking or mute mark, e.g. "In call (video, encrypted): You
 * [muted] · Alice [speaking] · Carol".
 *
 * Returns: (transfer full): the line, plain text
 */
gchar *
lattice_call_dup_status_line(
	LatticeCall *self
){
	GString *out;
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	out = g_string_new(NULL);
	switch (self->state)
	{
	case LATTICE_CALL_STATE_CONNECTING:   g_string_append(out, "Connecting"); break;
	case LATTICE_CALL_STATE_RECONNECTING: g_string_append(out, "Reconnecting"); break;
	case LATTICE_CALL_STATE_CONNECTED:    g_string_append(out, "In call"); break;
	case LATTICE_CALL_STATE_FAILED:
		g_string_append_printf(out, "Call failed: %s", self->error_message != NULL ? self->error_message : "unknown");
		return g_string_free(out, FALSE);
	case LATTICE_CALL_STATE_IDLE:
	case LATTICE_CALL_STATE_ENDED:
	default:
		g_free(g_string_free(out, TRUE));
		return lattice_call_dup_summary(self);
	}
	g_string_append_printf(out, " (%s, %s%s):", self->intent == LATTICE_CALL_INTENT_VIDEO ? "video" : "voice",
	                       self->encrypted ? "encrypted" : "NOT encrypted",
	                       self->recorder != NULL ? ", RECORDING for AI notes" : "");
	n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);
		g_autofree gchar *status = lattice_call_participant_dup_status(p);

		g_string_append_printf(out, "%s %s", i > 0 ? " \xc2\xb7" : "",
		                       lattice_call_participant_get_is_local(p) ? "You"
		                                                                : lattice_call_participant_get_display_name(p));
		if (*status != '\0')
			g_string_append_printf(out, " [%s]", status);
	}
	return g_string_free(out, FALSE);
}

/* ── public: local media ─────────────────────────────────────────────── */

/**
 * lattice_call_get_microphone_muted:
 * @self: a #LatticeCall
 *
 * Returns: whether this session's microphone is muted
 */
gboolean
lattice_call_get_microphone_muted(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->mic_muted;
}

/* The local tile follows the toggles at once (the demo has no source to
 * report them back; the RTC glue re-reads them anyway). */
static void
sync_local_tile(
	LatticeCall *self
){
	LatticeCallParticipant *local;

	local = lattice_call_get_local_participant(self);
	if (local == NULL)
		return;
	lattice_call_participant_set_media_internal(local, TRUE, self->intent == LATTICE_CALL_INTENT_VIDEO,
	                                            self->mic_muted, !self->camera_enabled,
	                                            lattice_call_participant_get_encrypted(local));
	lattice_call_participant_set_screen_share_internal(local, self->screen_sharing);
}

/* ── recording, for AI call notes ────────────────────────────────────── */

/* the file inside the recording's private directory */
#define RECORDING_FILE "call.wav"

/* dispose: no waiting for the file; the directory is wiped */
static void
recording_drop(
	LatticeCall *self
){
	g_clear_handle_id(&self->record_limit_id, g_source_remove);
#ifdef LATTICE_HAVE_CALLS
	if (self->rtc != NULL)
		lattice_call_rtc_set_recorder(self->rtc, NULL);
	g_clear_pointer(&self->recorder, lattice_call_recorder_unref);
#endif
	if (self->record_dir != NULL)
	{
		lattice_file_wipe_dir_async(self->record_dir, NULL, NULL, NULL);
		g_clear_pointer(&self->record_dir, g_free);
	}
}

#ifdef LATTICE_HAVE_CALLS
static void
make_record_dir_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	GError *error = NULL;
	gchar *dir = lattice_file_make_private_dir("lattice-call", &error);

	(void)source;
	(void)task_data;
	(void)cancellable;
	if (dir == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, dir, g_free);
}

static gboolean
on_record_limit(
	gpointer data
){
	LatticeCall *self = data;

	self->record_limit_id = 0;
	g_message("call: recording stopped at ai.transcribe.max_minutes");
	lattice_call_stop_recording(self);
	return G_SOURCE_REMOVE;
}

static void
on_record_dir_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	GTask *task = data;
	LatticeCall *self = LATTICE_CALL(source);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_task_propagate_pointer(G_TASK(result), &error);
	g_autofree gchar *path = NULL;
	GstElement *microphone = NULL;
	LatticeCallRecorder *recorder;
	gint64 minutes;

	if (dir == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	/* the call may have ended (and be another one by now), or another
	 * recording started, meanwhile */
	if (!lattice_call_get_joined(self) || GPOINTER_TO_UINT(g_task_get_task_data(task)) != self->join_epoch || self->recorder != NULL || self->record_stopping ||
	    g_task_return_error_if_cancelled(task))
	{
		lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
		if (!g_task_had_error(task))
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the call is not joined");
		g_object_unref(task);
		return;
	}
	path = g_build_filename(dir, RECORDING_FILE, NULL);
	if (self->rtc != NULL)
		microphone = lattice_call_rtc_make_record_microphone(self->rtc);
	else if (self->demo)
	{
		/* the demo's "voice": a quiet tone, never the real microphone */
		microphone = gst_element_factory_make("audiotestsrc", NULL);
		if (microphone != NULL)
			g_object_set(microphone, "is-live", TRUE, "volume", 0.05, NULL);
	}
	recorder = lattice_call_recorder_new(path, microphone, &error);
	if (recorder == NULL)
	{
		lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	lattice_call_recorder_set_mic_muted(recorder, self->mic_muted);
	if (self->rtc != NULL)
		lattice_call_rtc_set_recorder(self->rtc, recorder);
	self->recorder = recorder;
	g_free(self->record_dir);
	self->record_dir = g_steal_pointer(&dir);
	minutes = lattice_config_get_int(self->config, "ai.transcribe.max_minutes");
	self->record_limit_id = g_timeout_add_seconds((guint)CLAMP(minutes, 1, 1440) * 60, on_record_limit, self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RECORDING]);
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

static void
on_recorder_stopped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	LatticeCall *self = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	(void)source;
	self->record_stopping = FALSE;
	if (lattice_call_recorder_stop_finish(result, &error) && self->record_dir != NULL)
		path = g_build_filename(self->record_dir, RECORDING_FILE, NULL);
	g_signal_emit(self, call_signals[SIGNAL_RECORDING_FINISHED], 0, path,
	              error != NULL ? error->message : NULL);
	/* nobody took it: wiped */
	if (self->record_dir != NULL)
	{
		lattice_file_wipe_dir_async(self->record_dir, NULL, NULL, NULL);
		g_clear_pointer(&self->record_dir, g_free);
	}
	g_object_unref(self);
}
#endif

/**
 * lattice_call_get_recording:
 * @self: a #LatticeCall
 *
 * Returns: whether this session is recording the call (for AI call notes)
 */
gboolean
lattice_call_get_recording(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	if (self->remote)
		return self->remote_recording;
	return self->recorder != NULL;
}

/**
 * lattice_call_start_recording_async:
 * @self: a joined #LatticeCall
 * @cancellable: (nullable): a #GCancellable
 * @callback: called once recording has started, or could not
 * @user_data: data for @callback
 *
 * Records the call's audio -- this session's microphone (silent while
 * muted) and every other participant -- into a WAV file in a fresh
 * private 0700 directory, for AI call notes.  It stops by itself when
 * the call is left and after ai.transcribe.max_minutes; then
 * #LatticeCall::recording-finished gives the file.
 *
 * Only ever start it on the user's word, with the room told: the
 * `ai-record-call` command asks, and announces it in the room.
 */
void
lattice_call_start_recording_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_CALL(self));
	if (self->remote &&
	    lattice_remote_ask_internal(self->account, self, lattice_call_start_recording_async, NULL, NULL, cancellable,
	                                callback, user_data, "call.record", "room", 's', self->room_id, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_call_start_recording_async);
#ifdef LATTICE_HAVE_CALLS
	if (!lattice_call_get_joined(self))
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "join the call first");
	else if (self->recorder != NULL || self->record_stopping)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the call is already being recorded");
	else if (!self->media_enabled)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "this call has no audio to record");
	else
	{
		GTask *dir = g_task_new(self, cancellable, on_record_dir_made, task);

		g_task_set_task_data(task, GUINT_TO_POINTER(self->join_epoch), NULL);
		g_task_run_in_thread(dir, make_record_dir_thread);
		g_object_unref(dir);
		return;
	}
#else
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                        "this lattice was built without calls (make CALLS=1)");
#endif
	g_object_unref(task);
}

/**
 * lattice_call_start_recording_finish:
 * @self: a #LatticeCall
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the call is being recorded
 */
gboolean
lattice_call_start_recording_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_call_stop_recording:
 * @self: a #LatticeCall
 *
 * Stops recording; #LatticeCall::recording-finished follows once the
 * file is finished.  Does nothing when not recording.
 */
void
lattice_call_stop_recording(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	if (self->remote)
	{
		if (self->remote_recording)
			lattice_call_remote_tell_internal(self, "call.record_stop", NULL, FALSE);
		return;
	}
#ifdef LATTICE_HAVE_CALLS
	{
		LatticeCallRecorder *recorder = self->recorder;

		if (recorder == NULL)
			return;
		g_clear_handle_id(&self->record_limit_id, g_source_remove);
		if (self->rtc != NULL)
			lattice_call_rtc_set_recorder(self->rtc, NULL);
		self->recorder = NULL;
		self->record_stopping = TRUE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RECORDING]);
		lattice_call_recorder_stop_async(recorder, on_recorder_stopped, g_object_ref(self));
		lattice_call_recorder_unref(recorder);
	}
#endif
}

/**
 * lattice_call_take_recording_dir:
 * @self: a #LatticeCall
 *
 * In a #LatticeCall::recording-finished handler: takes the finished
 * recording's private directory, so it is not wiped when the signal
 * returns.  The taker wipes it (lattice_file_wipe_dir_async()) when done.
 *
 * Returns: (transfer full) (nullable): the directory, or %NULL
 */
gchar *
lattice_call_take_recording_dir(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (self->recorder != NULL)
		return NULL;
	return g_steal_pointer(&self->record_dir);
}

/**
 * lattice_call_set_microphone_muted:
 * @self: a #LatticeCall
 * @muted: whether to mute
 *
 * Mutes or unmutes this session's microphone (takes effect while joined;
 * remembered for the next join otherwise).
 */
void
lattice_call_set_microphone_muted(
	LatticeCall *self,
	gboolean     muted
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	lattice_call_set_mic_internal(self, muted);
	if (self->rtc != NULL)
		lattice_call_rtc_set_microphone_muted(self->rtc, self->mic_muted);
	if (self->remote)
		lattice_call_remote_tell_internal(self, "call.mute", "muted", self->mic_muted);
	sync_local_tile(self);
}

/**
 * lattice_call_get_camera_enabled:
 * @self: a #LatticeCall
 *
 * Returns: whether this session's camera sends
 */
gboolean
lattice_call_get_camera_enabled(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->camera_enabled;
}

/**
 * lattice_call_set_camera_enabled:
 * @self: a #LatticeCall
 * @enabled: whether the camera sends
 *
 * Turns this session's camera on or off.  Only a video call has a
 * camera track; in a voice call this does nothing.  Frontends show a
 * privacy notice when the camera turns on.
 */
void
lattice_call_set_camera_enabled(
	LatticeCall *self,
	gboolean     enabled
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	if (enabled && state_is_joined(self->state) && self->intent != LATTICE_CALL_INTENT_VIDEO)
		return;
	lattice_call_set_camera_internal(self, enabled);
	if (self->rtc != NULL)
		lattice_call_rtc_set_camera_enabled(self->rtc, self->camera_enabled);
	if (self->remote)
		lattice_call_remote_tell_internal(self, "call.camera", "on", self->camera_enabled);
	if (self->demo)
		lattice_call_demo_set_camera_enabled(self, self->camera_enabled);
	sync_local_tile(self);
}

/**
 * lattice_call_set_media_enabled:
 * @self: a #LatticeCall
 * @enabled: whether to send and receive media
 *
 * With media off a join does the membership, keys and signalling only:
 * no capture device is opened and nothing is played.  For tests and
 * headless use; frontends never turn it off.
 */
void
lattice_call_set_media_enabled(
	LatticeCall *self,
	gboolean     enabled
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	self->media_enabled = enabled != FALSE;
}

void
lattice_call_finish_recording_internal(
	LatticeCall *self,
	gchar       *dir,
	const gchar *path,
	const gchar *error
){
	g_free(self->record_dir);
	self->record_dir = dir;
	g_signal_emit(self, call_signals[SIGNAL_RECORDING_FINISHED], 0, path, error);
	/* nobody took it: wiped */
	if (self->record_dir != NULL)
	{
		lattice_file_wipe_dir_async(self->record_dir, NULL, NULL, NULL);
		g_clear_pointer(&self->record_dir, g_free);
	}
}

/* ── public: joining and leaving ─────────────────────────────────────── */

/**
 * lattice_call_confirm_unencrypted:
 * @self: a #LatticeCall
 *
 * The user agreed to join this room's call without end-to-end
 * encryption (asked after lattice_call_check_join() failed with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION).  Good for this call only: it is
 * forgotten when the call ends.
 */
void
lattice_call_confirm_unencrypted(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	self->unencrypted_confirmed = TRUE;
}

/**
 * lattice_call_get_foreign_call_server:
 * @self: a #LatticeCall
 *
 * The host of the call server to ask about, while that question is open:
 * the room's call (an older-style, `org.matrix.msc3401.call.member`
 * one) runs on a server the call's first member named, which is not this
 * account's own, and the user has not yet answered for this call with
 * lattice_call_confirm_call_server() or lattice_call_use_own_call_server().
 * lattice_call_check_join() then fails with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION, and a frontend tells this question
 * from the unencrypted-call one by this being non-%NULL.
 *
 * |[<!-- language="C" -->
 * if (!lattice_call_check_join (call, &error) &&
 *     g_error_matches (error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) &&
 *     lattice_call_get_foreign_call_server (call) != NULL)
 *   ask ("Join through %s?", lattice_call_get_foreign_call_server (call));
 * ]|
 *
 * Returns: (nullable): the host (cleaned text from a room event), or
 *   %NULL when there is nothing to ask
 */
const gchar *
lattice_call_get_foreign_call_server(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return call_server_pending(self) ? self->foreign_host : NULL;
}

/**
 * lattice_call_confirm_call_server:
 * @self: a #LatticeCall
 *
 * The user agreed to join this room's call through the call server
 * lattice_call_get_foreign_call_server() named (asked after
 * lattice_call_check_join() failed with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION): the next join sends that server an
 * OpenID token, which proves the user's Matrix ID to it, and connects to
 * the SFU it names.  Good for that server and this call only: it is
 * forgotten when the call ends (left or failed), and a call that moves
 * to yet another server asks again.  Does nothing when nothing is asked.
 *
 * |[<!-- language="C" -->
 * lattice_call_confirm_call_server (call);
 * if (lattice_call_check_join (call, &error))   // may ask the next question
 *   lattice_call_join_async (call, LATTICE_CALL_INTENT_AUDIO, NULL, on_joined, NULL);
 * ]|
 */
void
lattice_call_confirm_call_server(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	if (self->foreign_service == NULL)
		return;
	g_free(self->call_server_confirmed);
	self->call_server_confirmed = g_strdup(self->foreign_service);
	self->call_server_declined = FALSE;
}

/**
 * lattice_call_use_own_call_server:
 * @self: a #LatticeCall
 *
 * The user declined the call server lattice_call_get_foreign_call_server()
 * named but wants to join anyway: the next join goes through this
 * account's own call server, which the others in the call may not be
 * using (then nobody is heard or seen until they move).  Nothing goes
 * to the other server.  Good for this call only: forgotten when the call
 * ends.
 *
 * |[<!-- language="C" -->
 * lattice_call_use_own_call_server (call);
 * if (lattice_call_check_join (call, &error))
 *   lattice_call_join_async (call, LATTICE_CALL_INTENT_AUDIO, NULL, on_joined, NULL);
 * ]|
 */
void
lattice_call_use_own_call_server(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	g_clear_pointer(&self->call_server_confirmed, g_free);
	self->call_server_declined = TRUE;
}

/**
 * lattice_call_get_asks_direct_media:
 * @self: a #LatticeCall
 *
 * Whether the question about the proxy is open: `matrix.proxy` is set, the
 * call would carry sound or pictures, which no proxy can carry, and the
 * user has not agreed for this call (lattice_call_confirm_direct_media())
 * that they connect directly.  lattice_call_check_join() then fails with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION; a frontend tells which question it
 * asks from lattice_call_get_foreign_call_server() being non-%NULL first,
 * then from this, and else it is the unencrypted-call one.
 *
 * |[<!-- language="C" -->
 * if (!lattice_call_check_join (call, &error) &&
 *     g_error_matches (error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
 *   {
 *     if (lattice_call_get_foreign_call_server (call) != NULL)
 *       ask_call_server (call, error->message);
 *     else if (lattice_call_get_asks_direct_media (call))
 *       ask_direct_media (call, error->message);
 *     else
 *       ask_unencrypted (call, error->message);
 *   }
 * ]|
 *
 * Returns: %TRUE while a join waits for that answer
 */
gboolean
lattice_call_get_asks_direct_media(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return direct_media_pending(self);
}

/**
 * lattice_call_confirm_direct_media:
 * @self: a #LatticeCall
 *
 * The user agreed that this call's sound and pictures go around
 * `matrix.proxy` (asked while lattice_call_get_asks_direct_media() is
 * %TRUE): the call server, and the STUN and TURN servers it names, see
 * this computer's own IP address.  The requests to the homeserver and to
 * the call server's token service still go through the proxy.  Good for
 * this call only: it is forgotten when the call ends (left or failed),
 * and never written to the configuration.
 *
 * |[<!-- language="C" -->
 * lattice_call_confirm_direct_media (call);
 * if (lattice_call_check_join (call, &error))   // may ask the next question
 *   lattice_call_join_async (call, LATTICE_CALL_INTENT_AUDIO, NULL, on_joined, NULL);
 * ]|
 */
void
lattice_call_confirm_direct_media(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	self->direct_media_confirmed = TRUE;
}

static gboolean
e2ee_available(
	LatticeCall *self
){
	if (self->demo)
		return TRUE;
	if (self->remote)
		return self->remote_e2ee;
	return self->rtc != NULL && lattice_call_rtc_e2ee_available(self->rtc);
}

/**
 * lattice_call_check_join:
 * @self: a #LatticeCall
 * @error: return location for a #GError
 *
 * Whether joining would go ahead now, without joining.  Fails with
 * %LATTICE_ERROR_NOT_SUPPORTED (no calls here), %LATTICE_ERROR_CONFLICT
 * (already in another room's call), %LATTICE_ERROR_DENIED (an encrypted
 * room this session cannot encrypt a call for, with
 * `calls.allow_unencrypted` off) or %LATTICE_ERROR_NEEDS_CONFIRMATION,
 * one question at a time: first when the call runs on another server
 * (lattice_call_get_foreign_call_server() is then non-%NULL: ask, then
 * lattice_call_confirm_call_server() or lattice_call_use_own_call_server()),
 * then when a proxy is set and the call has media
 * (lattice_call_get_asks_direct_media() is then %TRUE: ask, then
 * lattice_call_confirm_direct_media()), then for an encrypted room this session cannot encrypt a call for with
 * the option on (ask, then lattice_call_confirm_unencrypted()).  After an
 * answer, check again: the next question may follow.  Whose call server
 * the call uses is known only once this account's own was looked up
 * (the library does so as soon as a call shows up); before that, this
 * passes and lattice_call_join_async() asks the same question by failing
 * with %LATTICE_ERROR_NEEDS_CONFIRMATION, the call still idle.
 *
 * Returns: %TRUE if a join may start
 */
gboolean
lattice_call_check_join(
	LatticeCall  *self,
	GError      **error
){
	const gchar *reason;

	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	reason = lattice_call_get_unavailable_reason(self);
	if (reason != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, reason);
		return FALSE;
	}
	if (self->remote ? (joined_remote != NULL && joined_remote != self) : (joined_call != NULL && joined_call != self))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		                    "You are already in a call in another room: hang up first");
		return FALSE;
	}
	if (self->room_encrypted && !e2ee_available(self) &&
	    !lattice_config_get_boolean(self->config, "calls.allow_unencrypted"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "This room is end-to-end encrypted, but this session cannot encrypt calls "
		                    "(encryption is not ready); calls.allow_unencrypted is off");
		return FALSE;
	}
	/* the questions, one at a time: the call server, the proxy, encryption */
	if (call_server_pending(self))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		            "This call uses a call server at %s, which will learn your Matrix ID. Join through it?",
		            self->foreign_host);
		return FALSE;
	}
	if (direct_media_pending(self))
	{
		g_propagate_error(error, lattice_call_direct_media_error_internal());
		return FALSE;
	}
	if (self->room_encrypted && !e2ee_available(self) && !self->unencrypted_confirmed)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                    "This session cannot encrypt calls: join this encrypted room's call "
		                    "WITHOUT end-to-end encryption?");
		return FALSE;
	}
	return TRUE;
}

static void
on_remote_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	(void)source;
	if (g_task_propagate_boolean(G_TASK(result), &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/* The daemon joins, with what the user agreed to here. */
static void
remote_join(
	LatticeCall       *self,
	LatticeCallIntent  intent,
	gboolean           camera,
	GTask             *task
){
	GError *error = NULL;

	if (state_is_joined(self->state))
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (!lattice_call_check_join(self, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (!lattice_remote_ask_internal(self->account, self, remote_join, NULL, NULL, g_task_get_cancellable(task),
	                                 on_remote_joined, task, "call.join", "room", 's', self->room_id, "intent", 's',
	                                 intent == LATTICE_CALL_INTENT_VIDEO ? "video" : "audio", "camera", 'b', camera,
	                                 "unencrypted", 'b', self->unencrypted_confirmed, "own_server", 'b',
	                                 self->call_server_declined, "server", 's', self->call_server_confirmed, "media",
	                                 'b', self->media_enabled, "direct_media", 'b', self->direct_media_confirmed, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	/* shown at once; what the daemon says next stands */
	self->intent = intent;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_INTENT]);
	lattice_call_stop_ringing_internal(self);
	lattice_call_set_state_internal(self, LATTICE_CALL_STATE_CONNECTING, NULL);
}

/* A join waiting for this account's own call server to be looked up. */
typedef struct
{
	LatticeCallIntent  intent;
	gboolean           camera;
	GTask             *task;
	guint              epoch;    /* the call's, when the join was asked for */
} JoinWait;

static void start_join_now(LatticeCall *self, LatticeCallIntent intent, gboolean camera, GTask *task);

static void
on_join_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeCall *self;
	JoinWait *w;
	GError *error;

	self = LATTICE_CALL(source);
	w = user_data;
	error = NULL;
	self->joins_waiting--;
	if (w->epoch != self->join_epoch)
	{
		/* hung up (or declined) meanwhile: the call stays as it is */
		(void)g_task_propagate_boolean(G_TASK(result), NULL);
		g_task_return_error(w->task, lattice_call_join_cancelled_error_internal());
		g_object_unref(w->task);
	}
	else if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		g_task_return_error(w->task, error);
		g_object_unref(w->task);
	}
	else
		start_join_now(self, w->intent, w->camera, w->task);
	g_free(w);
}

/* Starts a join with @intent and the camera as decided by the caller;
 * when another member proposes a call server and ours is not known yet,
 * looks ours up first, so the call-server question is asked before
 * anything is published or sent. */
static void
start_join(
	LatticeCall       *self,
	LatticeCallIntent  intent,
	gboolean           camera,
	GTask             *task
){
	JoinWait *w;

	if (self->remote)
	{
		remote_join(self, intent, camera, task);
		return;
	}
	if (!state_is_joined(self->state) && !self->demo && self->rtc != NULL &&
	    lattice_call_rtc_needs_discovery(self->rtc))
	{
		w = g_new0(JoinWait, 1);
		w->intent = intent;
		w->camera = camera;
		w->task = task;
		w->epoch = self->join_epoch;
		self->joins_waiting++;
		lattice_call_rtc_discover(self->rtc, g_task_new(self, NULL, on_join_discovered, w));
		return;
	}
	start_join_now(self, intent, camera, task);
}

void
lattice_call_start_internal(
	LatticeCall       *self,
	LatticeCallIntent  intent,
	gboolean           camera,
	GTask             *task
){
	start_join(self, intent, camera, task);
}

static void
start_join_now(
	LatticeCall       *self,
	LatticeCallIntent  intent,
	gboolean           camera,
	GTask             *task
){
	GError *error;
	gboolean e2ee;

	error = NULL;
	if (state_is_joined(self->state))
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (!lattice_call_check_join(self, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	e2ee = e2ee_available(self);
	self->intent = intent;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_INTENT]);
	lattice_call_set_camera_internal(self, intent == LATTICE_CALL_INTENT_VIDEO && camera);
	lattice_call_set_encrypted_internal(self, self->room_encrypted, self->room_encrypted && e2ee);
	lattice_call_stop_ringing_internal(self);
	lattice_call_set_state_internal(self, LATTICE_CALL_STATE_CONNECTING, NULL);
	if (self->demo)
		lattice_call_demo_join(self, intent, task);
	else
		lattice_call_rtc_join(self->rtc, intent, self->room_encrypted && !e2ee, task);
}

/**
 * lattice_call_join_async:
 * @self: a #LatticeCall
 * @intent: voice or video
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when joined (or failed)
 * @user_data: data for @callback
 *
 * Joins (or starts) the room's call; lattice_call_check_join() decides
 * first.  A video join turns the camera on (the user asked for video); a
 * voice join has no camera track at all.  In a direct chat nobody else
 * in the call yet makes this ring the other side (MSC4075).
 */
void
lattice_call_join_async(
	LatticeCall         *self,
	LatticeCallIntent    intent,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	start_join(self, intent, TRUE, g_task_new(self, cancellable, callback, user_data));
}

/**
 * lattice_call_join_finish:
 * @self: a #LatticeCall
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes lattice_call_join_async().
 *
 * Returns: %TRUE when joined
 */
gboolean
lattice_call_join_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_call_accept_async:
 * @self: a #LatticeCall
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when joined (or failed)
 * @user_data: data for @callback
 *
 * Answers the ringing call with its intent; the camera starts only with
 * `calls.default_camera_on`.  Complete with lattice_call_accept_finish().
 */
void
lattice_call_accept_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	start_join(self, self->ringing ? self->ring_intent : LATTICE_CALL_INTENT_AUDIO,
	           lattice_config_get_boolean(self->config, "calls.default_camera_on"),
	           g_task_new(self, cancellable, callback, user_data));
}

/**
 * lattice_call_accept_finish:
 * @self: a #LatticeCall
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when joined
 */
gboolean
lattice_call_accept_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
){
	return lattice_call_join_finish(self, result, error);
}

/**
 * lattice_call_leave_async:
 * @self: a #LatticeCall
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when left
 * @user_data: data for @callback
 *
 * Leaves the call: signalling closed, capture stopped, media keys wiped,
 * the membership withdrawn.  Not being in the call is not an error.  A
 * join that is still under way, whatever it waits for, ends with
 * %G_IO_ERROR_CANCELLED: nothing is opened or sent afterwards.
 */
void
lattice_call_leave_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_CALL(self));
	if (self->remote)
	{
		lattice_call_forget_consent_internal(self);
		if (lattice_remote_ask_internal(self->account, self, lattice_call_leave_async, NULL, NULL, cancellable, callback,
		                                user_data, "call.leave", "room", 's', self->room_id, NULL))
			return;
	}
	task = g_task_new(self, cancellable, callback, user_data);
	/* before anything else: what a join still waits for finds it is over */
	self->join_epoch++;
	lattice_call_forget_consent_internal(self);
	if (!state_is_joined(self->state))
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->demo)
		lattice_call_demo_leave(self, task);
	else if (self->rtc != NULL)
		lattice_call_rtc_leave(self->rtc, task);
	else
	{
		lattice_call_set_state_internal(self, LATTICE_CALL_STATE_ENDED, NULL);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
	}
}

/**
 * lattice_call_leave_finish:
 * @self: a #LatticeCall
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when left
 */
gboolean
lattice_call_leave_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_call_hang_up:
 * @self: a #LatticeCall
 *
 * lattice_call_leave_async() without a callback.
 */
void
lattice_call_hang_up(
	LatticeCall *self
){
	g_return_if_fail(LATTICE_IS_CALL(self));
	lattice_call_leave_async(self, NULL, NULL, NULL);
}

/**
 * lattice_call_decline:
 * @self: a #LatticeCall
 * @error: return location for a #GError
 *
 * Declines the ringing call (MSC4310: the caller sees it) and stops the
 * ringing.
 *
 * Returns: %TRUE when declined
 */
gboolean
lattice_call_decline(
	LatticeCall  *self,
	GError      **error
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	if (!self->ringing)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "Nothing is ringing");
		return FALSE;
	}
	/* answered and then declined, while the answer was still on its way */
	if (!state_is_joined(self->state))
		self->join_epoch++;
	if (self->remote)
		lattice_call_remote_tell_internal(self, "call.decline", NULL, FALSE);
	if (self->rtc != NULL && self->ring_event_id != NULL &&
	    !lattice_call_rtc_decline(self->rtc, self->ring_event_id, error))
		return FALSE;
	lattice_call_stop_ringing_internal(self);
	return TRUE;
}

/*
 * lattice_call_get_rtc_internal:
 *
 * Returns: (transfer none) (nullable): the call's MatrixRTC side, NULL
 *   once the call was shut down (or in a build without calls / the demo)
 */
LatticeCallRtc *
lattice_call_get_rtc_internal(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	return self->rtc;
}

/* ── public: devices ─────────────────────────────────────────────────── */

static void
ensure_devices(
	LatticeCall *self
){
	if (self->microphones != NULL)
		return;
	self->microphones = g_list_store_new(LATTICE_TYPE_CALL_DEVICE);
	self->cameras = g_list_store_new(LATTICE_TYPE_CALL_DEVICE);
	if (self->demo)
		lattice_call_demo_list_devices(self->microphones, self->cameras);
	else if (self->rtc != NULL)
		lattice_call_rtc_list_devices(self->rtc, self->microphones, self->cameras);
	else if (self->remote)
		lattice_call_remote_list_devices_internal(self);
}

/*
 * lattice_call_wait_devices_internal:
 * @task: (transfer full): completed (%TRUE) when both lists are filled
 *
 * The daemon answers a client with the devices, not with lists that fill
 * later: the client asks once.
 */
void
lattice_call_wait_devices_internal(
	LatticeCall *self,
	GTask       *task
){
	ensure_devices(self);
	if (self->rtc == NULL || self->devices_listed)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->device_waiters == NULL)
		self->device_waiters = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_add(self->device_waiters, task);
}

void
lattice_call_devices_listed_internal(
	LatticeCall *self
){
	g_autoptr(GPtrArray) waiters = g_steal_pointer(&self->device_waiters);
	guint i;

	self->devices_listed = TRUE;
	for (i = 0; waiters != NULL && i < waiters->len; i++)
		g_task_return_boolean(g_ptr_array_index(waiters, i), TRUE);
}

/**
 * lattice_call_get_microphones:
 * @self: a #LatticeCall
 *
 * The microphones calls can use, listed on first call (listing opens no
 * device).  The list is probed on a worker thread, so it starts empty
 * and fills shortly after: follow #GListModel::items-changed.  In a call
 * the one in use is selected, else the one `calls.audio_device` names; none
 * is marked while the system default is used (the option is empty, or that
 * device is not there).
 *
 * Returns: (transfer none): a #GListModel of #LatticeCallDevice
 */
GListModel *
lattice_call_get_microphones(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	ensure_devices(self);
	return G_LIST_MODEL(self->microphones);
}

/**
 * lattice_call_get_cameras:
 * @self: a #LatticeCall
 *
 * The cameras calls can use, as lattice_call_get_microphones() does.
 *
 * Returns: (transfer none): a #GListModel of #LatticeCallDevice
 */
GListModel *
lattice_call_get_cameras(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	ensure_devices(self);
	return G_LIST_MODEL(self->cameras);
}

/**
 * lattice_call_select_device:
 * @self: a #LatticeCall
 * @device: an entry of lattice_call_get_microphones() or _get_cameras()
 * @error: return location for a #GError
 *
 * Uses @device for this call (switching a running call's source) and
 * marks it selected.  To keep the choice, a frontend also writes
 * `calls.audio_device` / `calls.video_device`.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_call_select_device(
	LatticeCall        *self,
	LatticeCallDevice  *device,
	GError            **error
){
	GListStore *store;
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_CALL_DEVICE(device), FALSE);
	ensure_devices(self);
	store = lattice_call_device_get_kind(device) == LATTICE_CALL_DEVICE_KIND_CAMERA ? self->cameras
	                                                                                 : self->microphones;
	if (!g_list_store_find(store, device, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "No such device");
		return FALSE;
	}
	if (self->rtc != NULL && !lattice_call_rtc_select_device(self->rtc, device, error))
		return FALSE;
	if (self->remote && self->account != NULL && lattice_account_get_remote_internal(self->account) != NULL)
	{
		JsonObject *params = json_object_new();
		guint position = 0;

		(void)g_list_store_find(store, device, &position);
		lattice_ipc_set_string(params, "room", self->room_id);
		lattice_ipc_set_enum(params, "kind", LATTICE_TYPE_CALL_DEVICE_KIND, (gint)lattice_call_device_get_kind(device));
		lattice_ipc_set_string(params, "name", lattice_call_device_get_name(device));
		json_object_set_int_member(params, "index", position);
		lattice_remote_account_tell(lattice_account_get_remote_internal(self->account), "call.select_device", params);
	}
	n = g_list_model_get_n_items(G_LIST_MODEL(store));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallDevice) d = g_list_model_get_item(G_LIST_MODEL(store), i);

		lattice_call_device_set_selected_internal(d, d == device);
	}
	return TRUE;
}

/* ── public: screen sharing ──────────────────────────────────────────── */

/**
 * lattice_call_get_screen_sharing:
 * @self: a #LatticeCall
 *
 * Returns: whether this session shares a screen or window in the call
 */
gboolean
lattice_call_get_screen_sharing(
	LatticeCall *self
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	return self->screen_sharing;
}

/**
 * lattice_call_check_screen_share:
 * @self: a #LatticeCall
 * @error: return location for a #GError
 *
 * Whether starting a screen share could go ahead now (a frontend greys
 * its share button out otherwise): the call must be connected
 * (%LATTICE_ERROR_INVALID) and carry media (%LATTICE_ERROR_NOT_SUPPORTED:
 * a build without calls, or a call joined with media off).  Whether the
 * desktop can capture is only known when it is asked.
 *
 * Returns: %TRUE if lattice_call_set_screen_share_enabled_async() may ask
 */
gboolean
lattice_call_check_screen_share(
	LatticeCall  *self,
	GError      **error
){
	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	if (self->state != LATTICE_CALL_STATE_CONNECTED)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Join the call before sharing your screen");
		return FALSE;
	}
	if (!self->demo && !self->remote && (!lattice_call_is_supported() || self->rtc == NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "This build has no calls (CALLS=0)");
		return FALSE;
	}
	if (!self->media_enabled)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "This call has no media (it was joined with media off)");
		return FALSE;
	}
#ifdef __ANDROID__
	if (!self->demo && !lattice_screen_cast_has_phone_internal())
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "This frontend cannot ask Android for the screen");
		return FALSE;
	}
#endif
	return TRUE;
}

/**
 * lattice_call_set_screen_share_enabled_async:
 * @self: a #LatticeCall
 * @enabled: %TRUE to share a screen or window, %FALSE to stop
 * @parent_window: (nullable): the frontend's window for the desktop's
 *   picker, in the XDG portal notation (`wayland:<exported handle>`,
 *   `x11:<xid>`), or %NULL
 * @cancellable: (nullable): a #GCancellable (closes the picker)
 * @callback: (scope async): called when sharing (or not)
 * @user_data: data for @callback
 *
 * Starts or stops sharing this session's screen in the call.  Nothing is
 * ever captured without asking: starting asks the desktop's ScreenCast
 * portal, which shows its own picker every time (#LatticeScreenCast:
 * nothing is remembered), and shares the chosen screen or window as the
 * call's screen share track, end-to-end encrypted like the camera.  The
 * offline demo shares a test pattern instead.  Stopping ends the capture
 * and the portal session at once; leaving the call stops it too, as does
 * the desktop's own "stop sharing" control.
 *
 * Starting fails as lattice_call_check_screen_share() says, with
 * %G_IO_ERROR_CANCELLED when the user cancels the picker, and with
 * %LATTICE_ERROR_NOT_SUPPORTED when the desktop has no ScreenCast portal or
 * GStreamer's PipeWire source (Fedora: `pipewire-gstreamer`) is missing.
 */
void
lattice_call_set_screen_share_enabled_async(
	LatticeCall         *self,
	gboolean             enabled,
	const gchar         *parent_window,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GError *error;

	g_return_if_fail(LATTICE_IS_CALL(self));
	if (self->remote)
	{
		/* the portal's window opens over this client's */
		error = NULL;
		if (enabled && !self->screen_sharing && !lattice_call_check_screen_share(self, &error))
		{
			g_task_report_error(self, callback, user_data, lattice_call_set_screen_share_enabled_async, error);
			return;
		}
		if (lattice_remote_ask_internal(self->account, self, lattice_call_set_screen_share_enabled_async, NULL, NULL,
		                                cancellable, callback, user_data, "call.screen", "room", 's', self->room_id, "on",
		                                'b', enabled, "parent_window", 's', parent_window, NULL))
			return;
	}
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_call_set_screen_share_enabled_async);
	error = NULL;
	if (!enabled)
	{
		if (self->demo)
			lattice_call_demo_set_screen_share(self, FALSE);
		else if (self->rtc != NULL)
			lattice_call_rtc_stop_screen_share(self->rtc);
		lattice_call_set_screen_sharing_internal(self, FALSE);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (self->screen_sharing)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	if (!lattice_call_check_screen_share(self, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	if (self->demo)
	{
		lattice_call_demo_set_screen_share(self, TRUE);
		lattice_call_set_screen_sharing_internal(self, TRUE);
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	/* the portal asks; the glue sets the flag once the share runs */
	lattice_call_rtc_start_screen_share(self->rtc, parent_window, task);
}

/**
 * lattice_call_set_screen_share_enabled_finish:
 * @self: a #LatticeCall
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes lattice_call_set_screen_share_enabled_async().
 *
 * Returns: %TRUE when sharing started (or stopped, as asked)
 */
gboolean
lattice_call_set_screen_share_enabled_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_call_get_presenter:
 * @self: a #LatticeCall
 *
 * Whose shared screen the call view shows large: the first other
 * participant who shares one, else this session while it shares (you
 * know what your own screen looks like, so another's comes first).
 *
 * Returns: (transfer none) (nullable): the participant, or %NULL when
 *   nobody shares
 */
LatticeCallParticipant *
lattice_call_get_presenter(
	LatticeCall *self
){
	LatticeCallParticipant *local;
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (!state_is_joined(self->state))
		return NULL;
	local = NULL;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		if (!lattice_call_participant_get_has_screen_share(p))
			continue;
		if (!lattice_call_participant_get_is_local(p))
			return p;   /* the store keeps it */
		local = p;
	}
	return local;
}

/**
 * lattice_call_get_focus:
 * @self: a #LatticeCall
 *
 * Who a small view of the call shows (picture-in-picture while the user
 * looks at another room): the presenter (lattice_call_get_presenter():
 * their screen), else another participant who is speaking, else another
 * with video, else the first other participant, else this session.
 *
 * Returns: (transfer none) (nullable): the participant, or %NULL when the
 *   call is not joined
 */
LatticeCallParticipant *
lattice_call_get_focus(
	LatticeCall *self
){
	LatticeCallParticipant *presenter;
	LatticeCallParticipant *video;
	LatticeCallParticipant *other;
	LatticeCallParticipant *local;
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	if (!state_is_joined(self->state))
		return NULL;
	presenter = lattice_call_get_presenter(self);
	if (presenter != NULL)
		return presenter;
	video = NULL;
	other = NULL;
	local = NULL;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		/* the store keeps every participant: the pointers stay valid */
		if (lattice_call_participant_get_is_local(p))
		{
			local = p;
			continue;
		}
		if (lattice_call_participant_get_speaking(p))
			return p;
		if (video == NULL && lattice_call_participant_get_has_video(p) &&
		    !lattice_call_participant_get_video_muted(p))
			video = p;
		if (other == NULL)
			other = p;
	}
	return video != NULL ? video : other != NULL ? other : local;
}

/**
 * lattice_call_dup_screen_share_notice:
 * @self: a #LatticeCall
 *
 * One line about screen sharing for a caption or a terminal: "Carol Diaz
 * is sharing their screen", "Carol Diaz and 1 other are sharing their
 * screens", "You are sharing your screen", or %NULL when nobody shares.
 *
 * Returns: (transfer full) (nullable): the notice, plain text
 */
gchar *
lattice_call_dup_screen_share_notice(
	LatticeCall *self
){
	LatticeCallParticipant *presenter;
	guint i;
	guint n;
	guint sharing;

	g_return_val_if_fail(LATTICE_IS_CALL(self), NULL);
	presenter = lattice_call_get_presenter(self);
	if (presenter == NULL)
		return NULL;
	if (lattice_call_participant_get_is_local(presenter))
		return g_strdup("You are sharing your screen");
	sharing = 0;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->participants));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(G_LIST_MODEL(self->participants), i);

		if (lattice_call_participant_get_has_screen_share(p))
			sharing++;
	}
	if (sharing > 1)
		return g_strdup_printf("%s and %u other%s are sharing their screens",
		                       lattice_call_participant_get_display_name(presenter), sharing - 1,
		                       sharing - 1 == 1 ? "" : "s");
	return g_strdup_printf("%s is sharing their screen", lattice_call_participant_get_display_name(presenter));
}

/* ── public: commands ────────────────────────────────────────────────── */

static const gchar *const call_commands[] = {
	"call", "videocall", "hangup", "mute", "camera", "screenshare", "answer", "decline", NULL
};

/**
 * lattice_call_is_command:
 * @command: a command name without the slash
 *
 * Returns: whether lattice_call_run_command() runs @command
 */
gboolean
lattice_call_is_command(
	const gchar *command
){
	return command != NULL && g_strv_contains(call_commands, command);
}

/* A command's join finished: failures already show as the call's state. */
static void
on_command_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_call_join_finish(LATTICE_CALL(source), result, &error))
		g_message("call: %s", error->message);
}

/* A command's screen share finished: failures go to the log (the
 * frontends use the async API and show them). */
static void
on_command_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_call_set_screen_share_enabled_finish(LATTICE_CALL(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_message("call: screen sharing: %s", error->message);
}

/* "on"/"off" or nothing (toggle) into the new value. */
static gboolean
parse_toggle(
	const gchar  *argument,
	gboolean      current,
	gboolean     *out,
	GError      **error
){
	g_autofree gchar *arg = g_strstrip(g_strdup(argument != NULL ? argument : ""));

	if (*arg == '\0')
		*out = !current;
	else if (g_ascii_strcasecmp(arg, "on") == 0)
		*out = TRUE;
	else if (g_ascii_strcasecmp(arg, "off") == 0)
		*out = FALSE;
	else
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "expected on, off or nothing");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_call_run_command:
 * @self: a #LatticeCall
 * @command: `call`, `videocall`, `hangup`, `mute`, `camera`,
 *   `screenshare`, `answer` or `decline` (no slash)
 * @argument: (nullable): the rest of the line (`mute on|off`, `camera on|off`,
 *   `screenshare on|off`)
 * @feedback: (out) (optional) (transfer full): a status line to show
 * @error: return location for a #GError
 *
 * What the call commands do, for both frontends.  `/call` and
 * `/videocall` check first (lattice_call_check_join()): a
 * %LATTICE_ERROR_NEEDS_CONFIRMATION error means the frontend asks (the
 * call-server question while lattice_call_get_foreign_call_server() is
 * non-%NULL, the proxy one while lattice_call_get_asks_direct_media() is
 * %TRUE, else the unencrypted-call one), records the answer and runs
 * the command again.
 * `/mute` mutes the microphone, `/mute off` unmutes, `/mute` alone
 * toggles; `/camera` works the same, and so does `/screenshare`, which
 * asks the desktop which screen to share (without a parent window: a
 * frontend with windows uses lattice_call_set_screen_share_enabled_async()
 * directly).
 *
 * Returns: %TRUE when the command ran
 */
gboolean
lattice_call_run_command(
	LatticeCall  *self,
	const gchar  *command,
	const gchar  *argument,
	gchar       **feedback,
	GError      **error
){
	gboolean value;

	g_return_val_if_fail(LATTICE_IS_CALL(self), FALSE);
	if (g_strcmp0(command, "call") == 0 || g_strcmp0(command, "videocall") == 0)
	{
		if (lattice_call_get_joined(self))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "You are already in this call");
			return FALSE;
		}
		if (!lattice_call_check_join(self, error))
			return FALSE;
		lattice_call_join_async(self, g_strcmp0(command, "videocall") == 0 ? LATTICE_CALL_INTENT_VIDEO
		                                                                   : LATTICE_CALL_INTENT_AUDIO,
		                        NULL, on_command_joined, NULL);
		if (feedback != NULL)
			*feedback = g_strdup(g_strcmp0(command, "videocall") == 0 ? "Joining the video call\xe2\x80\xa6"
			                                                          : "Joining the call\xe2\x80\xa6");
		return TRUE;
	}
	if (g_strcmp0(command, "answer") == 0)
	{
		if (!self->ringing)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "Nothing is ringing");
			return FALSE;
		}
		if (!lattice_call_check_join(self, error))
			return FALSE;
		lattice_call_accept_async(self, NULL, on_command_joined, NULL);
		if (feedback != NULL)
			*feedback = g_strdup("Answering\xe2\x80\xa6");
		return TRUE;
	}
	if (g_strcmp0(command, "decline") == 0)
	{
		if (!lattice_call_decline(self, error))
			return FALSE;
		if (feedback != NULL)
			*feedback = g_strdup("Call declined");
		return TRUE;
	}
	if (g_strcmp0(command, "hangup") == 0)
	{
		if (!lattice_call_get_joined(self) && self->joins_waiting == 0)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "You are not in this room's call");
			return FALSE;
		}
		lattice_call_hang_up(self);
		if (feedback != NULL)
			*feedback = g_strdup("Left the call");
		return TRUE;
	}
	if (g_strcmp0(command, "mute") == 0)
	{
		if (!parse_toggle(argument, self->mic_muted, &value, error))
			return FALSE;
		lattice_call_set_microphone_muted(self, value);
		if (feedback != NULL)
			*feedback = g_strdup(value ? "Microphone muted" : "Microphone on");
		return TRUE;
	}
	if (g_strcmp0(command, "camera") == 0)
	{
		if (!lattice_call_get_joined(self) || self->intent != LATTICE_CALL_INTENT_VIDEO)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                    "The camera works in a video call only (/videocall)");
			return FALSE;
		}
		if (!parse_toggle(argument, self->camera_enabled, &value, error))
			return FALSE;
		lattice_call_set_camera_enabled(self, value);
		if (feedback != NULL)
			*feedback = g_strdup(value ? "Camera on: the others in the call can see you" : "Camera off");
		return TRUE;
	}
	if (g_strcmp0(command, "screenshare") == 0)
	{
		if (!parse_toggle(argument, self->screen_sharing, &value, error))
			return FALSE;
		if (value && !lattice_call_check_screen_share(self, error))
			return FALSE;
		lattice_call_set_screen_share_enabled_async(self, value, NULL, NULL, on_command_shared, NULL);
		if (feedback != NULL)
			*feedback = g_strdup(value ? (self->demo ? "Sharing your screen (the demo shares a test pattern)"
			                                         : "Choose a screen or window to share\xe2\x80\xa6")
			                           : "Stopped sharing your screen");
		return TRUE;
	}
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "/%s is not a call command",
	            command != NULL ? command : "");
	return FALSE;
}
