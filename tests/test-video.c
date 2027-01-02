/* test-video.c - video links, yt-dlp descriptions, external players
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Finding a video link (sites and their subdomains only, never a
 * look-alike, never inside inline code), reading yt-dlp's description
 * (qualities per height with the best codec, audio paired, only http(s)
 * streams kept, no cookies), the command lattice runs (no shell, "--"
 * before the URL), resolving through a fake yt-dlp (success, failure,
 * not installed), and the external players: found on PATH and as user
 * and system Flatpaks (fake folders), chosen by the configuration, and
 * the commands that start them.
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <errno.h>
#include <signal.h>
#include <string.h>

static const gchar *sites[] = { "youtube.com", "youtu.be", "x.com", "odysee.com", NULL };

static gchar *
fixture(
	const gchar *name,
	gsize       *len
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, "video", name, NULL);
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, len, NULL));
	return text;
}

/* ── links ───────────────────────────────────────────────────────────── */

static void
test_links(void)
{
	g_autofree gchar *a = NULL;
	g_autofree gchar *name = NULL;

	a = lattice_video_link_find("watch this https://www.youtube.com/watch?v=abc please", sites);
	g_assert_cmpstr(a, ==, "https://www.youtube.com/watch?v=abc");
	g_clear_pointer(&a, g_free);
	a = lattice_video_link_find("https://example.org/x and https://youtu.be/abc", sites);
	g_assert_cmpstr(a, ==, "https://youtu.be/abc");
	g_clear_pointer(&a, g_free);
	/* look-alikes and other schemes are not videos */
	g_assert_null(lattice_video_link_find("https://notyoutube.com/x", sites));
	g_assert_null(lattice_video_link_find("https://youtube.com.evil.example/x", sites));
	g_assert_null(lattice_video_link_find("ftp://youtube.com/x", sites));
	/* inside inline code it is code */
	g_assert_null(lattice_video_link_find("run `curl https://youtube.com/x` now", sites));
	g_assert_null(lattice_video_link_find(NULL, sites));
	g_assert_null(lattice_video_link_find("https://youtube.com/x", NULL));
	g_assert_true(lattice_video_link_matches("https://m.youtube.com/watch?v=a", sites));
	g_assert_true(lattice_video_link_matches("https://X.COM/u/status/1", sites));
	g_assert_false(lattice_video_link_matches("https://vimeo.com/1", sites));

	name = lattice_video_link_site_name("https://music.youtube.com/watch?v=1");
	g_assert_cmpstr(name, ==, "YouTube");
	g_clear_pointer(&name, g_free);
	name = lattice_video_link_site_name("https://twitter.com/a/status/1");
	g_assert_cmpstr(name, ==, "X");
	g_clear_pointer(&name, g_free);
	name = lattice_video_link_site_name("https://www.example.org/v");
	g_assert_cmpstr(name, ==, "example.org");
	g_clear_pointer(&name, g_free);

	name = lattice_video_format_duration(245);
	g_assert_cmpstr(name, ==, "4:05");
	g_clear_pointer(&name, g_free);
	name = lattice_video_format_duration(3723);
	g_assert_cmpstr(name, ==, "1:02:03");
}

/* ── descriptions ────────────────────────────────────────────────────── */

static LatticeVideoFormat *
format_at(
	LatticeVideoInfo *info,
	guint             i
){
	LatticeVideoFormat *f = g_list_model_get_item(lattice_video_info_get_formats(info), i);

	g_object_unref(f);  /* the info keeps it */
	return f;
}

/* split audio and video: one entry per height, best codec, AAC paired */
static void
test_youtube(void)
{
	gsize len;
	g_autofree gchar *json = fixture("youtube.json", &len);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;
	g_auto(GStrv) headers = NULL;
	LatticeVideoFormat *f;
	GListModel *formats;

	info = lattice_video_info_new_from_json("https://youtube.com/watch?v=abc", json, (gssize)len, &error);
	g_assert_no_error(error);
	g_assert_nonnull(info);
	/* a title is one line */
	g_assert_cmpstr(lattice_video_info_get_title(info), ==, "A talk about GLib");
	g_assert_cmpstr(lattice_video_info_get_uploader(info), ==, "Some Channel");
	g_assert_cmpstr(lattice_video_info_get_site_name(info), ==, "YouTube");
	g_assert_cmpint(lattice_video_info_get_duration(info), ==, 245);
	g_assert_cmpstr(lattice_video_info_get_thumbnail_url(info), ==, "https://i.ytimg.com/vi/abc/hq.jpg");
	formats = lattice_video_info_get_formats(info);
	/* 2160, 1080, 720, 360 and audio; the DASH manifest and the storyboard are not formats */
	g_assert_cmpuint(g_list_model_get_n_items(formats), ==, 5);

	f = format_at(info, 0);
	g_assert_cmpuint(lattice_video_format_get_height(f), ==, 2160);
	g_assert_cmpstr(lattice_video_format_get_label(f), ==, "2160p (4K)");
	f = format_at(info, 1);
	g_assert_cmpstr(lattice_video_format_get_label(f), ==, "1080p60 (Full HD)");
	/* H.264 over VP9 at the same height, with the AAC audio */
	g_assert_cmpstr(lattice_video_format_get_video_uri(f), ==, "https://rr1.googlevideo.com/v299");
	g_assert_cmpstr(lattice_video_format_get_audio_uri(f), ==, "https://rr1.googlevideo.com/a140");
	f = format_at(info, 2);
	g_assert_cmpstr(lattice_video_format_get_label(f), ==, "720p (HD)");
	g_assert_cmpstr(lattice_video_format_get_video_uri(f), ==, "https://rr1.googlevideo.com/v136");
	f = format_at(info, 3);
	g_assert_cmpuint(lattice_video_format_get_height(f), ==, 360);
	f = format_at(info, 4);
	g_assert_true(lattice_video_format_get_audio_only(f));
	g_assert_cmpstr(lattice_video_format_get_label(f), ==, "Audio only");
	g_assert_null(lattice_video_format_get_video_uri(f));
	g_assert_cmpstr(lattice_video_format_get_audio_uri(f), ==, "https://rr1.googlevideo.com/a140");

	/* headers: kept, but never a cookie */
	headers = lattice_video_format_get_headers(format_at(info, 0));
	g_assert_true(g_strv_contains((const gchar * const *)headers, "User-Agent: Mozilla/5.0"));
	g_assert_false(g_strv_contains((const gchar * const *)headers, "Cookie: secret=1"));

	/* picking: the highest at or below, best, audio, the lowest when all higher */
	g_assert_cmpuint(lattice_video_format_get_height(lattice_video_info_pick_format(info, "720p")), ==, 720);
	g_assert_cmpuint(lattice_video_format_get_height(lattice_video_info_pick_format(info, "1440p")), ==, 1080);
	g_assert_cmpuint(lattice_video_format_get_height(lattice_video_info_pick_format(info, "best")), ==, 2160);
	g_assert_true(lattice_video_format_get_audio_only(lattice_video_info_pick_format(info, "audio")));
	g_assert_cmpuint(lattice_video_format_get_height(lattice_video_info_pick_format(info, "144p")), ==, 360);
	/* one stream with both, for players that take streams */
	g_assert_cmpstr(lattice_video_info_get_direct_uri(info), ==, "https://rr1.googlevideo.com/p18");
}

/* progressive only, a single-stream page, HLS with separate audio */
static void
test_other_sites(void)
{
	gsize len;
	g_autofree gchar *odysee = fixture("odysee.json", &len);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;
	g_autofree gchar *single = NULL;
	g_autofree gchar *hls = NULL;

	/* no codecs at all: taken as one stream with both */
	info = lattice_video_info_new_from_json("https://odysee.com/@a/b", odysee, (gssize)len, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_video_info_get_formats(info)), ==, 1);
	g_assert_cmpuint(lattice_video_format_get_height(format_at(info, 0)), ==, 1080);
	g_assert_null(lattice_video_format_get_audio_uri(format_at(info, 0)));
	g_assert_cmpstr(lattice_video_info_get_site_name(info), ==, "Odysee");
	g_clear_object(&info);

	single = fixture("single.json", &len);
	info = lattice_video_info_new_from_json("https://video.example/p", single, (gssize)len, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_video_format_get_video_uri(format_at(info, 0)), ==, "https://video.example/clip.mp4");
	g_clear_object(&info);

	hls = fixture("hls.json", &len);
	info = lattice_video_info_new_from_json("https://x.com/a/status/1", hls, (gssize)len, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_video_info_get_site_name(info), ==, "X");
	g_assert_cmpint(lattice_video_info_get_duration(info), ==, 12);
	/* 720p (one entry) and audio */
	g_assert_cmpuint(g_list_model_get_n_items(lattice_video_info_get_formats(info)), ==, 2);
}

