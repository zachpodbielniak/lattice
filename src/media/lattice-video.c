/* lattice-video.c - video links: finding them, resolving them, qualities
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message that links a video on a site lattice knows (media.video.sites:
 * YouTube, X, Odysee, Vimeo, ...) gets a player in the transcript.  This
 * file is the toolkit-free part:
 *
 *   - finding the link (lattice_video_link_find(): the first http(s) link
 *     whose host is a listed site or one of its subdomains, outside
 *     inline code) and naming the site;
 *   - asking yt-dlp what the page holds (lattice_video_resolve_async():
 *     yt-dlp runs as a child, never through a shell, with the page URL
 *     after "--"; its JSON is parsed on a worker thread; it is stopped
 *     after LATTICE_VIDEO_RESOLVE_TIMEOUT_S; answers are cached for a
 *     while, since the stream URLs expire);
 *   - turning yt-dlp's formats into the qualities a person picks from
 *     ("1080p60 (Full HD)", "720p (HD)", ..., "Audio only"): per height
 *     the most widely decodable codec (H.264, then VP9, then AV1), a
 *     video-only stream paired with the best audio-only one.
 *
 * Everything in a description comes from a stranger's web page by way of
 * yt-dlp, so it is checked: only http and https streams and thumbnails
 * are kept (never file:, data: or anything a player would open locally),
 * text is valid one-line UTF-8 and length-capped, request headers are
 * kept only when harmless (no cookies, no line breaks).
 *
 * Nothing is fetched until a frontend asks (media.video.load): resolving
 * contacts the site, like a link preview does.
 */

#include "lattice.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

/* how long a description is reused: stream URLs expire after hours */
#define CACHE_SECONDS (30 * 60)
#define TEXT_MAX      (512)
#define URL_MAX       (16384)
#define HEADER_MAX    (2048)

/* ── links ───────────────────────────────────────────────────────────── */

/* the host of an http(s) URL, lower case, or NULL */
static gchar *
url_host(
	const gchar *url
){
	g_autoptr(GUri) uri = NULL;

	if (url == NULL)
		return NULL;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0')
		return NULL;
	if (g_strcmp0(g_uri_get_scheme(uri), "https") != 0 && g_strcmp0(g_uri_get_scheme(uri), "http") != 0)
		return NULL;
	return g_ascii_strdown(g_uri_get_host(uri), -1);
}

/**
 * lattice_video_link_matches:
 * @url: a URL
 * @sites: (array zero-terminated=1) (nullable): host names
 *   (media.video.sites)
 *
 * Whether @url is http(s) and its host is one of @sites or a subdomain
 * of one ("m.youtube.com" for "youtube.com"; never "notyoutube.com" or
 * "youtube.com.example").
 *
 * Returns: %TRUE for a video link
 */
gboolean
lattice_video_link_matches(
	const gchar         *url,
	const gchar * const *sites
){
	g_autofree gchar *host = url_host(url);
	guint i;

	if (host == NULL || sites == NULL)
		return FALSE;
	for (i = 0; sites[i] != NULL; i++)
	{
		g_autofree gchar *site = g_ascii_strdown(sites[i], -1);
		gsize hl = strlen(host);
		gsize sl = strlen(site);

		if (sl == 0)
			continue;
		if (strcmp(host, site) == 0)
			return TRUE;
		if (hl > sl + 1 && host[hl - sl - 1] == '.' && strcmp(host + hl - sl, site) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_video_link_find:
 * @text: (nullable): a message's plain text
 * @sites: (array zero-terminated=1) (nullable): host names
 *
 * The first link in @text that lattice_video_link_matches(), skipping
 * links inside inline code.
 *
 * Returns: (transfer full) (nullable): the URL, or %NULL
 */
gchar *
lattice_video_link_find(
	const gchar         *text,
	const gchar * const *sites
){
	g_autoptr(GListModel) links = NULL;
	guint ticks = 0;
	guint i;
	guint j = 0;

	if (text == NULL || sites == NULL || sites[0] == NULL)
		return NULL;
	links = lattice_text_find_links(text);
	for (i = 0; i < g_list_model_get_n_items(links); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(links, i);
		const gchar *url = lattice_text_span_get_link(span);

		/* the backticks so far: counted on from the last link */
		for (; j < lattice_text_span_get_start(span) && text[j] != '\0'; j++)
			if (text[j] == '`')
				ticks++;
		if (ticks % 2 == 1)
			continue;
		if (lattice_video_link_matches(url, sites))
			return g_strdup(url);
	}
	return NULL;
}

/*
 * start_value:
 *
 * One start time as links write it: plain seconds ("90", "90s") or
 * hours, minutes and seconds in that order ("1h2m3s", "2m", "1m30s",
 * "1m30": a bare last number is seconds).
 * Each number is at most 9 digits and the sum at most
 * LATTICE_VIDEO_MAX_START_S; anything else is no start (0).
 */
static guint
start_value(
	const gchar *text
){
	static const gchar units[] = { 'h', 'm', 's' };
	static const guint64 factor[] = { 3600, 60, 1 };
	const gchar *p = text;
	guint64 total = 0;
	guint next = 0;
	gboolean any = FALSE;

	if (text == NULL || *text == '\0')
		return 0;
	while (*p != '\0')
	{
		guint64 n = 0;
		guint digits = 0;
		guint u;

		while (g_ascii_isdigit(*p))
		{
			if (++digits > 9)
				return 0;
			n = n * 10 + (guint64)(*p - '0');
			p++;
		}
		if (digits == 0)
			return 0;
		/* a bare number at the end: seconds ("90", or "1m30") */
		if (*p == '\0')
		{
			if (next >= G_N_ELEMENTS(units))
				return 0;
			total += n;
			any = TRUE;
			break;
		}
		for (u = next; u < G_N_ELEMENTS(units); u++)
			if (g_ascii_tolower(*p) == units[u])
				break;
		if (u == G_N_ELEMENTS(units))
			return 0;
		total += n * factor[u];
		next = u + 1;
		any = TRUE;
		p++;
	}
	if (!any || total > LATTICE_VIDEO_MAX_START_S)
		return 0;
	return (guint)total;
}

/* the value of @name in an &-separated list of name=value pairs */
static guint
start_in_params(
	const gchar *params,
	const gchar *name
){
	g_auto(GStrv) pairs = NULL;
	guint i;

	if (params == NULL || *params == '\0' || strlen(params) > URL_MAX)
		return 0;
	pairs = g_strsplit(params, "&", 64);
	for (i = 0; pairs[i] != NULL; i++)
	{
		gsize len = strlen(name);

		if (strncmp(pairs[i], name, len) == 0 && pairs[i][len] == '=')
			return start_value(pairs[i] + len + 1);
	}
	return 0;
}

/**
 * lattice_video_link_start:
 * @url: (nullable): a video link
 *
 * Where a link asks the video to start: YouTube's and Twitch's "?t=90",
 * "?t=1m30s" or "&t=1h2m3s", an embed's "?start=90", or Vimeo's
 * "#t=1m30s".  The link is a stranger's text: only digits with h, m and
 * s are read, each number at most 9 digits, the total at most
 * %LATTICE_VIDEO_MAX_START_S; anything else, or a link that is not
 * http(s), starts at the beginning.
 *
 * Returns: the start in seconds, 0 for the beginning
 */
guint
lattice_video_link_start(
	const gchar *url
){
	g_autoptr(GUri) uri = NULL;
	guint start;

	if (url == NULL || strlen(url) > URL_MAX)
		return 0;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || (g_strcmp0(g_uri_get_scheme(uri), "https") != 0 &&
	                    g_strcmp0(g_uri_get_scheme(uri), "http") != 0))
		return 0;
	start = start_in_params(g_uri_get_query(uri), "t");
	if (start == 0)
		start = start_in_params(g_uri_get_query(uri), "start");
	if (start == 0)
		start = start_in_params(g_uri_get_fragment(uri), "t");
	return start;
}

static const struct
{
	const gchar *site;
	const gchar *name;
} site_names[] = {
	{ "youtube.com", "YouTube" },
	{ "youtu.be", "YouTube" },
	{ "x.com", "X" },
	{ "twitter.com", "X" },
	{ "odysee.com", "Odysee" },
	{ "vimeo.com", "Vimeo" },
	{ "twitch.tv", "Twitch" },
	{ "rumble.com", "Rumble" },
	{ "dailymotion.com", "Dailymotion" },
	{ "streamable.com", "Streamable" },
	{ "reddit.com", "Reddit" },
	{ "v.redd.it", "Reddit" },
	{ "bitchute.com", "BitChute" },
	{ "tiktok.com", "TikTok" },
	{ "instagram.com", "Instagram" },
	{ "facebook.com", "Facebook" },
	{ "bsky.app", "Bluesky" },
	{ "kick.com", "Kick" },
	{ "soundcloud.com", "SoundCloud" },
	{ "bandcamp.com", "Bandcamp" },
};

/**
 * lattice_video_link_site_name:
 * @url: a URL
 *
 * The site's name as people say it ("YouTube", "X", "Odysee"), else the
 * host without "www.".
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for no http(s)
 *   URL
 */
gchar *
lattice_video_link_site_name(
	const gchar *url
){
	g_autofree gchar *host = url_host(url);
	guint i;

	if (host == NULL)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(site_names); i++)
	{
		const gchar *one[2] = { site_names[i].site, NULL };

		if (lattice_video_link_matches(url, one))
			return g_strdup(site_names[i].name);
	}
	return g_strdup(g_str_has_prefix(host, "www.") ? host + 4 : host);
}

/**
 * lattice_video_format_duration:
 * @seconds: a duration
 *
 * Returns: (transfer full): "4:05" or "1:02:03"; "" for none
 */
gchar *
lattice_video_format_duration(
	gint64 seconds
){
	if (seconds <= 0)
		return g_strdup("");
	if (seconds >= 3600)
		return g_strdup_printf("%" G_GINT64_FORMAT ":%02d:%02d", seconds / 3600, (gint)((seconds / 60) % 60),
		                       (gint)(seconds % 60));
	return g_strdup_printf("%d:%02d", (gint)(seconds / 60), (gint)(seconds % 60));
}

/* ── LatticeVideoFormat ──────────────────────────────────────────────── */

/**
 * LatticeVideoFormat:
 *
 * One quality of a video: its label for a menu, its height and frame
 * rate, and the stream (or the video and audio streams) a player opens.
 */
struct _LatticeVideoFormat
{
	GObject   parent_instance;

	gchar    *label;
	guint     height;
	guint     fps;
	gboolean  audio_only;
	gchar    *video_uri;   /* (nullable) */
	gchar    *audio_uri;   /* (nullable) a separate audio stream */
	GStrv     headers;     /* "Name: value" */
};

G_DEFINE_FINAL_TYPE(LatticeVideoFormat, lattice_video_format, G_TYPE_OBJECT)

static void
lattice_video_format_finalize(
	GObject *object
){
	LatticeVideoFormat *self = LATTICE_VIDEO_FORMAT(object);

	g_free(self->label);
	g_free(self->video_uri);
	g_free(self->audio_uri);
	g_strfreev(self->headers);
	G_OBJECT_CLASS(lattice_video_format_parent_class)->finalize(object);
}

static void
lattice_video_format_class_init(
	LatticeVideoFormatClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_video_format_finalize;
}

static void
lattice_video_format_init(
	LatticeVideoFormat *self
){
	(void)self;
}

/**
 * lattice_video_format_get_label:
 * @self: a #LatticeVideoFormat
 *
 * Returns: (transfer none): "1080p60 (Full HD)", "720p (HD)", "Audio only"
 */
const gchar *
lattice_video_format_get_label(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), NULL);
	return self->label;
}

/**
 * lattice_video_format_get_height:
 * @self: a #LatticeVideoFormat
 *
 * Returns: the picture's height in pixels (0 for audio only)
 */
guint
lattice_video_format_get_height(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), 0);
	return self->height;
}

