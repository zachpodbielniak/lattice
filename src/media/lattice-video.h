/* lattice-video.h - video links: finding them, resolving them, qualities
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_VIDEO_H
#define LATTICE_VIDEO_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LATTICE_VIDEO_RESOLVE_TIMEOUT_S:
 *
 * How long yt-dlp may take to describe a video before it is stopped.
 */
#define LATTICE_VIDEO_RESOLVE_TIMEOUT_S (60)

/**
 * LATTICE_VIDEO_RESOLVE_MAX_RUNNING:
 *
 * The most yt-dlp lookups run at once; more wait their turn.
 */
#define LATTICE_VIDEO_RESOLVE_MAX_RUNNING (3)

/**
 * LATTICE_VIDEO_MAX_JSON_BYTES:
 *
 * The largest description yt-dlp may print (16 MiB); more is refused.
 */
#define LATTICE_VIDEO_MAX_JSON_BYTES (16 * 1024 * 1024)

/**
 * LATTICE_VIDEO_MAX_START_S:
 *
 * The latest start time a link may ask for (lattice_video_link_start()),
 * in seconds: a week.  A larger one starts at the beginning.
 */
#define LATTICE_VIDEO_MAX_START_S (7 * 24 * 60 * 60)

/**
 * LATTICE_VIDEO_TEST_SCHEME:
 *
 * The scheme of the demo's streams ("lattice-test://smpte"): a frontend
 * plays them from test sources, never from the network.  A description
 * from yt-dlp never carries it (only http and https streams are kept).
 */
#define LATTICE_VIDEO_TEST_SCHEME "lattice-test"

/* ── links ───────────────────────────────────────────────────────────── */

gchar *
lattice_video_link_find(
	const gchar         *text,
	const gchar * const *sites
);

gboolean
lattice_video_link_matches(
	const gchar         *url,
	const gchar * const *sites
);

gchar *
lattice_video_link_site_name(
	const gchar *url
);

guint
lattice_video_link_start(
	const gchar *url
);

/* ── one way to play a video ─────────────────────────────────────────── */

#define LATTICE_TYPE_VIDEO_FORMAT (lattice_video_format_get_type())
G_DECLARE_FINAL_TYPE(LatticeVideoFormat, lattice_video_format, LATTICE, VIDEO_FORMAT, GObject)

const gchar *
lattice_video_format_get_label(
	LatticeVideoFormat *self
);

guint
lattice_video_format_get_height(
	LatticeVideoFormat *self
);

guint
lattice_video_format_get_fps(
	LatticeVideoFormat *self
);

gboolean
lattice_video_format_get_audio_only(
	LatticeVideoFormat *self
);

const gchar *
lattice_video_format_get_video_uri(
	LatticeVideoFormat *self
);

const gchar *
lattice_video_format_get_audio_uri(
	LatticeVideoFormat *self
);

gchar **
lattice_video_format_get_headers(
	LatticeVideoFormat *self
);

/* ── a video, described ──────────────────────────────────────────────── */

#define LATTICE_TYPE_VIDEO_INFO (lattice_video_info_get_type())
G_DECLARE_FINAL_TYPE(LatticeVideoInfo, lattice_video_info, LATTICE, VIDEO_INFO, GObject)

LatticeVideoInfo *
lattice_video_info_new_from_json(
	const gchar  *page_url,
	const gchar  *json,
	gssize        length,
	GError      **error
);

LatticeVideoInfo *
lattice_video_info_new_demo(
	const gchar *page_url
);

const gchar *
lattice_video_info_get_page_url(
	LatticeVideoInfo *self
);

const gchar *
lattice_video_info_get_title(
	LatticeVideoInfo *self
);

const gchar *
lattice_video_info_get_uploader(
	LatticeVideoInfo *self
);

const gchar *
lattice_video_info_get_site_name(
	LatticeVideoInfo *self
);

const gchar *
lattice_video_info_get_thumbnail_url(
	LatticeVideoInfo *self
);

gint64
lattice_video_info_get_duration(
	LatticeVideoInfo *self
);

gboolean
lattice_video_info_get_is_live(
	LatticeVideoInfo *self
);

guint
lattice_video_info_get_start(
	LatticeVideoInfo *self
);

GListModel *
lattice_video_info_get_formats(
	LatticeVideoInfo *self
);

LatticeVideoFormat *
lattice_video_info_pick_format(
	LatticeVideoInfo *self,
	const gchar      *quality
);

const gchar *
lattice_video_info_get_direct_uri(
	LatticeVideoInfo *self
);

/* ── asking yt-dlp ───────────────────────────────────────────────────── */

void
lattice_video_resolve_async(
	LatticeApp          *app,
	const gchar         *page_url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeVideoInfo *
lattice_video_resolve_finish(
	GAsyncResult  *result,
	GError       **error
);

void
lattice_video_fetch_thumbnail_async(
	LatticeApp          *app,
	LatticeVideoInfo    *info,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_video_link_thumbnail_url(
	const gchar *page_url
);

void
lattice_video_fetch_thumbnail_url_async(
	LatticeApp          *app,
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_video_fetch_thumbnail_finish(
	GAsyncResult  *result,
	GError       **error
);

gchar **
lattice_video_ytdlp_argv(
	LatticeConfig  *config,
	const gchar    *page_url,
	GError        **error
);

gchar *
lattice_video_format_duration(
	gint64 seconds
);

/* ── downloading ─────────────────────────────────────────────────────── */

gchar *
lattice_video_download_format(
	const gchar *quality,
	gboolean     can_merge
);

gchar **
lattice_video_download_argv(
	LatticeConfig  *config,
	const gchar    *page_url,
	const gchar    *path,
	gboolean        can_merge,
	GError        **error
);

gchar *
lattice_video_suggest_filename(
	const gchar *page_url
);

void
lattice_video_download_async(
	LatticeApp          *app,
	const gchar         *page_url,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_video_download_finish(
	GAsyncResult  *result,
	GError       **error
);

/* ── a stream read in bounded ranges ─────────────────────────────────── */

/**
 * LATTICE_VIDEO_CHUNK_BYTES:
 *
 * The size of one range request of a #LatticeVideoStream (10 MiB).
 */
#define LATTICE_VIDEO_CHUNK_BYTES (10 * 1024 * 1024)

#define LATTICE_TYPE_VIDEO_STREAM (lattice_video_stream_get_type())
G_DECLARE_FINAL_TYPE(LatticeVideoStream, lattice_video_stream, LATTICE, VIDEO_STREAM, GObject)

gboolean
lattice_video_uri_wants_chunks(
	const gchar *uri
);

LatticeVideoStream *
lattice_video_stream_new(
	const gchar         *uri,
	const gchar * const *headers,
	const gchar         *proxy
);

gint64
lattice_video_stream_get_size(
	LatticeVideoStream *self
);

gssize
lattice_video_stream_read(
	LatticeVideoStream  *self,
	gint64               offset,
	guint8              *buffer,
	gsize                count,
	GCancellable        *cancellable,
	GError             **error
);

gboolean
lattice_video_stream_load_index(
	LatticeVideoStream  *self,
	GCancellable        *cancellable,
	GError             **error
);

GBytes *
lattice_video_stream_get_init(
	LatticeVideoStream *self
);

guint
lattice_video_stream_get_n_fragments(
	LatticeVideoStream *self
);

gint64
lattice_video_stream_get_duration(
	LatticeVideoStream *self
);

gint64
lattice_video_stream_find_fragment(
	LatticeVideoStream *self,
	gint64              time,
	gint64             *fragment_time
);

G_END_DECLS

#endif /* LATTICE_VIDEO_H */