/* a description is a stranger's: local files, credentials, data: refused */
static void
test_hostile(void)
{
	gsize len;
	g_autofree gchar *hostile = fixture("hostile.json", &len);
	g_autofree gchar *playlist = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;

	info = lattice_video_info_new_from_json("https://youtube.com/watch?v=x", hostile, (gssize)len, &error);
	g_assert_null(info);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	playlist = fixture("playlist.json", &len);
	info = lattice_video_info_new_from_json("https://youtube.com/playlist?list=1", playlist, (gssize)len, &error);
	g_assert_null(info);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	info = lattice_video_info_new_from_json("https://youtube.com/x", "not json", -1, &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	info = lattice_video_info_new_from_json("https://youtube.com/x", "[1, 2]", -1, &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* the demo plays test patterns, never the network */
static void
test_demo(void)
{
	g_autoptr(LatticeVideoInfo) info = lattice_video_info_new_demo("https://www.youtube.com/watch?v=demo");
	LatticeVideoFormat *f = lattice_video_info_pick_format(info, "720p");

	g_assert_cmpuint(lattice_video_format_get_height(f), ==, 720);
	g_assert_true(g_str_has_prefix(lattice_video_format_get_video_uri(f), LATTICE_VIDEO_TEST_SCHEME "://"));
	g_assert_true(g_str_has_prefix(lattice_video_format_get_audio_uri(f), LATTICE_VIDEO_TEST_SCHEME "://"));
}

/* ── yt-dlp ──────────────────────────────────────────────────────────── */

static void
test_argv(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	guint n;

	argv = lattice_video_ytdlp_argv(config, "https://youtube.com/watch?v=a", &error);
	g_assert_no_error(error);
	n = g_strv_length(argv);
	g_assert_cmpstr(argv[0], ==, "yt-dlp");
	g_assert_true(g_strv_contains((const gchar * const *)argv, "--ignore-config"));
	g_assert_true(g_strv_contains((const gchar * const *)argv, "--no-playlist"));
	g_assert_cmpstr(argv[n - 2], ==, "--");
	g_assert_cmpstr(argv[n - 1], ==, "https://youtube.com/watch?v=a");
	g_clear_pointer(&argv, g_strfreev);

	/* a command with arguments, and the proxy */
	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", "flatpak run --command=yt-dlp io.mpv.Mpv",
	                                        &error));
	g_assert_true(lattice_config_set_string(config, "matrix.proxy", "socks5://127.0.0.1:9050", &error));
	argv = lattice_video_ytdlp_argv(config, "https://youtube.com/watch?v=a", &error);
	g_assert_cmpstr(argv[0], ==, "flatpak");
	g_assert_cmpstr(argv[2], ==, "--command=yt-dlp");
	g_assert_true(g_strv_contains((const gchar * const *)argv, "socks5://127.0.0.1:9050"));
	g_clear_pointer(&argv, g_strfreev);

	/* only web links */
	g_assert_null(lattice_video_ytdlp_argv(config, "file:///etc/passwd", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", "'unterminated", &error));
	g_assert_null(lattice_video_ytdlp_argv(config, "https://youtube.com/x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
}

typedef struct
{
	gboolean          done;
	LatticeVideoInfo *info;
	GError           *error;
} Resolved;

static void
on_resolved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Resolved *r = user_data;

	(void)source;
	r->info = lattice_video_resolve_finish(result, &r->error);
	r->done = TRUE;
}

static void
resolve(
	LatticeApp  *app,
	const gchar *url,
	Resolved    *r
){
	memset(r, 0, sizeof *r);
	lattice_video_resolve_async(app, url, NULL, on_resolved, r);
	while (!r->done)
		g_main_context_iteration(NULL, TRUE);
}

/* the child, waited for without blocking: success, failure, missing */
static void
test_resolve(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(LATTICE_TEST_FIXTURES, "video", NULL);
	g_autofree gchar *script = g_build_filename(dir, "fake-yt-dlp.sh", NULL);
	g_autofree gchar *quoted_script = g_shell_quote(script);
	g_autofree gchar *quoted_dir = g_shell_quote(dir);
	g_autofree gchar *command = g_strdup_printf("bash %s %s", quoted_script, quoted_dir);
	Resolved r;

	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", command, &error));
	app = lattice_app_new(config);

	resolve(app, "https://youtube.com/watch?v=abc", &r);
	g_assert_no_error(r.error);
	g_assert_cmpstr(lattice_video_info_get_title(r.info), ==, "A talk about GLib");
	g_clear_object(&r.info);

	/* yt-dlp's own error, cleaned up for a person */
	resolve(app, "https://youtube.com/watch?v=fail", &r);
	g_assert_null(r.info);
	g_assert_error(r.error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_assert_cmpstr(r.error->message, ==, "[youtube] abc: Video unavailable");
	g_clear_error(&r.error);

	/* a post with no video is not a failure: nothing to play */
	resolve(app, "https://x.com/someone/status/novideo", &r);
	g_assert_null(r.info);
	g_assert_error(r.error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA);
	g_assert_cmpstr(r.error->message, ==, "this post has no video");
	g_clear_error(&r.error);

	/* not installed */
	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", "/nonexistent/yt-dlp", &error));
	resolve(app, "https://youtube.com/watch?v=other", &r);
	g_assert_error(r.error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&r.error);

	/* a description is reused: the first video still answers */
	resolve(app, "https://youtube.com/watch?v=abc", &r);
	g_assert_no_error(r.error);
	g_clear_object(&r.info);
}

/* ── external players ────────────────────────────────────────────────── */

static void
touch_exec(
	const gchar *dir,
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, "#!/bin/sh\nexit 0\n", -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
}

static LatticeExternalPlayer *
player_at(
	GListModel *list,
	guint       i
){
	LatticeExternalPlayer *p = g_list_model_get_item(list, i);

	g_object_unref(p);
	return p;
}

/* found on PATH and as Flatpaks; in preference order */
static void
test_players_detect(void)
{
	g_autofree gchar *root = g_dir_make_tmp("lattice-players-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autofree gchar *sys = g_build_filename(root, "system", NULL);
	g_autoptr(GListModel) found = NULL;
	g_autoptr(GListModel) none = NULL;
	g_autofree gchar *desc = NULL;

	touch_exec(bin, "vlc");
	touch_exec(bin, "flatpak");
	touch_exec(user, "io.mpv.Mpv");
	touch_exec(sys, "com.github.rafostar.Clapper");
	found = lattice_external_players_detect_in(bin, user, sys);
	g_assert_cmpuint(g_list_model_get_n_items(found), ==, 3);
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 0)), ==, "mpv");
	g_assert_cmpint(lattice_external_player_get_kind(player_at(found, 0)), ==, LATTICE_EXTERNAL_PLAYER_FLATPAK_USER);
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 1)), ==, "clapper");
	g_assert_cmpint(lattice_external_player_get_kind(player_at(found, 1)), ==, LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM);
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 2)), ==, "vlc");
	desc = lattice_external_player_describe(player_at(found, 0));
	g_assert_cmpstr(desc, ==, "mpv (Flatpak, user)");
	g_assert_true(lattice_external_player_get_takes_pages(player_at(found, 0)));
	g_assert_false(lattice_external_player_get_takes_pages(player_at(found, 1)));

	/* a Flatpak app needs flatpak itself */
	none = lattice_external_players_detect_in(user, user, sys);
	g_assert_cmpuint(g_list_model_get_n_items(none), ==, 0);
}

/* the commands: mpv with a window forced and "--", a Flatpak with --user / --system and file
 * forwarding for a local file, a custom command with %u */