/**
 * lattice_video_format_get_fps:
 * @self: a #LatticeVideoFormat
 *
 * Returns: frames per second (0 when unknown)
 */
guint
lattice_video_format_get_fps(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), 0);
	return self->fps;
}

/**
 * lattice_video_format_get_audio_only:
 * @self: a #LatticeVideoFormat
 *
 * Returns: whether it is sound alone
 */
gboolean
lattice_video_format_get_audio_only(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), FALSE);
	return self->audio_only;
}

/**
 * lattice_video_format_get_video_uri:
 * @self: a #LatticeVideoFormat
 *
 * Returns: (transfer none) (nullable): the stream with the picture (and
 *   the sound, when lattice_video_format_get_audio_uri() is %NULL); for
 *   audio only, %NULL
 */
const gchar *
lattice_video_format_get_video_uri(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), NULL);
	return self->video_uri;
}

/**
 * lattice_video_format_get_audio_uri:
 * @self: a #LatticeVideoFormat
 *
 * Returns: (transfer none) (nullable): the sound, as a stream of its own
 *   (played together with the video stream), or %NULL
 */
const gchar *
lattice_video_format_get_audio_uri(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), NULL);
	return self->audio_uri;
}

/**
 * lattice_video_format_get_headers:
 * @self: a #LatticeVideoFormat
 *
 * Returns: (transfer full) (array zero-terminated=1): HTTP request
 *   headers the streams need ("User-Agent: ..."); never cookies
 */
gchar **
lattice_video_format_get_headers(
	LatticeVideoFormat *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_FORMAT(self), NULL);
	return g_strdupv(self->headers);
}

/* ── LatticeVideoInfo ────────────────────────────────────────────────── */

/**
 * LatticeVideoInfo:
 *
 * What a video page holds, as yt-dlp described it: title, uploader,
 * duration, thumbnail and the qualities it can be played in.
 */
struct _LatticeVideoInfo
{
	GObject     parent_instance;

	gchar      *page_url;
	gchar      *title;
	gchar      *uploader;
	gchar      *site_name;
	gchar      *thumbnail_url;
	gint64      duration;
	gboolean    is_live;
	GListStore *formats;     /* LatticeVideoFormat, best first, audio last */
	gchar      *direct_uri;  /* (nullable) one stream with picture and sound */
};

G_DEFINE_FINAL_TYPE(LatticeVideoInfo, lattice_video_info, G_TYPE_OBJECT)

static void
lattice_video_info_finalize(
	GObject *object
){
	LatticeVideoInfo *self = LATTICE_VIDEO_INFO(object);

	g_free(self->page_url);
	g_free(self->title);
	g_free(self->uploader);
	g_free(self->site_name);
	g_free(self->thumbnail_url);
	g_clear_object(&self->formats);
	g_free(self->direct_uri);
	G_OBJECT_CLASS(lattice_video_info_parent_class)->finalize(object);
}

static void
lattice_video_info_class_init(
	LatticeVideoInfoClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_video_info_finalize;
}

static void
lattice_video_info_init(
	LatticeVideoInfo *self
){
	self->formats = g_list_store_new(LATTICE_TYPE_VIDEO_FORMAT);
}

/* a member as one line of valid text, capped, or NULL */
static gchar *
json_text(
	JsonObject  *obj,
	const gchar *key
){
	JsonNode *node = json_object_get_member(obj, key);
	const gchar *s;
	GString *out;
	const gchar *p;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	s = json_node_get_string(node);
	if (s == NULL || !g_utf8_validate(s, -1, NULL))
		return NULL;
	out = g_string_new(NULL);
	for (p = s; *p != '\0' && out->len < TEXT_MAX; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c))
			g_string_append_c(out, ' ');
		else
			g_string_append_unichar(out, c);
	}
	g_strstrip(out->str);
	if (out->str[0] == '\0')
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

static gdouble
json_number(
	JsonObject  *obj,
	const gchar *key
){
	JsonNode *node = json_object_get_member(obj, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return 0;
	if (json_node_get_value_type(node) == G_TYPE_INT64)
		return (gdouble)json_node_get_int(node);
	if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
		return json_node_get_double(node);
	return 0;
}

/*
 * json_url:
 * A URL from yt-dlp's description, whole or not at all: never cut (a
 * signed stream URL cut short is refused by its server), at most
 * URL_MAX bytes, valid UTF-8 without control characters.
 */
static gchar *
json_url(
	JsonObject  *obj,
	const gchar *key
){
	JsonNode *node = json_object_get_member(obj, key);
	const gchar *s;
	const gchar *p;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	s = json_node_get_string(node);
	if (s == NULL || strlen(s) > URL_MAX || !g_utf8_validate(s, -1, NULL))
		return NULL;
	for (p = s; *p != '\0'; p++)
		if ((guchar)*p < 0x20 || *p == 0x7f)
			return NULL;
	return g_strdup(s);
}

/* a URL a player may open: http(s) only, no credentials, capped */
static gchar *
safe_stream_url(
	const gchar *url
){
	g_autoptr(GUri) uri = NULL;

	if (url == NULL || strlen(url) > URL_MAX)
		return NULL;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0' ||
	    g_uri_get_userinfo(uri) != NULL)
		return NULL;
	if (g_strcmp0(g_uri_get_scheme(uri), "https") != 0 && g_strcmp0(g_uri_get_scheme(uri), "http") != 0)
		return NULL;
	return g_strdup(url);
}

/* the request headers a stream needs, minus cookies and anything odd */
static GStrv
safe_headers(
	JsonObject *format,
	JsonObject *top
){
	JsonNode *node = json_object_get_member(format, "http_headers");
	GStrvBuilder *builder = g_strv_builder_new();
	GStrv out;
	GList *members;
	GList *l;

	if (node == NULL && top != NULL)
		node = json_object_get_member(top, "http_headers");
	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *headers = json_node_get_object(node);

		members = json_object_get_members(headers);
		for (l = members; l != NULL; l = l->next)
		{
			const gchar *name = l->data;
			g_autofree gchar *value = json_text(headers, name);
			const gchar *p;
			gboolean ok = value != NULL && strlen(name) <= 64 && strlen(value) <= HEADER_MAX;

			for (p = name; ok && *p != '\0'; p++)
				ok = g_ascii_isalnum(*p) || *p == '-';
			if (!ok || g_ascii_strcasecmp(name, "Cookie") == 0 || g_ascii_strcasecmp(name, "Authorization") == 0)
				continue;
			g_strv_builder_take(builder, g_strdup_printf("%s: %s", name, value));
		}
		g_list_free(members);
	}
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/* how widely a codec plays: H.264 everywhere, then VP9, then AV1 */
static gint
codec_rank(
	const gchar *codec
){
	if (codec == NULL)
		return 1;
	if (g_str_has_prefix(codec, "avc") || g_str_has_prefix(codec, "h264"))
		return 4;
	if (g_str_has_prefix(codec, "vp9") || g_str_has_prefix(codec, "vp09"))
		return 3;
	if (g_str_has_prefix(codec, "av01"))
		return 2;
	return 1;
}

static gboolean
codec_none(
	const gchar *codec
){
	return codec != NULL && strcmp(codec, "none") == 0;
}

/* a protocol a GStreamer player opens directly (HLS included) */
static gboolean
protocol_ok(
	const gchar *protocol
){
	return protocol == NULL || strcmp(protocol, "https") == 0 || strcmp(protocol, "http") == 0 ||
	       strcmp(protocol, "m3u8") == 0 || strcmp(protocol, "m3u8_native") == 0;
}

static gchar *
height_label(
	guint    height,
	guint    fps,
	gboolean audio_only
){
	const gchar *name;

	if (audio_only)
		return g_strdup("Audio only");
	name = height >= 2160 ? " (4K)" : height >= 1440 ? " (QHD)" : height >= 1080 ? " (Full HD)"
	     : height >= 720 ? " (HD)" : height >= 480 ? " (SD)" : "";
	if (fps > 30)
		return g_strdup_printf("%up%u%s", height, fps, name);
	return g_strdup_printf("%up%s", height, name);
}

/* one usable format of yt-dlp's list, read */
typedef struct
{
	JsonObject *obj;
	gchar      *url;
	gchar      *vcodec;
	gchar      *acodec;
	guint       height;
	guint       fps;
	gdouble     tbr;
	gboolean    hls;        /* a playlist of segments, not one file */
	gboolean    has_video;
	gboolean    has_audio;
} Candidate;

static void
candidate_free(
	gpointer data
){
	Candidate *c = data;

	g_free(c->url);
	g_free(c->vcodec);
	g_free(c->acodec);
	g_free(c);
}

static Candidate *
read_candidate(
	JsonObject *f
){
	g_autofree gchar *protocol = json_text(f, "protocol");
	g_autofree gchar *raw = json_url(f, "url");
	Candidate *c;

	if (!protocol_ok(protocol))
		return NULL;
	c = g_new0(Candidate, 1);
	c->obj = f;
	c->url = safe_stream_url(raw);
	c->vcodec = json_text(f, "vcodec");
	c->acodec = json_text(f, "acodec");
	c->height = (guint)CLAMP(json_number(f, "height"), 0, 10000);
	c->fps = (guint)CLAMP(json_number(f, "fps") + 0.5, 0, 1000);
	c->tbr = json_number(f, "tbr");
	c->hls = protocol != NULL && g_str_has_prefix(protocol, "m3u8");
	/* yt-dlp says "none" for a missing track; unknown means "maybe" */
	c->has_video = !codec_none(c->vcodec) && (c->height > 0 || c->vcodec != NULL);
	c->has_audio = !codec_none(c->acodec);
	if (c->url == NULL || (!c->has_video && !c->has_audio))
	{
		candidate_free(c);
		return NULL;
	}
	/* a storyboard or an image "format" has neither real codec */
	if (c->vcodec == NULL && c->acodec == NULL && c->height == 0)
	{
		candidate_free(c);
		return NULL;
	}
	return c;
}

static void
add_format(
	LatticeVideoInfo *self,
	Candidate        *video,
	Candidate        *audio,
	JsonObject       *top
){
	LatticeVideoFormat *format = g_object_new(LATTICE_TYPE_VIDEO_FORMAT, NULL);

	format->audio_only = video == NULL;
	format->height = video != NULL ? video->height : 0;
	format->fps = video != NULL ? video->fps : 0;
	format->label = height_label(format->height, format->fps, format->audio_only);
	format->video_uri = video != NULL ? g_strdup(video->url) : NULL;
	format->audio_uri = audio != NULL ? g_strdup(audio->url) : NULL;
	format->headers = safe_headers(video != NULL ? video->obj : audio->obj, top);
	g_list_store_append(self->formats, format);
	g_object_unref(format);
}

/*
 * pick_formats:
 *
 * One entry per height, best first: at each height the most widely
 * decodable codec, then the higher bitrate; a video-only stream is paired
 * with the best audio-only stream (preferring AAC, which plays
 * everywhere), and is used only when there is one.  "Audio only" last.
 */
