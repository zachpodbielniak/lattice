/* lattice-call-private.h - LatticeCall internals shared by the call sources
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeCall is drawn by the frontends and fed by one of two sources:
 * the MatrixRTC glue (lattice-call-rtc.c, CALLS=1 only: matrix-glib's
 * MatrixRtcSession watches the room, MatrixRtcCall joins it) or the
 * offline demo (lattice-call-demo.c: synthetic participants, test-pattern
 * video when GStreamer is built in).  lattice-call.c holds the decisions
 * both share: availability, the encryption gate, one joined call per
 * process, ringing and its timeout, the commands.
 */

#ifndef LATTICE_CALL_PRIVATE_H
#define LATTICE_CALL_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-call-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* The longest name kept for a participant or caller, in characters. */
#define LATTICE_CALL_NAME_MAX (64)

/* How long the demo takes to "connect", in milliseconds. */
#define LATTICE_CALL_DEMO_CONNECT_MS (300)

typedef struct _LatticeCallRtc  LatticeCallRtc;
typedef struct _LatticeCallRecorder LatticeCallRecorder;
typedef struct _LatticeCallDemo LatticeCallDemo;

struct _LatticeCall
{
	GObject           parent_instance;

	gchar            *room_id;
	LatticeConfig    *config;          /* ref */
	LatticeCallState  state;
	LatticeCallIntent intent;
	gchar            *error_message;
	gboolean          ongoing;         /* someone else holds a membership */
	gboolean          ringing;         /* an incoming ring for us is live */
	gchar            *caller_id;
	gchar            *caller_name;
	gchar            *ring_event_id;
	LatticeCallIntent ring_intent;
	guint             ring_timeout_id;
	gboolean          room_encrypted;
	gboolean          encrypted;       /* the call is (or would be) end-to-end encrypted */
	gboolean          is_direct;
	gboolean          mic_muted;
	gboolean          camera_enabled;
	gboolean          screen_sharing;  /* this session shares a screen */
	gboolean          media_enabled;
	gboolean          unencrypted_confirmed;
	gchar            *foreign_service;  /* the JWT service the call's oldest member proposes when it is
	                                     * not ours (known once our own was discovered), or NULL */
	gchar            *foreign_host;     /* its host, cleaned for display, or NULL */
	gchar            *call_server_confirmed; /* the service the user accepted for this call, or NULL */
	gboolean          call_server_declined;  /* "use my server" for this call */
	gboolean          direct_media_confirmed; /* media may go around matrix.proxy in this call */
	guint             join_epoch;      /* moves on when the user hangs up or declines: what a join
	                                    * started before then still waits for no longer joins */
	gboolean          devices_listed;  /* the device probe has answered */
	GPtrArray        *device_waiters;  /* GTask: who waits for that */
	guint             joins_waiting;   /* joins that look our call server up, the state still idle */
	GListStore       *participants;    /* LatticeCallParticipant */
	GListStore       *microphones;     /* LatticeCallDevice, lazy */
	GListStore       *cameras;         /* LatticeCallDevice, lazy */
	gboolean          demo;
	LatticeCallRtc   *rtc;             /* MatrixRTC glue, or NULL */
	LatticeCallDemo  *demo_media;      /* the demo's pipelines, or NULL */
	gpointer          recorder;        /* LatticeCallRecorder (CALLS=1) while recording, or NULL */
	gchar            *record_dir;      /* the recording's private directory, until taken or wiped */
	guint             record_limit_id; /* stops a recording at ai.transcribe.max_minutes */
	gboolean          record_stopping; /* the file is being finished */

	/* in a client of the lattice daemon, which is in the call */
	gboolean          remote;
	LatticeAccount   *account;         /* weak */
	gchar            *remote_unavailable;
	gboolean          remote_e2ee;
	gboolean          remote_proxied;  /* the daemon's account has a proxy */
	gboolean          remote_recording;
};

/* ── LatticeCallRecorder (lattice-call-recorder.c, CALLS=1) ──────────── */

#ifdef LATTICE_HAVE_CALLS
#include <gst/gst.h>
#include <gst/app/gstappsink.h>

/* starts GStreamer, and on Android registers its plugins (lattice-call-android.c) */
G_GNUC_INTERNAL gboolean lattice_call_gst_init_internal(GError **error);

/* the pictures of an Android screen (lattice-screen-android.c); NULL elsewhere */
G_GNUC_INTERNAL GstElement *lattice_screen_feed_source_new_internal(void);

G_GNUC_INTERNAL LatticeCallRecorder *lattice_call_recorder_new(const gchar *path, GstElement *microphone,
                                                               GError **error);
