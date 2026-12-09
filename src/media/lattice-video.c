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

#include <string.h>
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
	guint i;

	if (text == NULL || sites == NULL || sites[0] == NULL)
		return NULL;
	links = lattice_text_find_links(text);
	for (i = 0; i < g_list_model_get_n_items(links); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(links, i);
		const gchar *url = lattice_text_span_get_link(span);
		guint ticks = 0;
		guint j;

		for (j = 0; j < lattice_text_span_get_start(span) && text[j] != '\0'; j++)
			if (text[j] == '`')
				ticks++;
		if (ticks % 2 == 1)
			continue;
		if (lattice_video_link_matches(url, sites))
			return g_strdup(url);
	}
	return NULL;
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
	g_autofree gchar *command = NULL;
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
	command = config != NULL ? lattice_config_get_string(config, "media.video.ytdlp") : NULL;
	if (command == NULL || *g_strstrip(command) == '\0')
	{
		g_free(command);
		command = g_strdup("yt-dlp");
	}
	if (!g_shell_parse_argv(command, NULL, &base, NULL) || base[0] == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "media.video.ytdlp is not a command lattice can run");
		return NULL;
	}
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
	GSubprocess *process;
	guint        timeout_id;
	gboolean     timed_out;
	GBytes      *out;
} Resolve;

static void
resolve_free(
	gpointer data
){
	Resolve *r = data;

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
		g_autofree gchar *why = ytdlp_error(err);
		g_autofree gchar *folded = g_utf8_casefold(why, -1);

		/* a post on a video site that is only text or pictures (most of
		 * X): not a failure, just nothing to play */
		if (strstr(folded, "no video") != NULL || strstr(folded, "no media") != NULL ||
		    strstr(folded, "does not contain a video") != NULL)
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA, "this post has no video");
		else
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", why);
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
	g_task_set_task_data(task, r, resolve_free);
	r->process = g_subprocess_newv((const gchar * const *)argv,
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
	g_subprocess_communicate_async(r->process, NULL, cancellable, on_communicated, g_object_ref(task));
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
	thumb_session = soup_session_new_with_options("timeout", 20, "user-agent", "lattice", NULL);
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

	bytes = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &error);
	if (bytes == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (soup_message_get_status(msg) != SOUP_STATUS_OK || g_bytes_get_size(bytes) > THUMBNAIL_MAX)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "no thumbnail");
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&bytes), (GDestroyNotify)g_bytes_unref);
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
 * Fetches the thumbnail (https, through matrix.proxy, at most 4 MiB).
 * Fetching contacts the site: frontends do it only after the user asked
 * for the video (or media.video.load is automatic).  The demo has none.
 */
void
lattice_video_fetch_thumbnail_async(
	LatticeApp          *app,
	LatticeVideoInfo    *info,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) error = NULL;
	SoupSession *session;
	SoupMessage *msg;

	g_return_if_fail(LATTICE_IS_APP(app));
	g_return_if_fail(LATTICE_IS_VIDEO_INFO(info));
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_video_fetch_thumbnail_async);
	if (info->thumbnail_url == NULL || lattice_app_get_demo(app))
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
	msg = soup_message_new("GET", info->thumbnail_url);
	if (msg == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no thumbnail");
		return;
	}
	g_task_set_task_data(task, msg, g_object_unref);
	soup_session_send_and_read_async(session, msg, G_PRIORITY_LOW, cancellable, on_thumbnail, g_object_ref(task));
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
};

G_DEFINE_FINAL_TYPE(LatticeVideoStream, lattice_video_stream, G_TYPE_OBJECT)

static void
lattice_video_stream_finalize(
	GObject *object
){
	LatticeVideoStream *self = LATTICE_VIDEO_STREAM(object);

	g_clear_object(&self->body);
	g_clear_object(&self->session);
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
 *   not http(s)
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
	self = g_object_new(LATTICE_TYPE_VIDEO_STREAM, NULL);
	self->uri = g_strdup(uri);
	self->headers = g_strdupv((gchar **)headers);
	if (proxy != NULL && (g_str_has_prefix(proxy, "http://") || g_str_has_prefix(proxy, "https://") ||
	                      g_str_has_prefix(proxy, "socks5://")))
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
	gint64 end = offset + LATTICE_VIDEO_CHUNK_BYTES - 1;
	goffset start = 0;
	goffset stop = 0;
	goffset total = 0;
	guint status;
	guint i;

	g_clear_object(&self->body);
	if (self->session == NULL)
	{
		self->session = soup_session_new_with_options("timeout", 20, NULL);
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
	if (n > 0)
		self->pos += n;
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