static void
test_players_argv(void)
{
	g_autofree gchar *root = g_dir_make_tmp("lattice-players-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autofree gchar *mpv = g_build_filename(bin, "mpv", NULL);
	g_autofree gchar *flatpak = g_build_filename(bin, "flatpak", NULL);
	g_autoptr(GListModel) found = NULL;
	g_autoptr(LatticeExternalPlayer) custom = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;

	touch_exec(bin, "mpv");
	touch_exec(bin, "flatpak");
	touch_exec(user, "com.github.rafostar.Clapper");
	found = lattice_external_players_detect_in(bin, user, NULL);

	argv = lattice_external_player_build_argv(player_at(found, 0), "https://youtube.com/watch?v=a", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(argv), ==, 4);
	g_assert_cmpstr(argv[0], ==, mpv);
	/* a window even for audio: closed like any window */
	g_assert_cmpstr(argv[1], ==, "--force-window=yes");
	g_assert_cmpstr(argv[2], ==, "--");
	g_assert_cmpstr(argv[3], ==, "https://youtube.com/watch?v=a");
	g_clear_pointer(&argv, g_strfreev);

	argv = lattice_external_player_build_argv(player_at(found, 1), "https://cdn.example/v.mp4", &error);
	g_assert_cmpstr(argv[0], ==, flatpak);
	g_assert_cmpstr(argv[1], ==, "run");
	g_assert_cmpstr(argv[2], ==, "--user");
	g_assert_cmpstr(argv[3], ==, "com.github.rafostar.Clapper");
	g_assert_cmpstr(argv[4], ==, "https://cdn.example/v.mp4");
	g_clear_pointer(&argv, g_strfreev);

	/* a local file into a sandbox: forwarded, that file only */
	argv = lattice_external_player_build_argv(player_at(found, 1), "/run/user/1000/lattice-play-x/v.mp4", &error);
	g_assert_cmpstr(argv[3], ==, "--file-forwarding");
	g_assert_cmpstr(argv[5], ==, "@@");
	g_assert_cmpstr(argv[6], ==, "/run/user/1000/lattice-play-x/v.mp4");
	g_assert_cmpstr(argv[7], ==, "@@");
	g_clear_pointer(&argv, g_strfreev);

	/* nothing but web links and absolute paths */
	g_assert_null(lattice_external_player_build_argv(player_at(found, 0), "file:///etc/passwd", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_external_player_build_argv(player_at(found, 0), "--script=evil.lua", &error));
	g_clear_error(&error);

	custom = lattice_external_player_new_custom("mpv --force-window=immediate --title='lattice %u' %u", &error);
	g_assert_no_error(error);
	argv = lattice_external_player_build_argv(custom, "https://x.com/a", &error);
	g_assert_cmpuint(g_strv_length(argv), ==, 4);
	g_assert_cmpstr(argv[2], ==, "--title=lattice https://x.com/a");
	g_assert_cmpstr(argv[3], ==, "https://x.com/a");
	g_clear_pointer(&argv, g_strfreev);
	g_clear_object(&custom);
	custom = lattice_external_player_new_custom("vlc", &error);
	argv = lattice_external_player_build_argv(custom, "https://x.com/a", &error);
	g_assert_cmpstr(argv[1], ==, "https://x.com/a");
	g_clear_pointer(&argv, g_strfreev);
	g_clear_object(&custom);
	g_assert_null(lattice_external_player_new_custom("", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
}

/* a link's start time (?t=, &t=, ?start=, #t=): the forms the sites write,
 * and everything else (a stranger's text) starts at the beginning */
static void
test_start(void)
{
	gsize len;
	g_autofree gchar *json = fixture("youtube.json", &len);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;
	g_autofree gchar *late = NULL;

	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/zg3QsSL9zQU?t=3"), ==, 3);
	g_assert_cmpuint(lattice_video_link_start("https://www.youtube.com/watch?v=zg3QsSL9zQU&t=90s"), ==, 90);
	g_assert_cmpuint(lattice_video_link_start("https://www.youtube.com/watch?t=1m30s&v=a"), ==, 90);
	g_assert_cmpuint(lattice_video_link_start("https://www.twitch.tv/videos/1?t=1h2m3s"), ==, 3723);
	g_assert_cmpuint(lattice_video_link_start("https://youtube.com/watch?v=a&t=2m"), ==, 120);
	g_assert_cmpuint(lattice_video_link_start("https://youtube.com/watch?v=a&t=1m30"), ==, 90);
	g_assert_cmpuint(lattice_video_link_start("https://youtube.com/watch?v=a&t=1H2M3S"), ==, 3723);
	g_assert_cmpuint(lattice_video_link_start("https://www.youtube.com/embed/a?start=42"), ==, 42);
	g_assert_cmpuint(lattice_video_link_start("https://vimeo.com/1#t=1m5s"), ==, 65);
	/* no time, or not a web link */
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=0"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start(NULL), ==, 0);
	g_assert_cmpuint(lattice_video_link_start(""), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("file:///v.mp4?t=3"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("javascript:x?t=3"), ==, 0);
	/* "tt=", "start" without a value, another parameter's value */
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?tt=3"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?start"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?x=t=3"), ==, 0);
	/* malformed: signs, fractions, spaces, letters, units out of order or twice, no number */
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=-3"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=%2B3"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=3.5"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=3%20"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=abc"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=3x"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=3s2m"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=1m1m"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=3s4"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=s"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t="), ==, 0);
	/* out of range: ten digits, past a week, a sum past a week */
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=1234567890"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=604801"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=604800"), ==, LATTICE_VIDEO_MAX_START_S);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=999999999h"), ==, 0);
	g_assert_cmpuint(lattice_video_link_start("https://youtu.be/a?t=168h1s"), ==, 0);

	/* the described video: inside its length, past it, live */
	info = lattice_video_info_new_from_json("https://youtu.be/abc?t=1m", json, (gssize)len, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(lattice_video_info_get_start(info), ==, 60);
	g_clear_object(&info);
	/* 245 s long: 4m5s is the end, so the beginning */
	info = lattice_video_info_new_from_json("https://youtu.be/abc?t=4m5s", json, (gssize)len, &error);
	g_assert_cmpuint(lattice_video_info_get_start(info), ==, 0);
	g_clear_object(&info);
	late = g_strdup("{\"_type\":\"video\",\"title\":\"Live\",\"is_live\":true,\"url\":\"https://video.example/live.m3u8\","
	                "\"protocol\":\"m3u8_native\",\"vcodec\":\"h264\",\"acodec\":\"aac\",\"height\":720}");
	info = lattice_video_info_new_from_json("https://www.twitch.tv/someone?t=30", late, -1, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_video_info_get_is_live(info));
	g_assert_cmpuint(lattice_video_info_get_start(info), ==, 0);
}

/* a start time on the command: mpv --start, Celluloid --mpv-start, VLC
 * --start-time, %t in a custom command; Clapper has none */
static void
test_players_start(void)
{
	g_autofree gchar *root = g_dir_make_tmp("lattice-players-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autofree gchar *user = g_build_filename(root, "user", NULL);
	g_autoptr(GListModel) found = NULL;
	g_autoptr(LatticeExternalPlayer) custom = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;

	touch_exec(bin, "mpv");
	touch_exec(bin, "celluloid");
	touch_exec(bin, "vlc");
	touch_exec(bin, "flatpak");
	touch_exec(user, "com.github.rafostar.Clapper");
	found = lattice_external_players_detect_in(bin, user, NULL);
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 0)), ==, "mpv");
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 1)), ==, "celluloid");
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 2)), ==, "clapper");
	g_assert_cmpstr(lattice_external_player_get_id(player_at(found, 3)), ==, "vlc");

	/* mpv: the option before "--", the link after it */
	argv = lattice_external_player_build_argv_at(player_at(found, 0), "https://youtu.be/a?t=3", 3, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(argv), ==, 5);
	g_assert_cmpstr(argv[1], ==, "--force-window=yes");
	g_assert_cmpstr(argv[2], ==, "--start=3");
	g_assert_cmpstr(argv[3], ==, "--");
	g_assert_cmpstr(argv[4], ==, "https://youtu.be/a?t=3");
	g_clear_pointer(&argv, g_strfreev);
	/* no start: the same command as before */
	argv = lattice_external_player_build_argv_at(player_at(found, 0), "https://youtu.be/a", 0, &error);
	g_assert_cmpuint(g_strv_length(argv), ==, 4);
	g_clear_pointer(&argv, g_strfreev);
	/* past the bound: the beginning */
	argv = lattice_external_player_build_argv_at(player_at(found, 0), "https://youtu.be/a", LATTICE_VIDEO_MAX_START_S + 1,
	                                             &error);
	g_assert_cmpuint(g_strv_length(argv), ==, 4);
	g_clear_pointer(&argv, g_strfreev);

	argv = lattice_external_player_build_argv_at(player_at(found, 1), "https://youtu.be/a", 90, &error);
	g_assert_cmpstr(argv[1], ==, "--mpv-start=90");
	g_assert_cmpstr(argv[2], ==, "https://youtu.be/a");
	g_clear_pointer(&argv, g_strfreev);
	argv = lattice_external_player_build_argv_at(player_at(found, 2), "https://cdn.example/v.mp4", 90, &error);
	g_assert_cmpuint(g_strv_length(argv), ==, 5);
	g_assert_cmpstr(argv[4], ==, "https://cdn.example/v.mp4");
	g_clear_pointer(&argv, g_strfreev);
	argv = lattice_external_player_build_argv_at(player_at(found, 3), "https://cdn.example/v.mp4", 90, &error);
	g_assert_cmpstr(argv[1], ==, "--start-time=90");
	g_assert_cmpstr(argv[2], ==, "https://cdn.example/v.mp4");
	g_clear_pointer(&argv, g_strfreev);

	/* %t is the start, %u the link */
	custom = lattice_external_player_new_custom("mpv --start=%t %u", &error);
	g_assert_no_error(error);
	argv = lattice_external_player_build_argv_at(custom, "https://x.com/a?t=42", 42, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(argv), ==, 3);
	g_assert_cmpstr(argv[1], ==, "--start=42");
	g_assert_cmpstr(argv[2], ==, "https://x.com/a?t=42");
	g_clear_pointer(&argv, g_strfreev);
	argv = lattice_external_player_build_argv(custom, "https://x.com/a", &error);
	g_assert_cmpstr(argv[1], ==, "--start=0");
}