G_GNUC_INTERNAL LatticeCallRecorder *lattice_call_recorder_ref(LatticeCallRecorder *self);
G_GNUC_INTERNAL void lattice_call_recorder_unref(LatticeCallRecorder *self);
G_GNUC_INTERNAL const gchar *lattice_call_recorder_get_path(LatticeCallRecorder *self);
G_GNUC_INTERNAL void lattice_call_recorder_set_mic_muted(LatticeCallRecorder *self, gboolean muted);
G_GNUC_INTERNAL void lattice_call_recorder_push(LatticeCallRecorder *self, const gchar *key, GstSample *sample);
G_GNUC_INTERNAL void lattice_call_recorder_stop_async(LatticeCallRecorder *self, GAsyncReadyCallback callback,
                                                      gpointer user_data);
G_GNUC_INTERNAL gboolean lattice_call_recorder_stop_finish(GAsyncResult *result, GError **error);

/* the call's own pipeline feeds the recorder (lattice-call-rtc.c) */
G_GNUC_INTERNAL GstElement *lattice_call_rtc_make_record_microphone(LatticeCallRtc *self);
G_GNUC_INTERNAL void lattice_call_rtc_set_recorder(LatticeCallRtc *self, LatticeCallRecorder *recorder);

/* a source with a small preview of itself, and the joined MatrixRtcCall
 * (lattice-call-rtc.c; both here for the tests) */
G_GNUC_INTERNAL GstElement *lattice_call_preview_bin_new_internal(GstElement *source, const gchar *name,
                                                                  gint preview_width,
                                                                  GstAppSinkNewSampleCallback on_sample,
                                                                  gpointer user_data, GDestroyNotify destroy);
G_GNUC_INTERNAL GObject *lattice_call_rtc_get_joined_internal(LatticeCallRtc *self);
#endif

/* ── LatticeCall (lattice-call.c) ────────────────────────────────────── */

G_GNUC_INTERNAL LatticeCall *
lattice_call_new_internal(
	const gchar   *room_id,
	LatticeConfig *config,
	gboolean       room_encrypted,
	gboolean       is_direct
);

G_GNUC_INTERNAL void
lattice_call_set_state_internal(
	LatticeCall      *self,
	LatticeCallState  state,
	const gchar      *error_message
);

G_GNUC_INTERNAL void
lattice_call_set_ongoing_internal(
	LatticeCall *self,
	gboolean     ongoing
);

G_GNUC_INTERNAL void
lattice_call_set_encrypted_internal(
	LatticeCall *self,
	gboolean     room_encrypted,
	gboolean     encrypted
);

G_GNUC_INTERNAL void
lattice_call_start_ringing_internal(
	LatticeCall       *self,
	const gchar       *caller_id,
	const gchar       *caller_name,
	const gchar       *event_id,
	LatticeCallIntent  intent,
	gint64             expires_in_ms
);

G_GNUC_INTERNAL void
lattice_call_stop_ringing_internal(
	LatticeCall *self
);

G_GNUC_INTERNAL void
lattice_call_set_mic_internal(
	LatticeCall *self,
	gboolean     muted
);

G_GNUC_INTERNAL void
lattice_call_set_camera_internal(
	LatticeCall *self,
	gboolean     enabled
);

G_GNUC_INTERNAL void
lattice_call_set_screen_sharing_internal(
	LatticeCall *self,
	gboolean     sharing
);

G_GNUC_INTERNAL void
lattice_call_shutdown_internal(
	LatticeCall *self
);

G_GNUC_INTERNAL gchar *
lattice_call_clean_name_internal(
	const gchar *text
);

/* Joins with @intent and the camera as said; completes @task (taken). */
G_GNUC_INTERNAL void
lattice_call_start_internal(
	LatticeCall       *self,
	LatticeCallIntent  intent,
	gboolean           camera,
	GTask             *task
);

/* Every answer the user gave for the call is forgotten. */
G_GNUC_INTERNAL void
lattice_call_forget_consent_internal(
	LatticeCall *self
);

/* @task (transfer full) is completed once the device lists are filled. */
G_GNUC_INTERNAL void
lattice_call_wait_devices_internal(
	LatticeCall *self,
	GTask       *task
);

/* They are. */
G_GNUC_INTERNAL void
lattice_call_devices_listed_internal(
	LatticeCall *self
);

/* The error of a join the user took back. */
G_GNUC_INTERNAL GError *
lattice_call_join_cancelled_error_internal(void);

/* The question of a call that would go around the proxy, as an error. */
G_GNUC_INTERNAL GError *
lattice_call_direct_media_error_internal(void);