static void
pick_formats(
	LatticeVideoInfo *self,
	JsonArray        *list,
	JsonObject       *top
){
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(candidate_free);
	g_autoptr(GArray) heights = g_array_new(FALSE, FALSE, sizeof(guint));
	Candidate *best_audio = NULL;
	Candidate *best_progressive = NULL;
	guint i;
	guint j;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		Candidate *c;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		c = read_candidate(json_node_get_object(node));
		if (c != NULL)
			g_ptr_array_add(all, c);
	}
	/* the sound: audio-only, AAC first, then the higher bitrate */
	for (i = 0; i < all->len; i++)
	{
		Candidate *c = g_ptr_array_index(all, i);
		gboolean aac;
		gboolean best_aac;

		if (c->has_video || !c->has_audio)
			continue;
		aac = c->acodec != NULL && g_str_has_prefix(c->acodec, "mp4a");
		best_aac = best_audio != NULL && best_audio->acodec != NULL && g_str_has_prefix(best_audio->acodec, "mp4a");
		if (best_audio == NULL || (best_audio->hls && !c->hls) ||
		    (best_audio->hls == c->hls && ((aac && !best_aac) || (aac == best_aac && c->tbr > best_audio->tbr))))
			best_audio = c;
	}
	/* the heights there are, highest first */
	for (i = 0; i < all->len; i++)
	{
		Candidate *c = g_ptr_array_index(all, i);
		gboolean seen = FALSE;

		if (!c->has_video || c->height < 100)
			continue;
		for (j = 0; j < heights->len && !seen; j++)
			seen = g_array_index(heights, guint, j) == c->height;
		if (!seen)
			g_array_append_val(heights, c->height);
	}
	for (i = 0; i < heights->len; i++)
		for (j = i + 1; j < heights->len; j++)
			if (g_array_index(heights, guint, j) > g_array_index(heights, guint, i))
			{
				guint t = g_array_index(heights, guint, i);

				g_array_index(heights, guint, i) = g_array_index(heights, guint, j);
				g_array_index(heights, guint, j) = t;
			}
	for (i = 0; i < heights->len; i++)
	{
		guint h = g_array_index(heights, guint, i);
		Candidate *best = NULL;

		for (j = 0; j < all->len; j++)
		{
			Candidate *c = g_ptr_array_index(all, j);
			gint rank;
			gint best_rank;

			if (!c->has_video || c->height != h || (!c->has_audio && best_audio == NULL))
				continue;
			/* one file before a playlist (YouTube's HLS playlists refuse
			 * players other than its own), then the codec, the frame
			 * rate and the bitrate */
			rank = codec_rank(c->vcodec) + (c->hls ? 0 : 10);
			best_rank = best != NULL ? codec_rank(best->vcodec) + (best->hls ? 0 : 10) : -1;
			if (best == NULL || rank > best_rank || (rank == best_rank && c->fps > best->fps) ||
			    (rank == best_rank && c->fps == best->fps && c->tbr > best->tbr))
				best = c;
		}
		if (best == NULL)
			continue;
		add_format(self, best, best->has_audio ? NULL : best_audio, top);
		if (best->has_audio && (best_progressive == NULL || best->height > best_progressive->height))
			best_progressive = best;
	}
	if (best_audio != NULL)
		add_format(self, NULL, best_audio, top);
	/* one stream with both, for players that take a stream URL */
	for (i = 0; best_progressive == NULL && i < all->len; i++)
	{
		Candidate *c = g_ptr_array_index(all, i);

		if (c->has_video && c->has_audio && (best_progressive == NULL || c->height > best_progressive->height))
			best_progressive = c;
	}
	if (best_progressive != NULL)
		self->direct_uri = g_strdup(best_progressive->url);
}

/**
 * lattice_video_info_new_from_json:
 * @page_url: the video page's URL
 * @json: (array length=length): yt-dlp's `--dump-single-json` output
 * @length: its length, or -1 when NUL-terminated
 * @error: return location for a #GError
 *
 * Reads yt-dlp's description of a page (see the file's comment for what
 * is checked).  %LATTICE_ERROR_INVALID for something that is not a
 * description, %LATTICE_ERROR_NOT_SUPPORTED for a page without a playable
 * format (or a playlist).
 *
 * Returns: (transfer full) (nullable): the description
 */
LatticeVideoInfo *
lattice_video_info_new_from_json(
	const gchar  *page_url,
	const gchar  *json,
	gssize        length,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(LatticeVideoInfo) self = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *thumb = NULL;
	JsonObject *top;
	JsonNode *root;
	JsonNode *formats;

	g_return_val_if_fail(json != NULL, NULL);
	if (length < 0)
		length = (gssize)strlen(json);
	if (length > LATTICE_VIDEO_MAX_JSON_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the video's description is too large");
		return NULL;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, length, NULL) || (root = json_parser_get_root(parser)) == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "yt-dlp did not describe a video");
		return NULL;
	}
	top = json_node_get_object(root);
	type = json_text(top, "_type");
	if (type != NULL && strcmp(type, "video") != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "that link is a playlist, not a video");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_VIDEO_INFO, NULL);
	self->page_url = g_strdup(page_url);
	self->title = json_text(top, "title");
	self->uploader = json_text(top, "uploader");
	if (self->uploader == NULL)
		self->uploader = json_text(top, "channel");
	self->site_name = lattice_video_link_site_name(page_url);
	if (self->site_name == NULL)
		self->site_name = json_text(top, "extractor_key");
	thumb = json_url(top, "thumbnail");
	self->thumbnail_url = safe_stream_url(thumb);
	self->duration = (gint64)CLAMP(json_number(top, "duration"), 0, G_MAXINT32);
	{
		JsonNode *live = json_object_get_member(top, "is_live");

		self->is_live = live != NULL && JSON_NODE_HOLDS_VALUE(live) &&
		                json_node_get_value_type(live) == G_TYPE_BOOLEAN && json_node_get_boolean(live);
	}
	formats = json_object_get_member(top, "formats");
	if (formats != NULL && JSON_NODE_HOLDS_ARRAY(formats))
		pick_formats(self, json_node_get_array(formats), top);
	else
	{
		/* a site with one stream: the description is the format */
		JsonArray *one = json_array_new();

		json_array_add_object_element(one, json_object_ref(top));
		pick_formats(self, one, top);
		json_array_unref(one);
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->formats)) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "no format of that video can be played here");
		return NULL;
	}
	return g_steal_pointer(&self);
}

/**
 * lattice_video_info_new_demo:
 * @page_url: the link in the demo's message
 *
 * The demo's video: test patterns at three qualities and a tone, played
 * from test sources (%LATTICE_VIDEO_TEST_SCHEME), never the network.
 *
 * Returns: (transfer full): the description
 */
LatticeVideoInfo *
lattice_video_info_new_demo(
	const gchar *page_url
){
	static const guint demo_heights[] = { 1080, 720, 360 };
	LatticeVideoInfo *self = g_object_new(LATTICE_TYPE_VIDEO_INFO, NULL);
	guint i;

	self->page_url = g_strdup(page_url);
	self->title = g_strdup("Lattice in 90 seconds (demo)");
	self->uploader = g_strdup("lattice");
	self->site_name = lattice_video_link_site_name(page_url);
	self->duration = 90;
	for (i = 0; i < G_N_ELEMENTS(demo_heights); i++)
	{
		LatticeVideoFormat *f = g_object_new(LATTICE_TYPE_VIDEO_FORMAT, NULL);

		f->height = demo_heights[i];
		f->fps = 30;
		f->label = height_label(f->height, f->fps, FALSE);
		f->video_uri = g_strdup_printf("%s://smpte?height=%u", LATTICE_VIDEO_TEST_SCHEME, f->height);
		f->audio_uri = g_strdup(LATTICE_VIDEO_TEST_SCHEME "://tone");
		f->headers = g_new0(gchar *, 1);
		g_list_store_append(self->formats, f);
		g_object_unref(f);
	}
	{
		LatticeVideoFormat *f = g_object_new(LATTICE_TYPE_VIDEO_FORMAT, NULL);

		f->audio_only = TRUE;
		f->label = height_label(0, 0, TRUE);
		f->audio_uri = g_strdup(LATTICE_VIDEO_TEST_SCHEME "://tone");
		f->headers = g_new0(gchar *, 1);
		g_list_store_append(self->formats, f);
		g_object_unref(f);
	}
	return self;
}

/**
 * lattice_video_info_get_page_url:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none): the page the link pointed at
 */
const gchar *
lattice_video_info_get_page_url(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->page_url;
}

/**
 * lattice_video_info_get_title:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none) (nullable): the title
 */
const gchar *
lattice_video_info_get_title(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->title;
}

/**
 * lattice_video_info_get_uploader:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none) (nullable): the channel or account
 */
const gchar *
lattice_video_info_get_uploader(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->uploader;
}

/**
 * lattice_video_info_get_site_name:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none) (nullable): "YouTube", "Odysee", ...
 */
const gchar *
lattice_video_info_get_site_name(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->site_name;
}

/**
 * lattice_video_info_get_thumbnail_url:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none) (nullable): an https thumbnail (fetching it
 *   contacts the site)
 */
const gchar *
lattice_video_info_get_thumbnail_url(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->thumbnail_url;
}

/**
 * lattice_video_info_get_duration:
 * @self: a #LatticeVideoInfo
 *
 * Returns: the length in seconds (0 when unknown or live)
 */
gint64
lattice_video_info_get_duration(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), 0);
	return self->duration;
}

/**
 * lattice_video_info_get_is_live:
 * @self: a #LatticeVideoInfo
 *
 * Returns: whether it is a live stream
 */
gboolean
lattice_video_info_get_is_live(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), FALSE);
	return self->is_live;
}

/**
 * lattice_video_info_get_start:
 * @self: a #LatticeVideoInfo
 *
 * Where playing starts: the page link's start time
 * (lattice_video_link_start()), unless the video is live or the time is
 * past its known length, which play from the beginning (live: from now).
 *
 * Returns: the start in seconds, 0 for the beginning
 */
guint
lattice_video_info_get_start(
	LatticeVideoInfo *self
){
	guint start;

	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), 0);
	if (self->is_live)
		return 0;
	start = lattice_video_link_start(self->page_url);
	if (self->duration > 0 && (gint64)start >= self->duration)
		return 0;
	return start;
}

/**
 * lattice_video_info_get_formats:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none): a #GListModel of #LatticeVideoFormat: the
 *   qualities, highest first, "Audio only" last
 */
GListModel *
lattice_video_info_get_formats(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return G_LIST_MODEL(self->formats);
}

/**
 * lattice_video_info_pick_format:
 * @self: a #LatticeVideoInfo
 * @quality: (nullable): media.video.quality: "best", "audio", or a
 *   height such as "720p"
 *
 * The quality to start with: the highest at or below the height asked
 * for (the lowest there is when all are higher), the best, or sound only.
 *
 * Returns: (transfer none): a format of lattice_video_info_get_formats()
 */
LatticeVideoFormat *
lattice_video_info_pick_format(
	LatticeVideoInfo *self,
	const gchar      *quality
){
	GListModel *list;
	LatticeVideoFormat *pick = NULL;
	LatticeVideoFormat *lowest = NULL;
	guint want;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	list = G_LIST_MODEL(self->formats);
	n = g_list_model_get_n_items(list);
	want = (quality != NULL && g_ascii_isdigit(quality[0])) ? (guint)g_ascii_strtoull(quality, NULL, 10) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeVideoFormat) f = g_list_model_get_item(list, i);

		if (g_strcmp0(quality, "audio") == 0)
		{
			if (f->audio_only)
				return f;
			continue;
		}
		if (f->audio_only)
			continue;
		if (pick == NULL && (want == 0 || f->height <= want))
			pick = f;
		lowest = f;
	}
	if (pick == NULL)
		pick = lowest;
	if (pick == NULL)
	{
		g_autoptr(LatticeVideoFormat) first = g_list_model_get_item(list, 0);

		pick = first;
	}
	return pick;
}

/**
 * lattice_video_info_get_direct_uri:
 * @self: a #LatticeVideoInfo
 *
 * Returns: (transfer none) (nullable): one stream with both picture and
 *   sound (the highest there is), for a player that takes a stream rather
 *   than a page
 */
const gchar *
lattice_video_info_get_direct_uri(
	LatticeVideoInfo *self
){
	g_return_val_if_fail(LATTICE_IS_VIDEO_INFO(self), NULL);
	return self->direct_uri;
}

/* ── asking yt-dlp ───────────────────────────────────────────────────── */