/* the configuration picks: auto, by id, custom, missing */
static void
test_players_choose(void)
{
	g_autofree gchar *root = g_dir_make_tmp("lattice-players-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autoptr(GListModel) found = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeExternalPlayer) p = NULL;

	touch_exec(bin, "vlc");
	touch_exec(bin, "celluloid");
	found = lattice_external_players_detect_in(bin, NULL, NULL);
	p = lattice_external_players_choose(found, config, &error);
	g_assert_cmpstr(lattice_external_player_get_id(p), ==, "celluloid");
	g_clear_object(&p);
	g_assert_true(lattice_config_set_string(config, "media.video.external_player", "vlc", &error));
	p = lattice_external_players_choose(found, config, &error);
	g_assert_cmpstr(lattice_external_player_get_id(p), ==, "vlc");
	g_clear_object(&p);
	g_assert_true(lattice_config_set_string(config, "media.video.external_player", "mpv", &error));
	p = lattice_external_players_choose(found, config, &error);
	g_assert_null(p);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_true(lattice_config_set_string(config, "media.video.external_player", "custom", &error));
	g_assert_true(lattice_config_set_string(config, "media.video.external_command", "my-player %u", &error));
	p = lattice_external_players_choose(found, config, &error);
	g_assert_cmpint(lattice_external_player_get_kind(p), ==, LATTICE_EXTERNAL_PLAYER_CUSTOM);
	g_assert_cmpstr(lattice_external_player_get_name(p), ==, "my-player");
	g_clear_object(&p);
	g_assert_null(lattice_external_players_choose(NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
}

/*
 * test_players_proxy:
 *
 * With matrix.proxy set a chosen player asks before it opens a link by
 * itself (nothing is started); a yes starts it, a file needs no yes, and
 * neither does anything once the proxy is gone.
 */
static void
test_players_proxy(void)
{
	g_autofree gchar *root = g_dir_make_tmp("lattice-players-XXXXXX", NULL);
	g_autofree gchar *bin = g_build_filename(root, "bin", NULL);
	g_autofree gchar *mpv = g_build_filename(bin, "mpv", NULL);
	g_autofree gchar *ran = g_build_filename(root, "ran", NULL);
	g_autofree gchar *script = g_strdup_printf("#!/bin/sh\nfor a; do last=$a; done\necho \"$last\" >> '%s'\n", ran);
	g_autofree gchar *log = NULL;
	g_autoptr(GListModel) found = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeExternalPlayer) p = NULL;
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;

	touch_exec(bin, "mpv");
	g_assert_true(g_file_set_contents(mpv, script, -1, NULL));
	found = lattice_external_players_detect_in(bin, NULL, NULL);
	g_assert_true(lattice_config_set_string(config, "matrix.proxy", "socks5://127.0.0.1:9050", &error));
	p = lattice_external_players_choose(found, config, &error);
	g_assert_no_error(error);

	g_assert_false(lattice_external_player_launch_at(p, "https://youtu.be/one", 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_nonnull(strstr(error->message, "matrix.proxy"));
	g_clear_error(&error);
	g_assert_false(lattice_external_player_launch(p, "https://youtu.be/two", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);

	g_assert_true(lattice_external_player_launch_direct(p, "https://youtu.be/yes", 0, &error));
	g_assert_no_error(error);
	while (g_get_monotonic_time() < deadline && (log == NULL || strstr(log, "yes\n") == NULL))
	{
		g_clear_pointer(&log, g_free);
		(void)g_file_get_contents(ran, &log, NULL, NULL);
		g_usleep(10000);
	}
	g_assert_cmpstr(log, ==, "https://youtu.be/yes\n");

	g_assert_true(lattice_external_player_launch(p, "/nonexistent/film.mp4", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_config_set_string(config, "matrix.proxy", "", &error));
	g_assert_true(lattice_external_player_launch(p, "https://youtu.be/three", &error));
	g_assert_no_error(error);
}

/* ── long signed URLs, files before playlists ─────────────────────── */

/* a signed URL longer than any title is kept whole (cut short, its server
 * refuses it with 403); one past the cap is dropped, never cut; a file
 * is preferred to an HLS playlist at the same height, even a smoother one */
static void
test_long_urls(void)
{
	gsize len;
	g_autofree gchar *json = fixture("long-urls.json", &len);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVideoInfo) info = NULL;
	LatticeVideoFormat *f;
	const gchar *uri;

	info = lattice_video_info_new_from_json("https://youtube.com/watch?v=long", json, (gssize)len, &error);
	g_assert_no_error(error);
	/* 1080 (a playlist only), 720 and audio; the 1440 stream's URL is past the cap */
	g_assert_cmpuint(g_list_model_get_n_items(lattice_video_info_get_formats(info)), ==, 3);
	f = format_at(info, 0);
	g_assert_cmpuint(lattice_video_format_get_height(f), ==, 1080);
	g_assert_cmpstr(lattice_video_format_get_video_uri(f), ==,
	                "https://manifest.googlevideo.com/api/manifest/hls_playlist/v612");
	f = format_at(info, 1);
	g_assert_cmpstr(lattice_video_format_get_label(f), ==, "720p (HD)");
	uri = lattice_video_format_get_video_uri(f);
	g_assert_true(g_str_has_prefix(uri, "https://rr3---sn-abc.googlevideo.com/videoplayback?expire=1&"));
	g_assert_true(g_str_has_suffix(uri, "&sig=END&v=136"));
	g_assert_cmpuint(strlen(uri), >, 1400);
	/* the audio: the file, not the playlist with the higher bitrate */
	g_assert_true(g_str_has_suffix(lattice_video_format_get_audio_uri(f), "&sig=END&a=140"));
	g_assert_true(lattice_video_format_get_audio_only(format_at(info, 2)));
	g_assert_cmpuint(strlen(lattice_video_info_get_thumbnail_url(info)), >, 700);
	/* YouTube's files are read in ranges; its playlists, and others, are not */
	g_assert_true(lattice_video_uri_wants_chunks(uri));
	g_assert_false(lattice_video_uri_wants_chunks("https://manifest.googlevideo.com/api/manifest/hls_playlist/v612"));
	g_assert_false(lattice_video_uri_wants_chunks("https://googlevideo.com.evil.example/videoplayback?x=1"));
	g_assert_false(lattice_video_uri_wants_chunks("http://rr1.googlevideo.com/videoplayback?x=1"));
	g_assert_false(lattice_video_uri_wants_chunks("https://example.com/videoplayback"));
}

/* ── reading a stream in bounded ranges ──────────────────────────────── */

#define STREAM_BYTES (LATTICE_VIDEO_CHUNK_BYTES + 300 * 1024)

typedef struct
{
	GMainContext *context;
	GMainLoop    *loop;
	SoupServer   *server;
	GThread      *thread;
	guint8       *data;
	GHashTable   *files;    /* path -> GBytes: other files served (else @data) */
	GPtrArray    *ranges;   /* the Range headers asked for */
	GMutex        lock;
	gchar        *base;
	GCond         ready;
	gboolean      up;
} RangeServer;

static void
range_handler(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	RangeServer *rs = user_data;
	SoupMessageHeaders *req = soup_server_message_get_request_headers(msg);
	SoupMessageHeaders *resp = soup_server_message_get_response_headers(msg);
	const gchar *range = soup_message_headers_get_one(req, "Range");
	GBytes *file = rs->files != NULL ? g_hash_table_lookup(rs->files, path) : NULL;
	const guint8 *data = file != NULL ? g_bytes_get_data(file, NULL) : rs->data;
	gint64 total = file != NULL ? (gint64)g_bytes_get_size(file) : STREAM_BYTES;
	gint64 start = 0;
	gint64 end = total - 1;
	g_autofree gchar *content_range = NULL;

	(void)server;
	(void)query;
	g_mutex_lock(&rs->lock);
	g_ptr_array_add(rs->ranges, g_strdup(range != NULL ? range : "(none)"));
	g_mutex_unlock(&rs->lock);
	if (g_strcmp0(path, "/forbidden") == 0)
	{
		soup_server_message_set_status(msg, SOUP_STATUS_FORBIDDEN, NULL);
		return;
	}
	if (g_strcmp0(soup_message_headers_get_one(req, "User-Agent"), "Test-Agent/1") != 0)
	{
		soup_server_message_set_status(msg, SOUP_STATUS_BAD_REQUEST, NULL);
		return;
	}
	if (range != NULL && sscanf(range, "bytes=%" G_GINT64_FORMAT "-%" G_GINT64_FORMAT, &start, &end) >= 1)
	{
		end = MIN(end, total - 1);
		content_range = g_strdup_printf("bytes %" G_GINT64_FORMAT "-%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT, start,
		                                end, total);
		soup_message_headers_replace(resp, "Content-Range", content_range);
		soup_server_message_set_status(msg, SOUP_STATUS_PARTIAL_CONTENT, NULL);
	}
	else
		soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response(msg, "video/mp4", SOUP_MEMORY_STATIC, (const gchar *)data + start,
	                                 (gsize)(end - start + 1));
}

static gpointer
range_server_thread(
	gpointer data
){
	RangeServer *rs = data;
	g_autoptr(GError) error = NULL;
	GSList *uris;

	g_main_context_push_thread_default(rs->context);
	rs->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(rs->server, NULL, range_handler, rs, NULL);
	g_assert_true(soup_server_listen_local(rs->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(rs->server);
	g_mutex_lock(&rs->lock);
	rs->base = g_uri_to_string(uris->data);
	rs->up = TRUE;
	g_cond_signal(&rs->ready);
	g_mutex_unlock(&rs->lock);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_main_loop_run(rs->loop);
	soup_server_disconnect(rs->server);
	g_object_unref(rs->server);
	g_main_context_pop_thread_default(rs->context);
	return NULL;
}

/* the server up on its own thread, serving @data (and @files) */
static void
range_server_start(
	RangeServer *rs
){
	rs->ranges = g_ptr_array_new_with_free_func(g_free);
	g_mutex_init(&rs->lock);
	g_cond_init(&rs->ready);
	rs->context = g_main_context_new();
	rs->loop = g_main_loop_new(rs->context, FALSE);
	rs->thread = g_thread_new("range-server", range_server_thread, rs);
	g_mutex_lock(&rs->lock);
	while (!rs->up)
		g_cond_wait(&rs->ready, &rs->lock);
	g_mutex_unlock(&rs->lock);
}

static void
range_server_stop(
	RangeServer *rs
){
	g_main_loop_quit(rs->loop);
	g_thread_join(rs->thread);
	g_main_loop_unref(rs->loop);
	g_main_context_unref(rs->context);
	g_ptr_array_unref(rs->ranges);
	g_clear_pointer(&rs->files, g_hash_table_unref);
	g_mutex_clear(&rs->lock);
	g_cond_clear(&rs->ready);
	g_free(rs->base);
}

/* bounded ranges in order, the size from Content-Range, a seek, the
 * headers sent, the end, a refusal */
static void
test_stream_ranges(void)
{
	RangeServer rs = { 0 };
	const gchar *headers[] = { "User-Agent: Test-Agent/1", "Range: bytes=5-6", NULL };
	g_autoptr(LatticeVideoStream) stream = NULL;
	g_autoptr(LatticeVideoStream) refused = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uri = NULL;
	g_autofree gchar *forbidden = NULL;
	g_autofree guint8 *buffer = g_malloc(256 * 1024);
	gint64 offset = 0;
	gssize n;
	guint i;
	gchar *expect;

	rs.data = g_malloc(STREAM_BYTES);
	for (i = 0; i < STREAM_BYTES; i++)
		rs.data[i] = (guint8)(i * 7 + (i >> 16));
	range_server_start(&rs);
	uri = g_strconcat(rs.base, "video?clen=", NULL);
	forbidden = g_strconcat(rs.base, "forbidden", NULL);

	g_assert_null(lattice_video_stream_new("file:///etc/passwd", NULL, NULL));
	/* a proxy no request can go through is not left out */
	g_assert_null(lattice_video_stream_new(uri, NULL, "ftp://127.0.0.1:1"));
	stream = lattice_video_stream_new(uri, headers, NULL);
	g_assert_cmpint(lattice_video_stream_get_size(stream), ==, -1);
	/* the whole stream, read on: two requests, each bounded */
	while ((n = lattice_video_stream_read(stream, offset, buffer, 256 * 1024, NULL, &error)) > 0)
	{
		g_assert_true(memcmp(buffer, rs.data + offset, (gsize)n) == 0);
		offset += n;
	}
	g_assert_no_error(error);
	g_assert_cmpint(n, ==, 0);
	g_assert_cmpint(offset, ==, STREAM_BYTES);
	g_assert_cmpint(lattice_video_stream_get_size(stream), ==, STREAM_BYTES);
	g_assert_cmpuint(rs.ranges->len, ==, 2);
	expect = g_strdup_printf("bytes=0-%d", LATTICE_VIDEO_CHUNK_BYTES - 1);
	g_assert_cmpstr(g_ptr_array_index(rs.ranges, 0), ==, expect);
	g_free(expect);
	expect = g_strdup_printf("bytes=%d-%d", LATTICE_VIDEO_CHUNK_BYTES, STREAM_BYTES - 1);
	g_assert_cmpstr(g_ptr_array_index(rs.ranges, 1), ==, expect);
	g_free(expect);

	/* a jump: a small range from there (a demuxer looking around asks
	 * for a few bytes), 256 KiB */
	n = lattice_video_stream_read(stream, 1000, buffer, 100, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(n, ==, 100);
	g_assert_true(memcmp(buffer, rs.data + 1000, 100) == 0);
	g_assert_cmpstr(g_ptr_array_index(rs.ranges, 2), ==, "bytes=1000-263143");
	/* a step back into what was just read: from memory, no request */
	n = lattice_video_stream_read(stream, 1040, buffer, 60, NULL, &error);
	g_assert_cmpint(n, ==, 60);
	g_assert_true(memcmp(buffer, rs.data + 1040, 60) == 0);
	/* a little ahead in the open range: read up to it, no request */
	n = lattice_video_stream_read(stream, 50000, buffer, 1000, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(n, >, 0);
	g_assert_true(memcmp(buffer, rs.data + 50000, (gsize)n) == 0);
	g_assert_cmpuint(rs.ranges->len, ==, 3);
	/* past the small range: another */
	n = lattice_video_stream_read(stream, 300000, buffer, 100, NULL, &error);
	g_assert_cmpint(n, ==, 100);
	g_assert_true(memcmp(buffer, rs.data + 300000, 100) == 0);
	g_assert_cmpuint(rs.ranges->len, ==, 4);
	g_assert_cmpstr(g_ptr_array_index(rs.ranges, 3), ==, "bytes=300000-562143");
	/* past the end: nothing, no request */
	g_assert_cmpint(lattice_video_stream_read(stream, STREAM_BYTES, buffer, 10, NULL, &error), ==, 0);
	g_assert_cmpuint(rs.ranges->len, ==, 4);

	/* a refusal is an error naming the status */
	refused = lattice_video_stream_new(forbidden, headers, NULL);
	g_assert_cmpint(lattice_video_stream_read(refused, 0, buffer, 10, NULL, &error), ==, -1);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	g_assert_nonnull(strstr(error->message, "403"));

	range_server_stop(&rs);
	g_free(rs.data);
}

/* ── a fragmented MP4's segment index ─────────────────────────────────── */

static void
put32(
	GByteArray *a,
	guint32     v
){
	guint8 b[4] = { (guint8)(v >> 24), (guint8)(v >> 16), (guint8)(v >> 8), (guint8)v };

	g_byte_array_append(a, b, 4);
}

static void
put64(
	GByteArray *a,
	guint64     v
){
	put32(a, (guint32)(v >> 32));
	put32(a, (guint32)v);
}

/* a box: its size and type, then @payload */
static void
put_box(
	GByteArray  *a,
	const gchar *type,
	GByteArray  *payload
){
	put32(a, (guint32)(8 + payload->len));
	g_byte_array_append(a, (const guint8 *)type, 4);
	g_byte_array_append(a, payload->data, payload->len);
}

static void
put_ftyp_moov(
	GByteArray *a
){
	g_autoptr(GByteArray) ftyp = g_byte_array_new();
	g_autoptr(GByteArray) moov = g_byte_array_new();
	guint8 zeros[100] = { 0 };

	g_byte_array_append(ftyp, (const guint8 *)"iso5\0\0\0\0iso6mp41", 16);
	put_box(a, "ftyp", ftyp);
	g_byte_array_append(moov, zeros, sizeof(zeros));
	put_box(a, "moov", moov);
}

/* a sidx: version @v, 1000 units a second, @ept and @first, then one
 * reference per entry of @sizes / @durations (@tree: the first refers to
 * another index), claiming @count entries */
static void
put_sidx(
	GByteArray    *a,
	guint          v,
	guint64        ept,
	guint64        first,
	const guint32 *sizes,
	const guint32 *durations,
	guint          n,
	guint          count,
	gboolean       tree
){
	g_autoptr(GByteArray) b = g_byte_array_new();
	guint i;

	put32(b, (guint32)v << 24);
	put32(b, 1);
	put32(b, 1000);
	if (v == 0)
	{
		put32(b, (guint32)ept);
		put32(b, (guint32)first);
	}
	else
	{
		put64(b, ept);
		put64(b, first);
	}
	put32(b, count);  /* reserved 0, then the count */
	for (i = 0; i < n; i++)
	{
		put32(b, sizes[i] | (tree && i == 0 ? 0x80000000u : 0));
		put32(b, durations[i]);
		put32(b, 0x90000000u);
	}
	put_box(a, "sidx", b);
}

static GBytes *
with_fragments(
	GByteArray *a,
	guint       bytes
){
	guint i;

	for (i = 0; i < bytes; i++)
	{
		guint8 x = (guint8)(i * 13);

		g_byte_array_append(a, &x, 1);
	}
	return g_byte_array_free_to_bytes(g_byte_array_ref(a));
}

static LatticeVideoStream *
index_stream(
	RangeServer *rs,
	const gchar *path
){
	const gchar *headers[] = { "User-Agent: Test-Agent/1", NULL };
	g_autofree gchar *uri = g_strconcat(rs->base, path + 1, NULL);

	return lattice_video_stream_new(uri, headers, NULL);
}

/* YouTube's layout (ftyp, moov, sidx, fragments): the fragments' times
 * and offsets, the header kept, a time's fragment found (both sidx
 * versions); a stream without a usable index (WebM, a plain MP4, an
 * index of indexes, a short one, a bad box) is played without one */
static void
test_stream_index(void)
{
	RangeServer rs = { 0 };
	static const guint32 sizes[] = { 1000, 2000, 1500 };
	static const guint32 durations[] = { 5000, 5000, 4000 };
	static const guint32 sizes1[] = { 500, 700 };
	static const guint32 durations1[] = { 3000, 3000 };
	g_autoptr(GByteArray) v0 = g_byte_array_new();
	g_autoptr(GByteArray) v1 = g_byte_array_new();
	g_autoptr(GByteArray) plain = g_byte_array_new();
	g_autoptr(GByteArray) tree = g_byte_array_new();
	g_autoptr(GByteArray) shortidx = g_byte_array_new();
	g_autoptr(GByteArray) badsize = g_byte_array_new();
	g_autoptr(GByteArray) mdat = g_byte_array_new();
	g_autoptr(GByteArray) ftyp = g_byte_array_new();
	g_autoptr(GBytes) v0_bytes = NULL;
	g_autoptr(GBytes) init = NULL;
	static const guint8 webm[] = { 0x1a, 0x45, 0xdf, 0xa3, 0x9f, 0x42, 0x86, 0x81, 0x01, 0x42, 0xf7, 0x81, 0x01, 0x42 };
	static const struct
	{
		const gchar *path;
		const gchar *why;
	} refused[] = {
		{ "/webm", "not an ISO file" },
		{ "/plain", "media before any index" },
		{ "/tree", "an index of indexes" },
		{ "/short", "fewer entries than it claims" },
		{ "/badsize", "a box smaller than its header" },
	};
	gint64 t = -1;
	guint i;

	/* version 0: 3 fragments of 5, 5 and 4 s after a 200-byte header */
	put_ftyp_moov(v0);
	put_sidx(v0, 0, 0, 0, sizes, durations, 3, 3, FALSE);
	g_assert_cmpuint(v0->len, ==, 200);
	v0_bytes = with_fragments(v0, 4500);
	/* version 1: 64-bit fields, starting at 2 s, the fragments 8 bytes on */
	put_ftyp_moov(v1);
	put_sidx(v1, 1, 2000, 8, sizes1, durations1, 2, 2, FALSE);
	/* refused */
	put_ftyp_moov(plain);
	g_byte_array_append(mdat, (const guint8 *)"data", 4);
	put_box(plain, "mdat", mdat);
	put_ftyp_moov(tree);
	put_sidx(tree, 0, 0, 0, sizes, durations, 3, 3, TRUE);
	put_ftyp_moov(shortidx);
	put_sidx(shortidx, 0, 0, 0, sizes, durations, 1, 50, FALSE);
	g_byte_array_append(ftyp, (const guint8 *)"iso5\0\0\0\0", 8);
	put_box(badsize, "ftyp", ftyp);
	put32(badsize, 4);
	g_byte_array_append(badsize, (const guint8 *)"moov", 4);

	rs.data = g_malloc0(STREAM_BYTES);
	rs.files = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)g_bytes_unref);
	g_hash_table_insert(rs.files, (gpointer)"/v0", g_bytes_ref(v0_bytes));
	g_hash_table_insert(rs.files, (gpointer)"/v1", with_fragments(v1, 1300));
	g_hash_table_insert(rs.files, (gpointer)"/webm", g_bytes_new_static(webm, sizeof(webm)));
	g_hash_table_insert(rs.files, (gpointer)"/plain", with_fragments(plain, 100));
	g_hash_table_insert(rs.files, (gpointer)"/tree", with_fragments(tree, 4500));
	g_hash_table_insert(rs.files, (gpointer)"/short", with_fragments(shortidx, 100));
	g_hash_table_insert(rs.files, (gpointer)"/badsize", with_fragments(badsize, 100));
	range_server_start(&rs);

	{
		g_autoptr(LatticeVideoStream) stream = index_stream(&rs, "/v0");
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 0, NULL), ==, -1);
		g_assert_true(lattice_video_stream_load_index(stream, NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_video_stream_get_n_fragments(stream), ==, 3);
		g_assert_cmpint(lattice_video_stream_get_duration(stream), ==, 14 * G_GINT64_CONSTANT(1000000000));
		init = lattice_video_stream_get_init(stream);
		g_assert_cmpuint(g_bytes_get_size(init), ==, 200);
		g_assert_true(memcmp(g_bytes_get_data(init, NULL), g_bytes_get_data(v0_bytes, NULL), 200) == 0);
		/* the fragment holding a time: its start, in bytes and in time */
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 0, &t), ==, 200);
		g_assert_cmpint(t, ==, 0);
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 4999 * G_GINT64_CONSTANT(1000000), &t), ==, 200);
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 5 * G_GINT64_CONSTANT(1000000000), &t), ==, 1200);
		g_assert_cmpint(t, ==, 5 * G_GINT64_CONSTANT(1000000000));
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 12 * G_GINT64_CONSTANT(1000000000), &t), ==, 3200);
		g_assert_cmpint(t, ==, 10 * G_GINT64_CONSTANT(1000000000));
		/* past the end: the last; before the start: the first */
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 999 * G_GINT64_CONSTANT(1000000000), NULL), ==, 3200);
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, -5, NULL), ==, 200);
		/* loading again keeps it */
		g_assert_true(lattice_video_stream_load_index(stream, NULL, &error));
	}
	{
		g_autoptr(LatticeVideoStream) stream = index_stream(&rs, "/v1");
		g_autoptr(GError) error = NULL;
		gint64 start;

		g_assert_true(lattice_video_stream_load_index(stream, NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_video_stream_get_n_fragments(stream), ==, 2);
		/* the index starts at 2 s; its fragments end at 8 s */
		g_assert_cmpint(lattice_video_stream_get_duration(stream), ==, 8 * G_GINT64_CONSTANT(1000000000));
		start = lattice_video_stream_find_fragment(stream, 0, &t);
		g_assert_cmpint(t, ==, 2 * G_GINT64_CONSTANT(1000000000));
		g_assert_cmpint(start, ==, 24 + 108 + 64 + 8);
		g_assert_cmpint(lattice_video_stream_find_fragment(stream, 6 * G_GINT64_CONSTANT(1000000000), &t), ==,
		                start + 500);
		g_assert_cmpint(t, ==, 5 * G_GINT64_CONSTANT(1000000000));
	}
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autoptr(LatticeVideoStream) stream = index_stream(&rs, refused[i].path);
		g_autoptr(GError) error = NULL;

		if (lattice_video_stream_load_index(stream, NULL, &error))
			g_error("%s was indexed (%s)", refused[i].path, refused[i].why);
		g_assert_no_error(error);
		g_assert_cmpuint(lattice_video_stream_get_n_fragments(stream), ==, 0);
		g_assert_null(lattice_video_stream_get_init(stream));
		g_assert_cmpint(lattice_video_stream_get_duration(stream), ==, -1);
	}
	/* a server that refuses: an error, no index */
	{
		g_autoptr(LatticeVideoStream) stream = index_stream(&rs, "/forbidden");
		g_autoptr(GError) error = NULL;

		g_assert_false(lattice_video_stream_load_index(stream, NULL, &error));
		g_assert_error(error, G_IO_ERROR, G_IO_ERROR_FAILED);
	}
	range_server_stop(&rs);
	g_free(rs.data);
}

