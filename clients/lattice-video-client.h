/* lattice-video-client.h - playing video, shared by the windowed frontends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_VIDEO_CLIENT_H
#define LATTICE_VIDEO_CLIENT_H

#include <lattice.h>

#ifdef LATTICE_HAVE_GST
#include <gst/gst.h>
#endif

G_BEGIN_DECLS

/* an uploaded file's frames at most this many pixels on a side (scaled down) */
#define LATTICE_VIDEO_MAX_SIDE (3840)

typedef struct _LatticeVideoPlayback LatticeVideoPlayback;

/* Something about it is another now: whether it plays, where it is, an error. */
typedef void (*LatticeVideoChanged)(gpointer user_data);

/* The newest picture: RGBA, @stride bytes a row.  @pixels may be kept. */
typedef void (*LatticeVideoFrame)(GBytes *pixels, guint width, guint height, guint stride, gpointer user_data);

#ifdef LATTICE_HAVE_GST

/* What a pipeline may fetch: see lattice_video_guard_pipeline(). */
typedef enum
{
	LATTICE_VIDEO_GUARD_FILE,    /* somebody's file: nothing at all beyond it */
	LATTICE_VIDEO_GUARD_PROXY    /* a link through a proxy: only what we connect ourselves */
} LatticeVideoGuard;

void lattice_video_guard_pipeline(GstElement *pipeline, LatticeVideoGuard guard);

/*
 * LatticeVideoPlayback:
 * One pipeline playing one format.  The control thread owns the pipeline
 * (it is built, changed and torn down there); the main loop owns
 * everything else.  Reference counted: the control jobs, the idle
 * callbacks and the frontend each hold one.  A frontend reads what is
 * marked "main loop" and changes nothing here itself.
 */
struct _LatticeVideoPlayback
{
	gatomicrefcount         ref;
	LatticeVideoChanged     changed;    /* main loop; not called once stopped */
	LatticeVideoFrame       frame;
	gpointer                user_data;
	gchar                  *video_uri;
	gchar                  *audio_uri;
	GStrv                   headers;
	gchar                  *proxy;
	GBytes                 *bytes;      /* an uploaded file, played from memory (or NULL) */
	GPtrArray              *removed;    /* a branch the file does not feed, out of the pipeline
	                                     * (kept alive: the control thread may still name it) */
	gdouble                 volume;     /* 0..1 */
	gboolean                muted;

	/* control thread */
	GstElement             *pipeline;
	GstElement             *volume_el;
	GstElement             *video_in;   /* the video branch's first element */
	GstElement             *audio_in;   /* the audio branch's first element */
	gint                    video_linked; /* atomic */
	gint                    audio_linked; /* atomic */

	GstElement             *audio_sink; /* where the sound's position is asked */

	/* frames: streaming thread -> main loop */
	GMutex                  lock;
	GstSample              *latest;
	gboolean                frame_pending;
	gint64                  frame_time; /* the newest frame's stream time, ns (-1 none) */

	/* main loop */
	guint                   bus_watch;
	guint                   poll_id;
	gboolean                playing;    /* wanted */
	gboolean                buffering;
	gboolean                ended;
	gboolean                prerolled;
	gint64                  position;   /* ns */
	gint64                  duration;   /* ns, 0 unknown */
	gint64                  sound;      /* the audio sink's position, ns (-1 none) */
	gint64                  pending_seek; /* ns, -1 none */
	gint                    seek_serial;  /* atomic: the newest seek asked for */
	gboolean                seeking;      /* main loop: a jump under way (the slider keeps its target) */
	gchar                  *error;
	gboolean                stopped;
	GHashTable             *levels;     /* main loop: element -> buffering percent */
	GCancellable           *cancel;     /* the chunked reads, cancelled at the stop */
};

LatticeVideoPlayback *
lattice_video_playback_new(
	LatticeVideoFormat  *format,
	GBytes              *bytes,
	gdouble              volume,
	gboolean             muted,
	const gchar         *proxy,
	gint64               start,
	gboolean             play,
	LatticeVideoChanged  changed,
	LatticeVideoFrame    frame,
	gpointer             user_data
);

void
lattice_video_playback_unref(
	gpointer data
);

/* The pipeline goes (on the control thread); nothing calls back after. */
void
lattice_video_playback_stop(
	LatticeVideoPlayback *pb
);

void
lattice_video_playback_set_playing(
	LatticeVideoPlayback *pb,
	gboolean              play
);

/* @position in ns; what is past the end is the end. */
void
lattice_video_playback_seek(
	LatticeVideoPlayback *pb,
	gint64                position
);

void
lattice_video_playback_set_volume(
	LatticeVideoPlayback *pb,
	gdouble               volume,
	gboolean              muted
);

#else /* !LATTICE_HAVE_GST */

/* A build without GStreamer has none, ever; what a frontend reads of it. */
struct _LatticeVideoPlayback
{
	gboolean  playing;
	gboolean  buffering;
	gboolean  ended;
	gboolean  prerolled;
	gint64    position;
	gint64    duration;
	gchar    *error;
};

#endif /* LATTICE_HAVE_GST */

G_END_DECLS

#endif /* LATTICE_VIDEO_CLIENT_H */