/* media.video.ytdlp, split like a shell would (never run by one) */
static GStrv
ytdlp_command(
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *command = config != NULL ? lattice_config_get_string(config, "media.video.ytdlp") : NULL;
	GStrv base = NULL;

	if (command == NULL || *g_strstrip(command) == '\0')
	{
		g_free(command);
		command = g_strdup("yt-dlp");
	}
	if (!g_shell_parse_argv(command, NULL, &base, NULL) || base[0] == NULL)
	{
		g_strfreev(base);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "media.video.ytdlp is not a command lattice can run");
		return NULL;
	}
	return base;
}

/**
 * lattice_video_ytdlp_argv:
 * @config: (nullable): the configuration (media.video.ytdlp, matrix.proxy)
 * @page_url: an http(s) page
 * @error: return location for a #GError
 *
 * The command that describes @page_url: media.video.ytdlp (split like a
 * shell would, never run by one), then --ignore-config (the user's own
 * yt-dlp configuration could write files), --no-playlist,
 * --dump-single-json, --skip-download, --no-warnings, matrix.proxy as
 * --proxy, and the URL after "--".
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): argv
 */
gchar **
lattice_video_ytdlp_argv(
	LatticeConfig  *config,
	const gchar    *page_url,
	GError        **error
){
	g_autofree gchar *proxy = NULL;
	g_autofree gchar *host = url_host(page_url);
	g_auto(GStrv) base = NULL;
	GStrvBuilder *builder;
	gchar **out;

	if (host == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an http(s) link");
		return NULL;
	}
	base = ytdlp_command(config, error);
	if (base == NULL)
		return NULL;
	builder = g_strv_builder_new();
	g_strv_builder_addv(builder, (const gchar **)base);
	g_strv_builder_add_many(builder, "--ignore-config", "--no-playlist", "--dump-single-json", "--skip-download",
	                        "--no-warnings", "--no-progress", NULL);
	proxy = config != NULL ? lattice_config_get_string(config, "matrix.proxy") : NULL;
	if (proxy != NULL && *proxy != '\0')
		g_strv_builder_add_many(builder, "--proxy", proxy, NULL);
	g_strv_builder_add_many(builder, "--", page_url, NULL);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

typedef struct
{
	gchar       *page_url;
	GStrv        argv;
	GSubprocess *process;
	guint        timeout_id;
	gboolean     timed_out;
	gboolean     counted;   /* one of the lookups running now */
	GBytes      *out;
} Resolve;

/* yt-dlp lookups running now, and those waiting their turn (main thread
 * only): a room full of links looked up for their thumbnails starts at
 * most LATTICE_VIDEO_RESOLVE_MAX_RUNNING at once */
static guint resolve_running;
static GQueue resolve_waiting = G_QUEUE_INIT;
static guint resolve_pump_id;

static gboolean resolve_pump(gpointer data);

static void
resolve_free(
	gpointer data
){
	Resolve *r = data;

	if (r->counted)
	{
		/* a place free: the next waiting lookup starts (not from here) */
		resolve_running--;
		if (resolve_pump_id == 0 && resolve_waiting.length > 0)
			resolve_pump_id = g_idle_add(resolve_pump, NULL);
	}
	g_strfreev(r->argv);
	g_free(r->page_url);
	g_clear_object(&r->process);
	g_clear_handle_id(&r->timeout_id, g_source_remove);
	g_clear_pointer(&r->out, g_bytes_unref);
	g_free(r);
}

/* the cache: page URL -> description, main thread only */
typedef struct
{
	LatticeVideoInfo *info;
	gint64            expires;  /* monotonic us */
} Cached;

static GHashTable *cache;

static void
cached_free(
	gpointer data
){
	Cached *c = data;

	g_object_unref(c->info);
	g_free(c);
}

static gboolean
on_resolve_timeout(
	gpointer user_data
){
	Resolve *r = user_data;

	r->timeout_id = 0;
	r->timed_out = TRUE;
	if (r->process != NULL)
		g_subprocess_force_exit(r->process);
	return G_SOURCE_REMOVE;
}

/* the worker: yt-dlp's JSON into a description */
static void
parse_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Resolve *r = data;
	GError *error = NULL;
	LatticeVideoInfo *info;
	gsize len;
	const gchar *json;

	(void)source;
	(void)cancellable;
	json = g_bytes_get_data(r->out, &len);
	info = lattice_video_info_new_from_json(r->page_url, json, (gssize)len, &error);
	if (info == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, info, g_object_unref);
}

/* the last "ERROR: ..." line yt-dlp printed, cleaned, for a person */
static gchar *
ytdlp_error(
	GBytes *err
){
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;
	const gchar *data;
	gsize len = 0;
	gint i;

	data = err != NULL ? g_bytes_get_data(err, &len) : NULL;
	if (data == NULL || len == 0)
		return g_strdup("yt-dlp could not read that page");
	text = g_utf8_make_valid(data, (gssize)MIN(len, 65536));
	lines = g_strsplit(text, "\n", -1);
	for (i = (gint)g_strv_length(lines) - 1; i >= 0; i--)
	{
		gchar *line = g_strstrip(lines[i]);
		gchar *p;

		if (*line == '\0')
			continue;
		if (g_str_has_prefix(line, "ERROR: "))
			line += 7;
		for (p = line; *p != '\0'; p++)
			if ((guchar)*p < 0x20)
				*p = ' ';
		if (strlen(line) > 200)
			line[200] = '\0';
		return g_strdup(line);
	}
	return g_strdup("yt-dlp could not read that page");
}

/* yt-dlp failed: why, for a person; a post with no video is
 * LATTICE_ERROR_NO_MEDIA (not a failure, nothing to play) */
static GError *
ytdlp_failure(
	GBytes *err
){
	g_autofree gchar *why = ytdlp_error(err);
	g_autofree gchar *folded = g_utf8_casefold(why, -1);

	/* a post on a video site that is only text or pictures (most of X) */
	if (strstr(folded, "no video") != NULL || strstr(folded, "no media") != NULL ||
	    strstr(folded, "does not contain a video") != NULL)
		return g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA, "this post has no video");
	return g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", why);
}

static void on_parsed(GObject *source, GAsyncResult *result, gpointer user_data);

static void
on_communicated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Resolve *r = g_task_get_task_data(task);
	g_autoptr(GBytes) out = NULL;
	g_autoptr(GBytes) err = NULL;
	g_autoptr(GError) error = NULL;

	g_clear_handle_id(&r->timeout_id, g_source_remove);
	if (!g_subprocess_communicate_finish(G_SUBPROCESS(source), result, &out, &err, &error))
	{
		/* cancelled (or broken): the child does not outlive the question */
		g_subprocess_force_exit(G_SUBPROCESS(source));
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "yt-dlp: %s", error->message);
		return;
	}
	if (r->timed_out)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                        "yt-dlp took longer than %d seconds", LATTICE_VIDEO_RESOLVE_TIMEOUT_S);
		return;
	}
	if (!g_subprocess_get_successful(G_SUBPROCESS(source)) || out == NULL || g_bytes_get_size(out) == 0)
	{
		g_task_return_error(task, ytdlp_failure(err));
		return;
	}
	if (g_bytes_get_size(out) > LATTICE_VIDEO_MAX_JSON_BYTES)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the video's description is too large");
		return;
	}
	r->out = g_bytes_ref(out);
	/* parsing a large description is CPU work: a worker thread */
	{
		g_autoptr(GTask) parse = g_task_new(NULL, g_task_get_cancellable(task), on_parsed, g_object_ref(task));

		g_task_set_task_data(parse, r, NULL);
		g_task_run_in_thread(parse, parse_thread);
	}
}

static void
on_parsed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Resolve *r = g_task_get_task_data(task);
	LatticeVideoInfo *info;
	GError *error = NULL;
	Cached *c;

	(void)source;
	info = g_task_propagate_pointer(G_TASK(result), &error);
	if (info == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (cache == NULL)
		cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, cached_free);
	c = g_new0(Cached, 1);
	c->info = g_object_ref(info);
	c->expires = g_get_monotonic_time() + (gint64)CACHE_SECONDS * G_USEC_PER_SEC;
	g_hash_table_replace(cache, g_strdup(r->page_url), c);
	g_task_return_pointer(task, info, g_object_unref);
}

/* a lookup's turn: yt-dlp starts (or a cache hit answers, or it was
 * cancelled while it waited) */
static void
resolve_start(
	GTask *task
){
	Resolve *r = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	Cached *c;

	if (g_task_return_error_if_cancelled(task))
		return;
	c = cache != NULL ? g_hash_table_lookup(cache, r->page_url) : NULL;
	if (c != NULL && c->expires > g_get_monotonic_time())
	{
		g_task_return_pointer(task, g_object_ref(c->info), g_object_unref);
		return;
	}
	r->counted = TRUE;
	resolve_running++;
	r->process = lattice_relocate_subprocess_new((const gchar * const *)r->argv,
	                                             G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
	if (r->process == NULL)
	{
		if (g_error_matches(error, G_SPAWN_ERROR, G_SPAWN_ERROR_NOENT))
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
			                        "yt-dlp is not installed (Preferences > Media > yt-dlp command)");
		else
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot run yt-dlp: %s",
			                        error->message);
		return;
	}
	r->timeout_id = g_timeout_add_seconds(LATTICE_VIDEO_RESOLVE_TIMEOUT_S, on_resolve_timeout, r);
	g_subprocess_communicate_async(r->process, NULL, g_task_get_cancellable(task), on_communicated,
	                               g_object_ref(task));
}

static gboolean
resolve_pump(
	gpointer data
){
	(void)data;
	resolve_pump_id = 0;
	while (resolve_running < LATTICE_VIDEO_RESOLVE_MAX_RUNNING && resolve_waiting.length > 0)
	{
		g_autoptr(GTask) task = g_queue_pop_head(&resolve_waiting);

		resolve_start(task);
	}
	return G_SOURCE_REMOVE;
}

/**
 * lattice_video_resolve_async:
 * @app: the #LatticeApp (its configuration; the demo answers itself)
 * @page_url: a video link (lattice_video_link_find())
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the description
 * @user_data: data for @callback
 *
 * Asks yt-dlp what @page_url holds (lattice_video_ytdlp_argv()); the
 * child is waited for without blocking, stopped after
 * %LATTICE_VIDEO_RESOLVE_TIMEOUT_S, and its JSON parsed on a worker
 * thread.  A description is reused for a while.  In the demo nothing
 * runs: the demo's video plays test patterns.
 * %LATTICE_ERROR_NOT_FOUND when yt-dlp is not installed.
 */