/* ── downloading ─────────────────────────────────────────────────────── */

/* the format asked for, the command (no shell, "%" escaped, the URL after
 * "--"), the name offered */
static void
test_download_args(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *f = NULL;
	g_autofree gchar *name = NULL;
	guint n;
	guint i;
	gboolean merge = FALSE;

	f = lattice_video_download_format("720p", TRUE);
	g_assert_cmpstr(f, ==, "bv*[height<=720]+ba/b[height<=720]/bv*+ba/b");
	g_free(f);
	f = lattice_video_download_format("1080p", FALSE);
	g_assert_cmpstr(f, ==, "b[height<=1080]/b");
	g_free(f);
	f = lattice_video_download_format("best", TRUE);
	g_assert_cmpstr(f, ==, "bv*+ba/b");
	g_free(f);
	f = lattice_video_download_format("audio", FALSE);
	g_assert_cmpstr(f, ==, "ba[ext=m4a]/ba/b");
	g_free(f);
	f = lattice_video_download_format(NULL, FALSE);
	g_assert_cmpstr(f, ==, "b");

	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", "yt-dlp --verbose", &error));
	g_assert_true(lattice_config_set_string(config, "media.video.quality", "480p", &error));
	argv = lattice_video_download_argv(config, "https://youtube.com/watch?v=x", "/tmp/100% real.mp4", TRUE, &error);
	g_assert_no_error(error);
	n = g_strv_length(argv);
	g_assert_cmpstr(argv[0], ==, "yt-dlp");
	g_assert_cmpstr(argv[1], ==, "--verbose");
	g_assert_cmpstr(argv[n - 2], ==, "--");
	g_assert_cmpstr(argv[n - 1], ==, "https://youtube.com/watch?v=x");
	g_assert_true(g_strv_contains((const gchar * const *)argv, "--ignore-config"));
	g_assert_true(g_strv_contains((const gchar * const *)argv, "--force-overwrites"));
	g_assert_true(g_strv_contains((const gchar * const *)argv, "bv*[height<=480]+ba/b[height<=480]/bv*+ba/b"));
	/* -o is a template: a "%" of the name is doubled */
	g_assert_true(g_strv_contains((const gchar * const *)argv, "/tmp/100%% real.mp4"));
	for (i = 0; argv[i] != NULL; i++)
		merge |= g_strcmp0(argv[i], "--merge-output-format") == 0;
	g_assert_true(merge);
	g_clear_pointer(&argv, g_strfreev);
	/* without ffmpeg nothing is merged */
	argv = lattice_video_download_argv(config, "https://youtube.com/watch?v=x", "/tmp/a.mp4", FALSE, &error);
	g_assert_false(g_strv_contains((const gchar * const *)argv, "--merge-output-format"));
	g_assert_true(g_strv_contains((const gchar * const *)argv, "b[height<=480]/b"));
	g_clear_pointer(&argv, g_strfreev);
	/* refused: a relative path, a folder, a non-http link */
	g_assert_null(lattice_video_download_argv(config, "https://youtube.com/watch?v=x", "a.mp4", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_video_download_argv(config, "https://youtube.com/watch?v=x", "/tmp/", TRUE, &error));
	g_clear_error(&error);
	g_assert_null(lattice_video_download_argv(config, "file:///etc/passwd", "/tmp/a.mp4", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* the name offered: the site and the id, one safe component */
	name = lattice_video_suggest_filename("https://www.youtube.com/watch?v=aqz-KE-bpKQ&t=10");
	g_assert_cmpstr(name, ==, "youtube-aqz-ke-bpkq.mp4");
	g_free(name);
	name = lattice_video_suggest_filename("https://x.com/SpaceX/status/1732824684683784516");
	g_assert_cmpstr(name, ==, "x-1732824684683784516.mp4");
	g_free(name);
	name = lattice_video_suggest_filename("https://odysee.com/@lbry:3f/../../etc:7");
	g_assert_null(strchr(name, '/'));
	g_assert_true(name[0] != '.');
}

typedef struct
{
	gboolean  done;
	gchar    *path;
	GError   *error;
} Downloaded;

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Downloaded *d = user_data;

	(void)source;
	d->path = lattice_video_download_finish(result, &d->error);
	d->done = TRUE;
}

static void
download(
	LatticeApp  *app,
	const gchar *url,
	const gchar *path,
	Downloaded  *d
){
	gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	memset(d, 0, sizeof(*d));
	lattice_video_download_async(app, url, path, NULL, on_downloaded, d);
	while (!d->done && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(d->done);
}

/* through a fake yt-dlp: the file written, private; its errors; the demo
 * has nothing to download */
static void
test_download(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeConfig) demo_config = lattice_config_new();
	g_autoptr(LatticeApp) demo = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(LATTICE_TEST_FIXTURES, "video", NULL);
	g_autofree gchar *script = g_build_filename(dir, "fake-yt-dlp.sh", NULL);
	g_autofree gchar *quoted_script = g_shell_quote(script);
	g_autofree gchar *quoted_dir = g_shell_quote(dir);
	g_autofree gchar *command = g_strdup_printf("bash %s %s", quoted_script, quoted_dir);
	g_autofree gchar *out_dir = g_dir_make_tmp("lattice-video-XXXXXX", NULL);
	g_autofree gchar *target = g_build_filename(out_dir, "50% of a talk.mp4", NULL);
	g_autofree gchar *contents = NULL;
	Downloaded d;
	GStatBuf st;

	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", command, &error));
	app = lattice_app_new(config);

	download(app, "https://youtube.com/watch?v=abc", target, &d);
	g_assert_no_error(d.error);
	g_assert_cmpstr(d.path, ==, target);
	g_assert_true(g_file_get_contents(target, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "fake video");
	g_assert_cmpint(g_stat(target, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_free(d.path);

	download(app, "https://youtube.com/watch?v=fail", target, &d);
	g_assert_error(d.error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_assert_cmpstr(d.error->message, ==, "[youtube] abc: Video unavailable");
	g_clear_error(&d.error);
	download(app, "https://x.com/someone/status/novideo", target, &d);
	g_assert_error(d.error, LATTICE_ERROR, LATTICE_ERROR_NO_MEDIA);
	g_clear_error(&d.error);

#ifndef G_OS_WIN32
	/* cancelled: yt-dlp is stopped, and has ended when that is said */
	{
		g_autoptr(GCancellable) cancel = g_cancellable_new();
		g_autofree gchar *endless = g_build_filename(out_dir, "endless.mp4", NULL);
		g_autofree gchar *pid_path = NULL;
		g_autofree gchar *pid = NULL;
		gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
		GDir *made;
		const gchar *name;

		memset(&d, 0, sizeof d);
		lattice_video_download_async(app, "https://youtube.com/watch?v=endless", endless, cancel, on_downloaded, &d);
		/* where it writes is lattice's business: the pid is in there */
		while (pid == NULL && !d.done && g_get_monotonic_time() < until)
		{
			g_main_context_iteration(NULL, FALSE);
			g_usleep(1000);
			made = g_dir_open(out_dir, 0, NULL);
			while (pid == NULL && (name = g_dir_read_name(made)) != NULL)
			{
				g_autofree gchar *inner = g_build_filename(out_dir, name, NULL);

				if (g_str_has_suffix(name, ".pid"))
					pid_path = g_strdup(inner);
				else if (g_file_test(inner, G_FILE_TEST_IS_DIR))
				{
					GDir *sub = g_dir_open(inner, 0, NULL);
					const gchar *leaf;

					while (sub != NULL && (leaf = g_dir_read_name(sub)) != NULL)
						if (g_str_has_suffix(leaf, ".pid"))
							pid_path = g_build_filename(inner, leaf, NULL);
					g_clear_pointer(&sub, g_dir_close);
				}
				if (pid_path != NULL && g_file_get_contents(pid_path, &pid, NULL, NULL) && *pid == '\0')
					g_clear_pointer(&pid, g_free);
				if (pid == NULL)
					g_clear_pointer(&pid_path, g_free);
			}
			g_dir_close(made);
		}
		g_assert_nonnull(pid);
		g_cancellable_cancel(cancel);
		while (!d.done && g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, TRUE);
		g_assert_true(d.done);
		g_assert_error(d.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
		g_clear_error(&d.error);
		g_assert_cmpint(kill((pid_t)g_ascii_strtoll(pid, NULL, 10), 0), ==, -1);
		g_assert_cmpint(errno, ==, ESRCH);
		g_remove(pid_path);
	}
#endif

	demo = lattice_app_new(demo_config);
	lattice_app_activate_demo(demo);
	download(demo, "https://youtube.com/watch?v=lattice-demo", target, &d);
	g_assert_error(d.error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&d.error);

	g_remove(target);
	g_rmdir(out_dir);
}

/* ── thumbnails before Play ──────────────────────────────────────────── */

typedef struct
{
	gboolean  done;
	GBytes   *bytes;
	GError   *error;
} Thumb;

static void
on_thumb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Thumb *t = user_data;

	(void)source;
	t->bytes = lattice_video_fetch_thumbnail_finish(result, &t->error);
	t->done = TRUE;
}

/* YouTube's thumbnail from the link alone (every form, never a look-alike
 * or an id outside its alphabet); none for other sites; the demo's are
 * colour bars (a PNG, no network); only https is fetched */
static void
test_thumbnails(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeConfig) demo_config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeApp) demo = lattice_app_new(demo_config);
	static const struct
	{
		const gchar *link;
		const gchar *thumb;
	} cases[] = {
		{ "https://www.youtube.com/watch?v=aqz-KE-bpKQ&t=10", "https://i.ytimg.com/vi/aqz-KE-bpKQ/hq720.jpg" },
		{ "https://youtu.be/dQw4w9WgXcQ?si=x", "https://i.ytimg.com/vi/dQw4w9WgXcQ/hq720.jpg" },
		{ "https://m.youtube.com/shorts/abcdef_123", "https://i.ytimg.com/vi/abcdef_123/hq720.jpg" },
		{ "https://www.youtube.com/embed/abcdef-123/", "https://i.ytimg.com/vi/abcdef-123/hq720.jpg" },
		{ "https://www.youtube.com/watch?v=../../etc", NULL },
		{ "https://www.youtube.com/watch?v=a%2Fb%2Fcdef", NULL },
		{ "https://youtube.com.evil.example/watch?v=aqz-KE-bpKQ", NULL },
		{ "https://www.youtube.com/channel/UCxyz", NULL },
		{ "https://x.com/SpaceX/status/1732824684683784516", NULL },
		{ "not a link", NULL },
	};
	Thumb t = { 0 };
	gint64 until;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *got = lattice_video_link_thumbnail_url(cases[i].link);

		g_assert_cmpstr(got, ==, cases[i].thumb);
	}

	lattice_app_activate_demo(demo);
	lattice_video_fetch_thumbnail_url_async(demo, "https://i.ytimg.com/vi/lattice-demo/hq720.jpg", NULL, on_thumb, &t);
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (!t.done && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_no_error(t.error);
	g_assert_cmpuint(g_bytes_get_size(t.bytes), >, 8);
	g_assert_true(memcmp(g_bytes_get_data(t.bytes, NULL), "\x89PNG", 4) == 0);
	g_clear_pointer(&t.bytes, g_bytes_unref);

	memset(&t, 0, sizeof(t));
	lattice_video_fetch_thumbnail_url_async(app, "http://i.ytimg.com/vi/x/hq720.jpg", NULL, on_thumb, &t);
	until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (!t.done && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_null(t.bytes);
	g_assert_error(t.error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&t.error);
}

/* many lookups at once (a room full of links, for their thumbnails):
 * they wait their turn, LATTICE_VIDEO_RESOLVE_MAX_RUNNING at a time, and
 * every one is answered */
static void
test_resolve_many(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_build_filename(LATTICE_TEST_FIXTURES, "video", NULL);
	g_autofree gchar *script = g_build_filename(dir, "fake-yt-dlp.sh", NULL);
	g_autofree gchar *quoted_script = g_shell_quote(script);
	g_autofree gchar *quoted_dir = g_shell_quote(dir);
	g_autofree gchar *command = g_strdup_printf("bash %s %s", quoted_script, quoted_dir);
	Resolved r[8];
	gint64 until;
	guint i;
	guint done;

	g_assert_true(lattice_config_set_string(config, "media.video.ytdlp", command, &error));
	app = lattice_app_new(config);
	memset(r, 0, sizeof(r));
	for (i = 0; i < G_N_ELEMENTS(r); i++)
	{
		g_autofree gchar *url = g_strdup_printf("https://youtube.com/watch?v=many%u", i);

		lattice_video_resolve_async(app, url, NULL, on_resolved, &r[i]);
	}
	until = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;
	do
	{
		g_main_context_iteration(NULL, TRUE);
		for (i = 0, done = 0; i < G_N_ELEMENTS(r); i++)
			done += r[i].done ? 1 : 0;
	}
	while (done < G_N_ELEMENTS(r) && g_get_monotonic_time() < until);
	g_assert_cmpuint(done, ==, G_N_ELEMENTS(r));
	for (i = 0; i < G_N_ELEMENTS(r); i++)
	{
		g_assert_no_error(r[i].error);
		g_assert_cmpstr(lattice_video_info_get_title(r[i].info), ==, "A talk about GLib");
		g_clear_object(&r[i].info);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/video/links", test_links);
	g_test_add_func("/video/youtube", test_youtube);
	g_test_add_func("/video/other-sites", test_other_sites);
	g_test_add_func("/video/hostile", test_hostile);
	g_test_add_func("/video/long-urls", test_long_urls);
	g_test_add_func("/video/stream-ranges", test_stream_ranges);
	g_test_add_func("/video/stream-index", test_stream_index);
	g_test_add_func("/video/download-args", test_download_args);
	g_test_add_func("/video/download", test_download);
	g_test_add_func("/video/thumbnails", test_thumbnails);
	g_test_add_func("/video/resolve-many", test_resolve_many);
	g_test_add_func("/video/demo", test_demo);
	g_test_add_func("/video/argv", test_argv);
	g_test_add_func("/video/resolve", test_resolve);
	g_test_add_func("/video/players-detect", test_players_detect);
	g_test_add_func("/video/players-argv", test_players_argv);
	g_test_add_func("/video/players-choose", test_players_choose);
	g_test_add_func("/video/players-proxy", test_players_proxy);
	g_test_add_func("/video/start", test_start);
	g_test_add_func("/video/players-start", test_players_start);
	return g_test_run();
}