/* The file of a recording the daemon made: @dir (taken) is this process's
 * now; then ::recording-finished. */
G_GNUC_INTERNAL void
lattice_call_finish_recording_internal(
	LatticeCall *self,
	gchar       *dir,
	const gchar *path,
	const gchar *error
);

/* ── a call of the daemon in a client (lattice-call-remote.c) ────────── */

G_GNUC_INTERNAL LatticeCall *
lattice_call_new_remote_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	LatticeConfig  *config,
	gboolean        room_encrypted,
	gboolean        is_direct
);

G_GNUC_INTERNAL JsonObject *
lattice_call_to_json_internal(
	LatticeCall *self
);

G_GNUC_INTERNAL void
lattice_call_apply_json_internal(
	LatticeCall *self,
	JsonObject  *object
);

G_GNUC_INTERNAL void
lattice_call_remote_lost_internal(
	LatticeCall *self
);

G_GNUC_INTERNAL void
lattice_call_remote_frame_internal(
	LatticeCall *self,
	JsonObject  *params
);

/* @method about this call; @name (or NULL) with @value goes along. */
G_GNUC_INTERNAL void
lattice_call_remote_tell_internal(
	LatticeCall *self,
	const gchar *method,
	const gchar *name,
	gboolean     value
);

G_GNUC_INTERNAL void
lattice_call_remote_list_devices_internal(
	LatticeCall *self
);

/* ── LatticeCallParticipant (lattice-call-participant.c) ─────────────── */

G_GNUC_INTERNAL LatticeCallParticipant *
lattice_call_participant_new_internal(
	const gchar *key,
	const gchar *user_id,
	const gchar *device_id,
	gboolean     is_local
);

G_GNUC_INTERNAL const gchar *
lattice_call_participant_get_key_internal(
	LatticeCallParticipant *self
);

G_GNUC_INTERNAL void
lattice_call_participant_set_profile_internal(
	LatticeCallParticipant *self,
	const gchar            *display_name,
	const gchar            *avatar_mxc
);

G_GNUC_INTERNAL void
lattice_call_participant_set_media_internal(
	LatticeCallParticipant *self,
	gboolean                has_audio,
	gboolean                has_video,
	gboolean                audio_muted,
	gboolean                video_muted,
	gboolean                encrypted
);

G_GNUC_INTERNAL void
lattice_call_participant_set_speaking_internal(
	LatticeCallParticipant *self,
	gboolean                speaking
);

G_GNUC_INTERNAL void
lattice_call_participant_set_trust_internal(
	LatticeCallParticipant *self,
	LatticeTrustLevel       trust
);

G_GNUC_INTERNAL gboolean
lattice_call_participant_push_frame_internal(
	LatticeCallParticipant *self,
	GBytes                 *rgba,
	guint                   width,
	guint                   height,
	guint                   stride
);

G_GNUC_INTERNAL void
lattice_call_participant_clear_frame_internal(
	LatticeCallParticipant *self
);

G_GNUC_INTERNAL void
lattice_call_participant_set_screen_share_internal(
	LatticeCallParticipant *self,
	gboolean                sharing
);

G_GNUC_INTERNAL gboolean
lattice_call_participant_push_screen_frame_internal(
	LatticeCallParticipant *self,
	GBytes                 *rgba,
	guint                   width,
	guint                   height,
	guint                   stride
);

G_GNUC_INTERNAL void
lattice_call_participant_clear_screen_frame_internal(
	LatticeCallParticipant *self
);

/* ── LatticeCallDevice (lattice-call-device.c) ───────────────────────── */

G_GNUC_INTERNAL void
lattice_call_device_set_selected_internal(
	LatticeCallDevice *self,
	gboolean           selected
);

G_GNUC_INTERNAL GObject *
lattice_call_device_get_handle_internal(
	LatticeCallDevice *self
);

G_GNUC_INTERNAL void
lattice_call_device_set_handle_internal(
	LatticeCallDevice *self,
	GObject           *handle
);

/* ── the MatrixRTC glue (lattice-call-rtc.c; stubs when CALLS=0) ────── */

G_GNUC_INTERNAL LatticeCallRtc *
lattice_call_rtc_new(
	LatticeCall    *call,
	LatticeAccount *account,
	MatrixClient   *client,
	MatrixRoom     *room
);

G_GNUC_INTERNAL void
lattice_call_rtc_free(
	LatticeCallRtc *self
);

G_GNUC_INTERNAL gboolean
lattice_call_rtc_e2ee_available(
	LatticeCallRtc *self
);