void
lattice_video_resolve_async(
	LatticeApp          *app,
	const gchar         *page_url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	Resolve *r;
	Cached *c;

	g_return_if_fail(LATTICE_IS_APP(app));
	g_return_if_fail(page_url != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_video_resolve_async);
	if (lattice_app_get_demo(app))
	{
		const gchar *real = g_getenv("LATTICE_VIDEO_DEMO_URL");

		/* the demo plays its test streams; a developer checking real
		 * sites headless names one page whose link it looks up instead
		 * (only ever in the demo, never with an account) */
		if (real == NULL || (!g_str_has_prefix(real, "https://") && !g_str_has_prefix(real, "http://")))
		{
			g_task_return_pointer(task, lattice_video_info_new_demo(page_url), g_object_unref);
			return;
		}
		page_url = real;
	}
	c = cache != NULL ? g_hash_table_lookup(cache, page_url) : NULL;
	if (c != NULL && c->expires > g_get_monotonic_time())
	{
		g_task_return_pointer(task, g_object_ref(c->info), g_object_unref);
		return;
	}
	argv = lattice_video_ytdlp_argv(lattice_app_get_config(app), page_url, &error);
	if (argv == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	r = g_new0(Resolve, 1);
	r->page_url = g_strdup(page_url);
	r->argv = g_steal_pointer(&argv);
	g_task_set_task_data(task, r, resolve_free);
	if (resolve_running >= LATTICE_VIDEO_RESOLVE_MAX_RUNNING)
	{
		g_queue_push_tail(&resolve_waiting, g_steal_pointer(&task));
		return;
	}
	resolve_start(task);
}

/**
 * lattice_video_resolve_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * %LATTICE_ERROR_NO_MEDIA ("this post has no video") when the page is
 * on a video site but carries no video (a text post on X); anything else
 * that goes wrong is %LATTICE_ERROR_FAILED with yt-dlp's reason.
 *
 * Returns: (transfer full) (nullable): the description
 */
LatticeVideoInfo *
lattice_video_resolve_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── the thumbnail ───────────────────────────────────────────────────── */

/* the largest thumbnail fetched (4 MiB); more is not an image to show */
#define THUMBNAIL_MAX (4 * 1024 * 1024)

static SoupSession *thumb_session;
static gchar *thumb_proxy;

/* one session, through matrix.proxy (made again when the proxy changes) */
static SoupSession *
thumbnail_session(
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *proxy = config != NULL ? lattice_config_get_string(config, "matrix.proxy") : NULL;

	if (thumb_session != NULL && g_strcmp0(proxy, thumb_proxy) == 0)
		return thumb_session;
	if (proxy != NULL && *proxy != '\0' && !g_str_has_prefix(proxy, "http://") && !g_str_has_prefix(proxy, "https://") &&
	    !g_str_has_prefix(proxy, "socks5://"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "matrix.proxy cannot be used");
		return NULL;
	}
	g_clear_object(&thumb_session);
	g_free(thumb_proxy);
	thumb_proxy = g_strdup(proxy);
	/* idle-timeout 0: libsoup's idle timer can fire just as a request takes
	 * the pooled connection, which then hangs or aborts (as matrix-glib) */
	thumb_session = soup_session_new_with_options("timeout", 20, "idle-timeout", 0, "user-agent", "lattice", NULL);
	if (proxy != NULL && *proxy != '\0')
	{
		g_autoptr(GProxyResolver) resolver = g_simple_proxy_resolver_new(proxy, NULL);

		soup_session_set_proxy_resolver(thumb_session, resolver);
	}
	return thumb_session;
}

static void
on_thumbnail(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	SoupMessage *msg = g_task_get_task_data(task);
	g_autoptr(GBytes) bytes = NULL;
	GError *error = NULL;
	g_autofree gchar *uri = NULL;

	bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
	if (bytes == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	/* YouTube's 1280x720 is missing for some (older) videos: its 320x180 */
	uri = g_uri_to_string(soup_message_get_uri(msg));
	if (soup_message_get_status(msg) == SOUP_STATUS_NOT_FOUND && g_str_has_prefix(uri, "https://i.ytimg.com/vi/") &&
	    g_str_has_suffix(uri, "/hq720.jpg"))
	{
		g_autofree gchar *smaller = g_strndup(uri, strlen(uri) - strlen("hq720.jpg"));
		g_autofree gchar *next = g_strconcat(smaller, "mqdefault.jpg", NULL);
		SoupMessage *again = soup_message_new("GET", next);

		g_task_set_task_data(task, again, g_object_unref);
		soup_session_send_and_read_async(SOUP_SESSION(source), again, G_PRIORITY_LOW, g_task_get_cancellable(task),
		                                 on_thumbnail, g_object_ref(task));
		return;
	}
	if (soup_message_get_status(msg) != SOUP_STATUS_OK || g_bytes_get_size(bytes) > THUMBNAIL_MAX)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "no thumbnail");
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&bytes), (GDestroyNotify)g_bytes_unref);
}

/* the demo's thumbnail: colour bars (320x180 PNG), never the network */
static const guint8 demo_thumbnail[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
	0x00, 0x00, 0x01, 0x40, 0x00, 0x00, 0x00, 0xb4, 0x08, 0x02, 0x00, 0x00, 0x00, 0x6a, 0x86, 0x62,
	0x46, 0x00, 0x00, 0x03, 0x72, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0xed, 0xd5, 0x51, 0x0d, 0x02,
	0x31, 0x10, 0x40, 0xc1, 0xf5, 0x50, 0x05, 0x58, 0x38, 0x1d, 0x28, 0x41, 0x65, 0x9d, 0x41, 0xce,
	0x01, 0x1f, 0x97, 0xdc, 0x0b, 0xcc, 0xcb, 0x0a, 0xd8, 0xb4, 0x9d, 0x74, 0x76, 0xa8, 0x89, 0xcc,
	0x74, 0x56, 0x39, 0x97, 0xb9, 0x7f, 0xf6, 0x94, 0x2e, 0xa7, 0x31, 0x95, 0x45, 0x00, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18,
	0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80,
	0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01,
	0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x01, 0x06,
	0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0xe0, 0x0b, 0x16, 0xa9, 0x9c, 0xc9, 0xca, 0xd4, 0x79, 0xaf,
	0x91, 0x03, 0xe9, 0xf8, 0x0d, 0x3d, 0x92, 0xc8, 0xa7, 0x07, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30,
	0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0,
	0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00,
	0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03,
	0x0c, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x03, 0xfc, 0x25, 0xe0, 0xc7, 0xb3, 0x3c,
	0xef, 0x76, 0xc7, 0xbc, 0xe2, 0xb3, 0xf4, 0xd3, 0x01, 0x0c, 0xb0, 0x00, 0x06, 0x18, 0x60, 0x01,
	0x0c, 0x30, 0xc0, 0x02, 0x18, 0x60, 0x80, 0x01, 0x06, 0x18, 0x60, 0x01, 0x0c, 0x30, 0xc0, 0x02,
	0x18, 0x60, 0x80, 0x05, 0x30, 0xc0, 0x02, 0x18, 0x60, 0x80, 0x05, 0x30, 0xc0, 0x00, 0x0b, 0x60,
	0x80, 0x01, 0x06, 0x18, 0x60, 0x80, 0x05, 0x30, 0xc0, 0x00, 0x0b, 0x60, 0x80, 0x01, 0x16, 0xc0,
	0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x0b, 0x60, 0x80, 0x01, 0x16, 0xc0, 0x00, 0x03, 0x2c, 0x80,
	0x01, 0x16, 0xc0, 0x00, 0x03, 0x2c, 0x80, 0x01, 0x06, 0x58, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00,
	0x03, 0x2c, 0x80, 0x01, 0x06, 0x58, 0x00, 0x03, 0x0c, 0xb0, 0x00, 0x06, 0x58, 0x00, 0x03, 0x0c,
	0xb0, 0x00, 0x06, 0x18, 0x60, 0x01, 0x0c, 0x30, 0xc0, 0x02, 0x18, 0x60, 0x01, 0x0c, 0x30, 0xc0,
	0x02, 0x18, 0x60, 0x80, 0x05, 0x30, 0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x02, 0x18, 0x60, 0x80,
	0x05, 0x30, 0xc0, 0x00, 0x0b, 0x60, 0x80, 0x05, 0x30, 0xc0, 0x00, 0x0b, 0x60, 0x80, 0x01, 0x16,
	0xc0, 0x00, 0x03, 0x0c, 0x30, 0xc0, 0x00, 0x0b, 0x60, 0x80, 0x01, 0x16, 0xc0, 0x00, 0x03, 0x2c,
	0x80, 0x01, 0x06, 0xf8, 0x3f, 0xfa, 0x00, 0x4f, 0x92, 0x19, 0x33, 0x74, 0x7f, 0x4b, 0xbb, 0x00,
	0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
};

/**
 * lattice_video_link_thumbnail_url:
 * @page_url: a video link
 *
 * The thumbnail of a video whose site has one at a known address,
 * without asking yt-dlp: YouTube's (watch?v=, youtu.be/, shorts/,
 * embed/, live/) at i.ytimg.com.  For other sites, the thumbnail comes
 * with the description (lattice_video_resolve_async()).
 *
 * Returns: (transfer full) (nullable): the https URL, or %NULL
 */
gchar *
lattice_video_link_thumbnail_url(
	const gchar *page_url
){
	g_autoptr(GUri) uri = page_url != NULL ? g_uri_parse(page_url, G_URI_FLAGS_ENCODED, NULL) : NULL;
	const gchar *host;
	const gchar *path;
	const gchar *query;
	g_autofree gchar *id = NULL;
	const gchar *p;
	gsize len;

	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;
	host = g_uri_get_host(uri);
	path = g_uri_get_path(uri) != NULL ? g_uri_get_path(uri) : "";
	query = g_uri_get_query(uri);
	if (g_ascii_strcasecmp(host, "youtu.be") == 0 || g_str_has_suffix(host, ".youtu.be"))
		id = g_strdup(path[0] == '/' ? path + 1 : path);
	else if (g_ascii_strcasecmp(host, "youtube.com") == 0 || g_str_has_suffix(host, ".youtube.com"))
	{
		static const gchar *prefixes[] = { "/shorts/", "/embed/", "/live/", "/v/" };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(prefixes) && id == NULL; i++)
			if (g_str_has_prefix(path, prefixes[i]))
				id = g_strdup(path + strlen(prefixes[i]));
		if (id == NULL && strcmp(path, "/watch") == 0 && query != NULL)
		{
			g_auto(GStrv) parts = g_strsplit(query, "&", -1);

			for (i = 0; parts[i] != NULL && id == NULL; i++)
				if (g_str_has_prefix(parts[i], "v="))
					id = g_strdup(parts[i] + 2);
		}
	}
	if (id == NULL)
		return NULL;
	/* an id is YouTube's alphabet only (and stops at the next '/') */
	len = strcspn(id, "/");
	id[len] = '\0';
	if (len < 6 || len > 20)
		return NULL;
	for (p = id; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			return NULL;
	/* 16:9 at 1280x720 (most videos; mqdefault.jpg, 320x180, when not) */
	return g_strdup_printf("https://i.ytimg.com/vi/%s/hq720.jpg", id);
}

/**
 * lattice_video_fetch_thumbnail_url_async:
 * @app: the #LatticeApp (matrix.proxy)
 * @url: the thumbnail (lattice_video_link_thumbnail_url(),
 *   lattice_video_info_get_thumbnail_url())
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the image's bytes (still encoded)
 * @user_data: data for @callback
 *
 * Fetches a thumbnail (https only, through matrix.proxy, at most 4 MiB).
 * Fetching contacts the site: frontends do it only as media.video.load
 * and media.video.thumbnails allow.  The demo's are colour bars, never
 * fetched (unless LATTICE_VIDEO_DEMO_URL names a real page).
 */
void
lattice_video_fetch_thumbnail_url_async(
	LatticeApp          *app,
	const gchar         *url,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	SoupSession *session;
	SoupMessage *msg;

	g_return_if_fail(LATTICE_IS_APP(app));
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_video_fetch_thumbnail_async);
	if (lattice_app_get_demo(app) && g_getenv("LATTICE_VIDEO_DEMO_URL") == NULL)
	{
		g_task_return_pointer(task, g_bytes_new_static(demo_thumbnail, sizeof(demo_thumbnail)),
		                      (GDestroyNotify)g_bytes_unref);
		return;
	}
	if (url == NULL || !g_str_has_prefix(url, "https://"))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no thumbnail");
		return;
	}
	session = thumbnail_session(lattice_app_get_config(app), &error);
	if (session == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	msg = soup_message_new("GET", url);
	if (msg == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no thumbnail");
		return;
	}
	g_task_set_task_data(task, msg, g_object_unref);
	soup_session_send_and_read_async(session, msg, G_PRIORITY_LOW, cancellable, on_thumbnail, g_object_ref(task));
}

/**
 * lattice_video_fetch_thumbnail_async:
 * @app: the #LatticeApp (matrix.proxy)
 * @info: a description with a thumbnail
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the image's bytes (still
 *   encoded: decode them with lattice_media_decode_image_async())
 * @user_data: data for @callback
 *
 * The thumbnail of @info's video (lattice_video_fetch_thumbnail_url_async()).
 */
