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

/* the commands: mpv with "--", a Flatpak with --user / --system and file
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
	g_assert_cmpuint(g_strv_length(argv), ==, 3);
	g_assert_cmpstr(argv[0], ==, mpv);
	g_assert_cmpstr(argv[1], ==, "--");
	g_assert_cmpstr(argv[2], ==, "https://youtube.com/watch?v=a");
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
	g_test_add_func("/video/demo", test_demo);
	g_test_add_func("/video/argv", test_argv);
	g_test_add_func("/video/resolve", test_resolve);
	g_test_add_func("/video/players-detect", test_players_detect);
	g_test_add_func("/video/players-argv", test_players_argv);
	g_test_add_func("/video/players-choose", test_players_choose);
	return g_test_run();
}