/* Whether the account's traffic goes through a proxy, which media cannot. */
G_GNUC_INTERNAL gboolean
lattice_call_rtc_is_proxied(
	LatticeCallRtc *self
);

G_GNUC_INTERNAL LatticeCallRtc *
lattice_call_get_rtc_internal(
	LatticeCall *self
);

G_GNUC_INTERNAL void
lattice_call_rtc_join(
	LatticeCallRtc    *self,
	LatticeCallIntent  intent,
	gboolean           allow_unencrypted,
	GTask             *task
);

G_GNUC_INTERNAL gboolean
lattice_call_rtc_needs_discovery(
	LatticeCallRtc *self
);

G_GNUC_INTERNAL void
lattice_call_rtc_discover(
	LatticeCallRtc *self,
	GTask          *task
);

G_GNUC_INTERNAL void
lattice_call_rtc_leave(
	LatticeCallRtc *self,
	GTask          *task
);

G_GNUC_INTERNAL void
lattice_call_rtc_set_microphone_muted(
	LatticeCallRtc *self,
	gboolean        muted
);

G_GNUC_INTERNAL void
lattice_call_rtc_set_camera_enabled(
	LatticeCallRtc *self,
	gboolean        enabled
);

G_GNUC_INTERNAL void
lattice_call_rtc_start_screen_share(
	LatticeCallRtc *self,
	const gchar    *parent_window,
	GTask          *task
);

G_GNUC_INTERNAL void
lattice_call_rtc_stop_screen_share(
	LatticeCallRtc *self
);

G_GNUC_INTERNAL gboolean
lattice_call_rtc_decline(
	LatticeCallRtc  *self,
	const gchar     *event_id,
	GError         **error
);

G_GNUC_INTERNAL void
lattice_call_rtc_list_devices(
	LatticeCallRtc *self,
	GListStore     *microphones,
	GListStore     *cameras
);

G_GNUC_INTERNAL gboolean
lattice_call_rtc_select_device(
	LatticeCallRtc     *self,
	LatticeCallDevice  *device,
	GError            **error
);

/* ── the demo (lattice-call-demo.c) ──────────────────────────────────── */

typedef struct
{
	const gchar *user_id;
	const gchar *name;
	const gchar *avatar_mxc;
	const gchar *pattern;   /* videotestsrc properties (a static string), or NULL: camera off */
	gboolean     audio_muted;
	gboolean     speaking;
	const gchar *screen;    /* videotestsrc properties of a shared screen, or NULL: not sharing */
} LatticeCallDemoPerson;

G_GNUC_INTERNAL LatticeCall *
lattice_call_new_demo_internal(
	const gchar                 *room_id,
	LatticeConfig               *config,
	gboolean                     room_encrypted,
	gboolean                     is_direct,
	const LatticeCallDemoPerson *people,
	guint                        n_people
);

G_GNUC_INTERNAL void
lattice_call_demo_free(
	LatticeCallDemo *self
);

G_GNUC_INTERNAL void
lattice_call_demo_join(
	LatticeCall       *call,
	LatticeCallIntent  intent,
	GTask             *task
);

G_GNUC_INTERNAL void
lattice_call_demo_leave(
	LatticeCall *call,
	GTask       *task
);

G_GNUC_INTERNAL void
lattice_call_demo_set_camera_enabled(
	LatticeCall *call,
	gboolean     enabled
);

G_GNUC_INTERNAL void
lattice_call_demo_set_screen_share(
	LatticeCall *call,
	gboolean     enabled
);

G_GNUC_INTERNAL void
lattice_call_demo_list_devices(
	GListStore *microphones,
	GListStore *cameras
);

G_GNUC_INTERNAL void
lattice_call_demo_ring(
	LatticeCall *call,
	const gchar *caller_id,
	const gchar *caller_name
);

G_GNUC_INTERNAL LatticeCall *
lattice_call_get_joined_internal(void);

G_GNUC_INTERNAL void
lattice_call_set_foreign_service_internal(
	LatticeCall *self,
	const gchar *service
);

G_GNUC_INTERNAL gboolean
lattice_call_service_url_equal_internal(
	const gchar *a,
	const gchar *b
);

/* lattice-demo-source.c: the demo's calls */
G_GNUC_INTERNAL LatticeCall *
lattice_demo_source_get_call_internal(
	LatticeDemoSource *self,
	const gchar       *room_id,
	LatticeConfig     *config
);

G_GNUC_INTERNAL LatticeCall *
lattice_demo_source_ring_internal(
	LatticeDemoSource *self,
	const gchar       *room_id,
	LatticeConfig     *config
);

G_END_DECLS

#endif /* LATTICE_CALL_PRIVATE_H */