void
lattice_video_fetch_thumbnail_async(
	LatticeApp          *app,
	LatticeVideoInfo    *info,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_return_if_fail(LATTICE_IS_VIDEO_INFO(info));
	lattice_video_fetch_thumbnail_url_async(app, info->thumbnail_url, cancellable, callback, user_data);
}

/**
 * lattice_video_fetch_thumbnail_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the encoded image
 */
GBytes *
lattice_video_fetch_thumbnail_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── a stream read in bounded ranges ─────────────────────────────────── */

/*
 * LatticeVideoStream:
 *
 * A video stream read over HTTP in bounded ranges of
 * LATTICE_VIDEO_CHUNK_BYTES (Range: bytes=A-B), one request after the
 * other.  YouTube serves an open-ended request at about the video's own
 * bitrate (so 1080p stalls), but a bounded range at full speed; mpv and
 * yt-dlp read it the same way.  Every read blocks: it is for a streaming
 * thread (GStreamer's), never the main loop.
 */
struct _LatticeVideoStream
{
	GObject        parent_instance;
	GMutex         lock;
	gchar         *uri;
	GStrv          headers;
	gchar         *proxy;
	SoupSession   *session;
	GInputStream  *body;
	gint64         pos;        /* the next byte @body gives */
	gint64         chunk_end;  /* the last byte @body gives */
	gint64         size;       /* -1 until known */
	GByteArray    *recent;     /* the last bytes read (a demuxer steps back) */
	gint64         recent_start;
	gint64         next;       /* where the last range ended: reading on from it is no jump */

	/* a fragmented MP4's segment index (its sidx), once loaded */
	GArray        *fragments;  /* LatticeVideoFragment, by time */
	GBytes        *init;       /* the bytes before the first fragment (ftyp, moov, sidx) */
	gint64         duration;   /* ns, -1 unknown */
};

typedef struct
{
	gint64 time;    /* ns */
	gint64 offset;  /* bytes */
} LatticeVideoFragment;

/* the most bytes before the first fragment kept (ftyp, moov, sidx): a
 * header past this is not a YouTube stream lattice indexes (it is played
 * without the index) */
#define STREAM_INIT_MAX      (4 * 1024 * 1024)

/* bytes kept to read again (a pulling demuxer steps back a little before
 * each read), and the furthest a read skips ahead in the open request
 * rather than starting a new one */
#define STREAM_RECENT_MAX (1024 * 1024)
#define STREAM_SKIP_MAX   (2 * 1024 * 1024)
/* the first request after a jump: a demuxer looking around the file (its
 * end, its middle) reads a few bytes there, so a jump asks for little;
 * reading on from it asks for a whole LATTICE_VIDEO_CHUNK_BYTES */
#define STREAM_PROBE_BYTES (256 * 1024)

G_DEFINE_FINAL_TYPE(LatticeVideoStream, lattice_video_stream, G_TYPE_OBJECT)

static void
lattice_video_stream_finalize(
	GObject *object
){
	LatticeVideoStream *self = LATTICE_VIDEO_STREAM(object);

	g_clear_object(&self->body);
	g_clear_object(&self->session);
	g_byte_array_unref(self->recent);
	g_clear_pointer(&self->fragments, g_array_unref);
	g_clear_pointer(&self->init, g_bytes_unref);
	g_free(self->uri);
	g_strfreev(self->headers);
	g_free(self->proxy);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(lattice_video_stream_parent_class)->finalize(object);
}

static void
lattice_video_stream_class_init(
	LatticeVideoStreamClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_video_stream_finalize;
}

static void
lattice_video_stream_init(
	LatticeVideoStream *self
){
	g_mutex_init(&self->lock);
	self->size = -1;
	self->duration = -1;
	self->recent = g_byte_array_new();
}

/* @n bytes just read at @self->pos - @n: kept for reading again */
static void
remember(
	LatticeVideoStream *self,
	const guint8       *data,
	gsize               n
){
	gint64 at = self->pos - (gint64)n;

	if (self->recent->len == 0 || self->recent_start + (gint64)self->recent->len != at)
	{
		g_byte_array_set_size(self->recent, 0);
		self->recent_start = at;
	}
	g_byte_array_append(self->recent, data, (guint)n);
	if (self->recent->len > STREAM_RECENT_MAX)
	{
		guint drop = self->recent->len - STREAM_RECENT_MAX;

		g_byte_array_remove_range(self->recent, 0, drop);
		self->recent_start += drop;
	}
}

/**
 * lattice_video_uri_wants_chunks:
 * @uri: a stream URL from a #LatticeVideoFormat
 *
 * Whether @uri is served much faster in bounded ranges than in one
 * request: YouTube's streams (googlevideo.com), never HLS playlists.
 *
 * Returns: %TRUE to read it with #LatticeVideoStream
 */
gboolean
lattice_video_uri_wants_chunks(
	const gchar *uri
){
	g_autoptr(GUri) parsed = NULL;
	const gchar *host;

	if (uri == NULL || !g_str_has_prefix(uri, "https://"))
		return FALSE;
	parsed = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
	host = parsed != NULL ? g_uri_get_host(parsed) : NULL;
	if (host == NULL || strstr(g_uri_get_path(parsed), "/videoplayback") == NULL)
		return FALSE;
	return g_str_has_suffix(host, ".googlevideo.com");
}

/* the stream's length from its URL (YouTube's clen=), else -1 */
static gint64
length_from_uri(
	const gchar *uri
){
	const gchar *p = strstr(uri, "clen=");
	gint64 v;

	if (p == NULL || (p != uri && p[-1] != '&' && p[-1] != '?' && p[-1] != '/'))
		return -1;
	v = g_ascii_strtoll(p + 5, NULL, 10);
	return v > 0 ? v : -1;
}

/**
 * lattice_video_stream_new:
 * @uri: an http(s) stream URL
 * @headers: (nullable) (array zero-terminated=1): "Name: value" request
 *   headers (lattice_video_format_get_headers())
 * @proxy: (nullable): an http(s) or socks5 proxy (matrix.proxy)
 *
 * Returns: (transfer full) (nullable): the stream, or %NULL when @uri is
 *   not http(s), or @proxy is one no request can go through (never a direct
 *   connection instead)
 */
LatticeVideoStream *
lattice_video_stream_new(
	const gchar         *uri,
	const gchar * const *headers,
	const gchar         *proxy
){
	LatticeVideoStream *self;

	g_return_val_if_fail(uri != NULL, NULL);
	if (!g_str_has_prefix(uri, "https://") && !g_str_has_prefix(uri, "http://"))
		return NULL;
	if (proxy != NULL && *proxy != '\0' && !g_str_has_prefix(proxy, "http://") && !g_str_has_prefix(proxy, "https://") &&
	    !g_str_has_prefix(proxy, "socks5://"))
		return NULL;
	self = g_object_new(LATTICE_TYPE_VIDEO_STREAM, NULL);
	self->uri = g_strdup(uri);
	self->headers = g_strdupv((gchar **)headers);
	if (proxy != NULL && *proxy != '\0')
		self->proxy = g_strdup(proxy);
	self->size = length_from_uri(uri);
	return self;
}

/**
 * lattice_video_stream_get_size:
 * @self: a #LatticeVideoStream
 *
 * Returns: the stream's length in bytes, or -1 while it is not known
 *   (it is after the first read)
 */
gint64
lattice_video_stream_get_size(
	LatticeVideoStream *self
){
	gint64 size;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), -1);
	g_mutex_lock(&self->lock);
	size = self->size;
	g_mutex_unlock(&self->lock);
	return size;
}

/* a request for [offset, offset + chunk), @self->lock held */
static gboolean
open_range(
	LatticeVideoStream  *self,
	gint64               offset,
	GCancellable        *cancellable,
	GError             **error
){
	g_autoptr(SoupMessage) msg = NULL;
	SoupMessageHeaders *req;
	g_autofree gchar *range = NULL;
	gint64 end = offset + (offset == 0 || offset == self->next ? LATTICE_VIDEO_CHUNK_BYTES : STREAM_PROBE_BYTES) - 1;
	goffset start = 0;
	goffset stop = 0;
	goffset total = 0;
	guint status;
	guint i;

	/* a request with little left is read to its end (kept for reading
	 * again): its connection then serves the next one, where one left
	 * half read would be closed and a new one opened */
	if (self->body != NULL && self->chunk_end != G_MAXINT64 && self->chunk_end - self->pos < STREAM_PROBE_BYTES)
	{
		guint8 rest[16 * 1024];
		gssize k;

		while (self->pos <= self->chunk_end &&
		       (k = g_input_stream_read(self->body, rest, sizeof(rest), cancellable, NULL)) > 0)
		{
			self->pos += k;
			remember(self, rest, (gsize)k);
		}
	}
	g_clear_object(&self->body);
	if (self->session == NULL)
	{
		self->session = soup_session_new_with_options("timeout", 20, "idle-timeout", 0, NULL);
		if (self->proxy != NULL)
		{
			g_autoptr(GProxyResolver) resolver = g_simple_proxy_resolver_new(self->proxy, NULL);

			soup_session_set_proxy_resolver(self->session, resolver);
		}
	}
	if (self->size > 0 && end > self->size - 1)
		end = self->size - 1;
	msg = soup_message_new("GET", self->uri);
	if (msg == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "the stream's address is not valid");
		return FALSE;
	}
	req = soup_message_get_request_headers(msg);
	for (i = 0; self->headers != NULL && self->headers[i] != NULL; i++)
	{
		g_auto(GStrv) kv = g_strsplit(self->headers[i], ": ", 2);

		if (kv[0] != NULL && kv[1] != NULL && g_ascii_strcasecmp(kv[0], "Range") != 0)
			soup_message_headers_replace(req, kv[0], kv[1]);
	}
	range = g_strdup_printf("bytes=%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT, offset, end);
	soup_message_headers_replace(req, "Range", range);
	self->body = soup_session_send(self->session, msg, cancellable, error);
	if (self->body == NULL)
		return FALSE;
	status = soup_message_get_status(msg);
	if (status == SOUP_STATUS_PARTIAL_CONTENT &&
	    soup_message_headers_get_content_range(soup_message_get_response_headers(msg), &start, &stop, &total) &&
	    start == offset)
	{
		self->pos = offset;
		self->chunk_end = stop;
		self->next = stop + 1;
		if (total > 0)
			self->size = total;
		return TRUE;
	}
	if (status == SOUP_STATUS_OK && offset == 0)
	{
		/* a server without ranges: the whole stream, once */
		self->pos = 0;
		self->size = soup_message_headers_get_content_length(soup_message_get_response_headers(msg));
		self->chunk_end = self->size > 0 ? self->size - 1 : G_MAXINT64;
		return TRUE;
	}
	g_clear_object(&self->body);
	if (status == SOUP_STATUS_REQUESTED_RANGE_NOT_SATISFIABLE)
	{
		self->size = offset;
		return TRUE;
	}
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "the video's server answered %u %s", status,
	            soup_message_get_reason_phrase(msg) != NULL ? soup_message_get_reason_phrase(msg) : "");
	return FALSE;
}

/**
 * lattice_video_stream_read:
 * @self: a #LatticeVideoStream
 * @offset: the byte to read from
 * @buffer: (array length=count) (element-type guint8) (out caller-allocates):
 *   where the bytes go
 * @count: at most this many
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Reads from @offset, continuing the current range request when @offset
 * follows on from the last read, else starting a new one.  Blocks on the
 * network: never call it on the main loop.
 *
 * Returns: the bytes read, 0 at the end of the stream, -1 on error
 */
gssize
lattice_video_stream_read(
	LatticeVideoStream  *self,
	gint64               offset,
	guint8              *buffer,
	gsize                count,
	GCancellable        *cancellable,
	GError             **error
){
	gssize n;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), -1);
	g_return_val_if_fail(offset >= 0, -1);
	g_return_val_if_fail(buffer != NULL || count == 0, -1);
	g_mutex_lock(&self->lock);
	if (self->size >= 0 && offset >= self->size)
	{
		g_mutex_unlock(&self->lock);
		return 0;
	}
	/* read again: from the bytes kept */
	if (self->recent->len > 0 && offset >= self->recent_start &&
	    offset < self->recent_start + (gint64)self->recent->len)
	{
		gsize from = (gsize)(offset - self->recent_start);

		n = (gssize)MIN(count, self->recent->len - from);
		memcpy(buffer, self->recent->data + from, (gsize)n);
		g_mutex_unlock(&self->lock);
		return n;
	}
	/* a little ahead in the open request: read up to it */
	while (self->body != NULL && offset > self->pos && offset - self->pos <= STREAM_SKIP_MAX &&
	       offset <= self->chunk_end)
	{
		guint8 skip[16 * 1024];
		gssize k = g_input_stream_read(self->body, skip, (gsize)MIN((gint64)sizeof(skip), offset - self->pos),
		                               cancellable, error);

		if (k <= 0)
		{
			g_clear_object(&self->body);
			if (k < 0)
			{
				g_mutex_unlock(&self->lock);
				return -1;
			}
			break;
		}
		self->pos += k;
		remember(self, skip, (gsize)k);
	}
	if (self->body == NULL || offset != self->pos || offset > self->chunk_end)
	{
		if (!open_range(self, offset, cancellable, error))
		{
			g_mutex_unlock(&self->lock);
			return -1;
		}
		if (self->body == NULL)
		{
			g_mutex_unlock(&self->lock);
			return 0;
		}
	}
	count = (gsize)MIN((gint64)count, self->chunk_end - self->pos + 1);
	n = g_input_stream_read(self->body, buffer, count, cancellable, error);
	if (n < 0)
	{
		/* cancelled (a seek) or broken: the next read asks afresh */
		g_clear_object(&self->body);
		g_mutex_unlock(&self->lock);
		return -1;
	}
	if (n > 0)
	{
		self->pos += n;
		remember(self, buffer, (gsize)n);
	}
	if (n == 0)
	{
		/* the range ended early: the next read asks again from here */
		g_clear_object(&self->body);
		if (self->chunk_end == G_MAXINT64)
			self->size = self->pos;
		else if (self->pos <= self->chunk_end)
		{
			g_mutex_unlock(&self->lock);
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "the video's server stopped sending");
			return -1;
		}
	}
	if (self->pos > self->chunk_end)
		g_clear_object(&self->body);
	g_mutex_unlock(&self->lock);
	return n;
}

/* ── a fragmented MP4's segment index ─────────────────────────────────── */

/* exactly @n bytes at @offset, or FALSE (the end came first, or an error) */
static gboolean
read_exact(
	LatticeVideoStream  *self,
	gint64               offset,
	guint8              *buffer,
	gsize                n,
	GCancellable        *cancellable,
	GError             **error
){
	gsize got = 0;

	while (got < n)
	{
		gssize k = lattice_video_stream_read(self, offset + (gint64)got, buffer + got, n - got, cancellable, error);

		if (k < 0)
			return FALSE;
		if (k == 0)
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "the stream ended early");
			return FALSE;
		}
		got += (gsize)k;
	}
	return TRUE;
}

static guint32
be32(
	const guint8 *p
){
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) | ((guint32)p[2] << 8) | (guint32)p[3];
}

static guint64
be64(
	const guint8 *p
){
	return ((guint64)be32(p) << 32) | (guint64)be32(p + 4);
}

/* @value in units of 1/@timescale s, in ns, without overflowing */
static gint64
to_ns(
	guint64 value,
	guint32 timescale
){
	return (gint64)((value / timescale) * G_GUINT64_CONSTANT(1000000000) +
	                (value % timescale) * G_GUINT64_CONSTANT(1000000000) / timescale);
}

/*
 * parse_sidx:
 * A segment index box's payload (after its header), @end being the
 * offset just past the box: the fragments' times and offsets.  Only a
 * flat index (every reference a media fragment) is used.
 */
static GArray *
parse_sidx(
	const guint8 *p,
	gsize         len,
	gint64        end,
	gint64       *duration
){
	g_autoptr(GArray) out = NULL;
	guint32 timescale;
	guint64 time;
	guint64 first_offset;
	guint16 count;
	gint64 offset;
	gsize at;
	guint i;

	if (len < 12)
		return NULL;
	timescale = be32(p + 8);
	if (timescale == 0)
		return NULL;
	if (p[0] == 0)
	{
		if (len < 24)
			return NULL;
		time = be32(p + 12);
		first_offset = be32(p + 16);
		at = 20;
	}
	else
	{
		if (len < 32)
			return NULL;
		time = be64(p + 12);
		first_offset = be64(p + 20);
		at = 28;
	}
	count = (guint16)(((guint)p[at + 2] << 8) | p[at + 3]);
	at += 4;
	/* (a 16-bit count: at most 65535 entries) */
	if (count == 0 || len - at < (gsize)count * 12 ||
	    first_offset > (guint64)G_MAXINT64 / 2)
		return NULL;
	out = g_array_sized_new(FALSE, FALSE, sizeof(LatticeVideoFragment), count);
	offset = end + (gint64)first_offset;
	for (i = 0; i < count; i++, at += 12)
	{
		LatticeVideoFragment f;
		guint32 reference = be32(p + at);

		/* a reference to another index (a hierarchy): not used */
		if ((reference & 0x80000000u) != 0)
			return NULL;
		f.time = to_ns(time, timescale);
		f.offset = offset;
		g_array_append_val(out, f);
		offset += (gint64)(reference & 0x7fffffffu);
		time += be32(p + at + 4);
	}
	*duration = to_ns(time, timescale);
	return g_steal_pointer(&out);
}

/**
 * lattice_video_stream_load_index:
 * @self: a #LatticeVideoStream
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Reads the start of a fragmented MP4 (YouTube's streams: ftyp, moov,
 * then a segment index, sidx) and keeps the index: where each fragment
 * starts, in time and in bytes, and the bytes before the first fragment.
 * A player then jumps straight to the fragment holding a time
 * (lattice_video_stream_find_fragment()) instead of reading every
 * fragment on the way.  Blocks on the network: never on the main loop.
 *
 * Returns: %TRUE with an index; %FALSE without @error set when the stream
 *   has none (not an MP4, not fragmented, an index lattice does not
 *   read), %FALSE with @error when it could not be read
 */
gboolean
lattice_video_stream_load_index(
	LatticeVideoStream  *self,
	GCancellable        *cancellable,
	GError             **error
){
	guint8 head[16];
	gint64 offset = 0;
	gboolean first = TRUE;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), FALSE);
	if (self->fragments != NULL)
		return TRUE;
	while (offset < STREAM_INIT_MAX)
	{
		guint64 size;
		gsize header = 8;
		gint64 known = lattice_video_stream_get_size(self);

		if (!read_exact(self, offset, head, 8, cancellable, error))
			return FALSE;
		size = be32(head);
		if (size == 1)
		{
			if (!read_exact(self, offset + 8, head + 8, 8, cancellable, error))
				return FALSE;
			size = be64(head + 8);
			header = 16;
		}
		else if (size == 0)
			size = known > offset ? (guint64)(known - offset) : 0;
		/* an ISO media file starts with ftyp; anything else (WebM, a
		 * broken header) is played without an index */
		if (size < header || size > (guint64)G_MAXINT64 / 2 || (first && memcmp(head + 4, "ftyp", 4) != 0))
			return FALSE;
		first = FALSE;
		if (memcmp(head + 4, "moof", 4) == 0 || memcmp(head + 4, "mdat", 4) == 0)
			return FALSE;   /* media before any index */
		if (memcmp(head + 4, "sidx", 4) == 0)
		{
			g_autofree guint8 *box = NULL;
			g_autoptr(GArray) fragments = NULL;
			gint64 end = offset + (gint64)size;
			gint64 duration = -1;
			guint8 *init;

			if (end > STREAM_INIT_MAX)
				return FALSE;
			box = g_malloc((gsize)(size - header));
			if (!read_exact(self, offset + (gint64)header, box, (gsize)(size - header), cancellable, error))
				return FALSE;
			fragments = parse_sidx(box, (gsize)(size - header), end, &duration);
			if (fragments == NULL)
				return FALSE;
			/* the header, kept: it is given to the demuxer again after
			 * every jump (it starts afresh from it) */
			init = g_malloc((gsize)end);
			if (!read_exact(self, 0, init, (gsize)end, cancellable, error))
			{
				g_free(init);
				return FALSE;
			}
			g_mutex_lock(&self->lock);
			self->init = g_bytes_new_take(init, (gsize)end);
			self->fragments = g_steal_pointer(&fragments);
			self->duration = duration;
			g_mutex_unlock(&self->lock);
			return TRUE;
		}
		offset += (gint64)size;
	}
	return FALSE;
}

/**
 * lattice_video_stream_get_init:
 * @self: a #LatticeVideoStream
 *
 * Returns: (transfer full) (nullable): the bytes before the first
 *   fragment (after lattice_video_stream_load_index()), or %NULL
 */
GBytes *
lattice_video_stream_get_init(
	LatticeVideoStream *self
){
	GBytes *out;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), NULL);
	g_mutex_lock(&self->lock);
	out = self->init != NULL ? g_bytes_ref(self->init) : NULL;
	g_mutex_unlock(&self->lock);
	return out;
}

/**
 * lattice_video_stream_get_n_fragments:
 * @self: a #LatticeVideoStream
 *
 * Returns: the fragments in the index (0 without one)
 */
guint
lattice_video_stream_get_n_fragments(
	LatticeVideoStream *self
){
	guint n;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), 0);
	g_mutex_lock(&self->lock);
	n = self->fragments != NULL ? self->fragments->len : 0;
	g_mutex_unlock(&self->lock);
	return n;
}

/**
 * lattice_video_stream_get_duration:
 * @self: a #LatticeVideoStream
 *
 * Returns: the indexed fragments' length in ns, or -1 without an index
 */
gint64
lattice_video_stream_get_duration(
	LatticeVideoStream *self
){
	gint64 d;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), -1);
	g_mutex_lock(&self->lock);
	d = self->duration;
	g_mutex_unlock(&self->lock);
	return d;
}

/**
 * lattice_video_stream_find_fragment:
 * @self: a #LatticeVideoStream
 * @time: a time in the video, ns
 * @fragment_time: (out) (optional): where the fragment starts, ns
 *
 * The fragment that holds @time (the last one starting at or before it;
 * the first for a time before it): a jump starts there, at a fragment's
 * first frame (YouTube's fragments start with a key frame).
 *
 * Returns: the fragment's offset in bytes, or -1 without an index
 */
gint64
lattice_video_stream_find_fragment(
	LatticeVideoStream *self,
	gint64              time,
	gint64             *fragment_time
){
	const LatticeVideoFragment *f;
	guint lo;
	guint hi;
	gint64 out;

	g_return_val_if_fail(LATTICE_IS_VIDEO_STREAM(self), -1);
	g_mutex_lock(&self->lock);
	if (self->fragments == NULL || self->fragments->len == 0)
	{
		g_mutex_unlock(&self->lock);
		return -1;
	}
	/* the last fragment starting at or before @time */
	lo = 0;
	hi = self->fragments->len;
	while (hi - lo > 1)
	{
		guint mid = lo + (hi - lo) / 2;

		if (g_array_index(self->fragments, LatticeVideoFragment, mid).time <= time)
			lo = mid;
		else
			hi = mid;
	}
	f = &g_array_index(self->fragments, LatticeVideoFragment, lo);
	if (fragment_time != NULL)
		*fragment_time = f->time;
	out = f->offset;
	g_mutex_unlock(&self->lock);
	return out;
}

/* ── downloading ─────────────────────────────────────────────────────── */

/**
 * lattice_video_download_format:
 * @quality: (nullable): media.video.quality ("720p", "best", "audio", ...)
 * @can_merge: whether ffmpeg is there to join a video and an audio stream
 *
 * yt-dlp's format selection for a download at @quality: the best at or
 * below its height (the smallest above it if there is none); without
 * ffmpeg, only streams that carry both picture and sound.
 *
 * Returns: (transfer full): the -f argument
 */
gchar *
lattice_video_download_format(
	const gchar *quality,
	gboolean     can_merge
){
	guint height = 0;

	if (g_strcmp0(quality, "audio") == 0)
		return g_strdup("ba[ext=m4a]/ba/b");
	if (quality != NULL && g_ascii_isdigit(quality[0]))
		height = (guint)g_ascii_strtoull(quality, NULL, 10);
	if (height == 0 || height > 10000)
		return g_strdup(can_merge ? "bv*+ba/b" : "b");
	if (can_merge)
		return g_strdup_printf("bv*[height<=%u]+ba/b[height<=%u]/bv*+ba/b", height, height);
	return g_strdup_printf("b[height<=%u]/b", height);
}

/**
 * lattice_video_download_argv:
 * @config: (nullable): the configuration (media.video.ytdlp, .quality,
 *   matrix.proxy)
 * @page_url: the page (an http(s) link)
 * @path: the absolute file to write
 * @can_merge: whether ffmpeg is there (a video and an audio stream are
 *   joined into one MP4)
 * @error: return location for a #GError
 *
 * What lattice runs to download @page_url to @path: never through a
 * shell, without the user's yt-dlp configuration, @path's "%" escaped (it
 * is a template), the URL after "--", the file's final name printed.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): argv
 */
gchar **
lattice_video_download_argv(
	LatticeConfig  *config,
	const gchar    *page_url,
	const gchar    *path,
	gboolean        can_merge,
	GError        **error
){
	g_autofree gchar *host = url_host(page_url);
	g_autofree gchar *quality = NULL;
	g_autofree gchar *format = NULL;
	g_autofree gchar *proxy = NULL;
	g_autoptr(GString) template = NULL;
	g_auto(GStrv) base = NULL;
	GStrvBuilder *builder;
	const gchar *p;
	gchar **out;

	if (host == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an http(s) link");
		return NULL;
	}
	if (path == NULL || !g_path_is_absolute(path) || g_str_has_suffix(path, "/"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "name a file to save the video to");
		return NULL;
	}
	base = ytdlp_command(config, error);
	if (base == NULL)
		return NULL;
	/* yt-dlp reads -o as a template: a "%" of the name is written "%%" */
	template = g_string_new(NULL);
	for (p = path; *p != '\0'; p++)
	{
		if (*p == '%')
			g_string_append_c(template, '%');
		g_string_append_c(template, *p);
	}
	quality = config != NULL ? lattice_config_get_string(config, "media.video.quality") : NULL;
	format = lattice_video_download_format(quality, can_merge);
	builder = g_strv_builder_new();
	g_strv_builder_addv(builder, (const gchar **)base);
	g_strv_builder_add_many(builder, "--ignore-config", "--no-playlist", "--no-progress", "--no-warnings",
	                        "--force-overwrites", "--no-mtime", "-f", format, "-S", "vcodec:h264,acodec:aac", NULL);
	if (can_merge)
		g_strv_builder_add_many(builder, "--merge-output-format", "mp4", NULL);
	g_strv_builder_add_many(builder, "--print", "after_move:filepath", "--no-simulate", "-o", template->str, NULL);
	proxy = config != NULL ? lattice_config_get_string(config, "matrix.proxy") : NULL;
	if (proxy != NULL && *proxy != '\0')
		g_strv_builder_add_many(builder, "--proxy", proxy, NULL);
	g_strv_builder_add_many(builder, "--", page_url, NULL);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_video_suggest_filename:
 * @page_url: a video link
 *
 * A file name to offer for a download: the site and the video's id
 * ("youtube-aqz-KE-bpKQ.mp4"), safe as one path component.
 *
 * Returns: (transfer full): the name
 */
gchar *
lattice_video_suggest_filename(
	const gchar *page_url
){
	g_autoptr(GUri) uri = page_url != NULL ? g_uri_parse(page_url, G_URI_FLAGS_ENCODED, NULL) : NULL;
	g_autofree gchar *site = page_url != NULL ? lattice_video_link_site_name(page_url) : NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *query = uri != NULL ? g_uri_get_query(uri) : NULL;
	const gchar *p;

	/* YouTube's ?v=ID, else the last part of the path */
	if (query != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(query, "&", -1);
		guint i;

		for (i = 0; parts[i] != NULL && id == NULL; i++)
			if (g_str_has_prefix(parts[i], "v="))
				id = g_strdup(parts[i] + 2);
	}
	if (id == NULL && uri != NULL && g_uri_get_path(uri) != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(g_uri_get_path(uri), "/", -1);
		gint i;

		for (i = (gint)g_strv_length(parts) - 1; i >= 0 && id == NULL; i--)
			if (*parts[i] != '\0')
				id = g_strdup(parts[i]);
	}
	g_string_append(out, site != NULL && *site != '\0' ? site : "video");
	if (id != NULL)
		g_string_append_printf(out, "-%s", id);
	/* one safe component: letters, digits, "-", "_" and "." */
	for (p = out->str; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_' && *p != '.')
			out->str[p - out->str] = '_';
	g_string_ascii_down(out);
	if (out->len > 80)
		g_string_truncate(out, 80);
	while (out->len > 0 && out->str[0] == '.')
		g_string_erase(out, 0, 1);
	g_string_append(out, ".mp4");
	return g_string_free(g_steal_pointer(&out), FALSE);
}

typedef struct
{
	LatticeApp  *app;
	gchar       *page_url;
	gchar       *path;
	gchar       *written;
	gboolean     can_merge;
	GSubprocess *process;
	GError      *error;      /* what the caller is told once yt-dlp has ended */
} Download;

static void
download_free(
	gpointer data
){
	Download *d = data;

	g_clear_object(&d->app);
	g_free(d->page_url);
	g_free(d->path);
	g_free(d->written);
	g_clear_object(&d->process);
	g_clear_error(&d->error);
	g_free(d);
}

/* the file, written: private to the user, like a saved attachment */
static void
download_seal(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	Download *d = task_data;

	(void)source;
	(void)cancellable;
	if (g_chmod(d->written, 0600) != 0)
	{
		g_task_return_new_error(task, G_IO_ERROR, g_io_error_from_errno(errno), "%s: %s", d->written,
		                        g_strerror(errno));
		return;
	}
	g_task_return_pointer(task, g_strdup(d->written), g_free);
}

/* yt-dlp has ended: it writes nothing more, and its folder may be wiped. */
static void
on_ytdlp_stopped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Download *d = g_task_get_task_data(task);

	(void)g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	g_task_return_error(task, g_steal_pointer(&d->error));
}

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Download *d = g_task_get_task_data(task);
	g_autoptr(GBytes) out = NULL;
	g_autoptr(GBytes) err = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *want_dir = g_path_get_dirname(d->path);
	g_auto(GStrv) lines = NULL;
	gint i;

	if (!g_subprocess_communicate_finish(G_SUBPROCESS(source), result, &out, &err, &error))
	{
		/* cancelled: that only stops reading what yt-dlp says, and it
		 * would go on downloading */
		d->error = g_steal_pointer(&error);
		g_subprocess_force_exit(G_SUBPROCESS(source));
		g_subprocess_wait_async(G_SUBPROCESS(source), NULL, on_ytdlp_stopped, g_steal_pointer(&task));
		return;
	}
	if (!g_subprocess_get_successful(G_SUBPROCESS(source)))
	{
		g_task_return_error(task, ytdlp_failure(err));
		return;
	}
	/* the file's final name (the extension may change with a merge): in
	 * the folder asked for, else the name asked for */
	text = out != NULL ? g_utf8_make_valid(g_bytes_get_data(out, NULL), (gssize)MIN(g_bytes_get_size(out), 65536))
	                   : g_strdup("");
	lines = g_strsplit(text, "\n", -1);
	for (i = (gint)g_strv_length(lines) - 1; i >= 0 && d->written == NULL; i--)
	{
		gchar *line = g_strstrip(lines[i]);
		g_autofree gchar *dir = NULL;

		if (*line == '\0' || !g_path_is_absolute(line))
			continue;
		dir = g_path_get_dirname(line);
		if (strcmp(dir, want_dir) == 0)
			d->written = g_strdup(line);
	}
	if (d->written == NULL)
		d->written = g_strdup(d->path);
	g_task_run_in_thread(task, download_seal);
}

/* ffmpeg looked for (a search of $PATH: a worker thread) */
static void
download_find_ffmpeg(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	g_autofree gchar *ffmpeg = g_find_program_in_path("ffmpeg");

	(void)source;
	(void)task_data;
	(void)cancellable;
	g_task_return_boolean(task, ffmpeg != NULL);
}

static void
on_ffmpeg_known(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Download *d = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;

	(void)source;
	d->can_merge = g_task_propagate_boolean(G_TASK(result), NULL);
	/* cancelled while ffmpeg was looked for: yt-dlp is not started at all */
	if (g_task_return_error_if_cancelled(task))
		return;
	argv = lattice_video_download_argv(lattice_app_get_config(d->app), d->page_url, d->path, d->can_merge, &error);
	if (argv == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	d->process = lattice_relocate_subprocess_new((const gchar * const *)argv,
	                                             G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
	if (d->process == NULL)
	{
		if (g_error_matches(error, G_SPAWN_ERROR, G_SPAWN_ERROR_NOENT))
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
			                        "yt-dlp is not installed (Preferences > Media > yt-dlp command)");
		else
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot run yt-dlp: %s",
			                        error->message);
		return;
	}
	{
		/* the cancellable first: the task is handed on in the same call */
		GCancellable *cancellable = g_task_get_cancellable(task);

		g_subprocess_communicate_async(d->process, NULL, cancellable, on_downloaded, g_steal_pointer(&task));
	}
}

/**
 * lattice_video_download_async:
 * @app: the #LatticeApp (its configuration: media.video.ytdlp, .quality,
 *   matrix.proxy)
 * @page_url: the video's page (an http(s) link)
 * @path: the absolute file to write (replaced if it is there: ask first)
 * @cancellable: (nullable): stops yt-dlp
 * @callback: (scope async): called when the file is written
 * @user_data: data for @callback
 *
 * Downloads the video on @page_url with yt-dlp, at media.video.quality,
 * into @path: picture and sound in one MP4 when ffmpeg is installed (a
 * separate video and audio stream joined), else the best single stream
 * with both.  Nothing waits on the main loop: $PATH is searched and the
 * file's mode set on worker threads, yt-dlp is waited for without
 * blocking.  The file is private to the user (0600).  In the demo there
 * is nothing to download (its videos are test patterns).
 */
void
lattice_video_download_async(
	LatticeApp          *app,
	const gchar         *page_url,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) find = NULL;
	Download *d;

	g_return_if_fail(LATTICE_IS_APP(app));
	g_return_if_fail(page_url != NULL);
	g_return_if_fail(path != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_video_download_async);
	if (lattice_app_get_demo(app))
	{
		const gchar *real = g_getenv("LATTICE_VIDEO_DEMO_URL");

		if (real == NULL || (!g_str_has_prefix(real, "https://") && !g_str_has_prefix(real, "http://")))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                        "the demo's videos are test patterns: there is nothing to download");
			return;
		}
		page_url = real;
	}
	d = g_new0(Download, 1);
	d->app = g_object_ref(app);
	d->page_url = g_strdup(page_url);
	d->path = g_strdup(path);
	g_task_set_task_data(task, d, download_free);
	find = g_task_new(NULL, cancellable, on_ffmpeg_known, g_steal_pointer(&task));
	g_task_run_in_thread(find, download_find_ffmpeg);
}

/**
 * lattice_video_download_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the file written (its extension
 *   may differ from the one asked for when streams were joined)
 */
gchar *
lattice_video_download_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
