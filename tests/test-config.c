/* test-config.c - LatticeConfig: search, validation, comment-preserving writes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs in the sandbox `make tests` provides (private HOME/XDG dirs), so the
 * search-path tests create and remove real files there without touching
 * the developer's configuration.
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static gchar *
write_tmp(
	const gchar *name,
	const gchar *text
){
	gchar *path;

	path = g_build_filename(g_get_tmp_dir(), name, NULL);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	return path;
}

static gchar *
read_all(
	const gchar *path
){
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	return text;
}

/* Built-in defaults: every getter answers, no warnings, user save path. */
static void
test_defaults(void)
{
	g_autoptr(LatticeConfig) c = lattice_config_new();
	g_autofree gchar *backend = lattice_config_get_string(c, "ui.backend");
	g_autofree gchar *user = lattice_config_get_user_path();
	g_auto(GStrv) dirs = lattice_config_get_string_list(c, "plugins.dirs");

	g_assert_cmpstr(backend, ==, "gtk4");
	/* no editor-style keys out of the box: desktop shortcuts only */
	{
		g_autofree gchar *keymap = lattice_config_get_string(c, "ui.keymap");

		g_assert_cmpstr(keymap, ==, "none");
		g_assert_cmpint(lattice_keymap_profile_from_string(keymap), ==, LATTICE_KEYMAP_PROFILE_NONE);
	}
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 0);
	g_assert_true(lattice_config_get_boolean(c, "ui.show_avatars"));
	g_assert_false(lattice_config_get_boolean(c, "notifications.show_content"));
	g_assert_cmpuint(g_strv_length(dirs), ==, 0);
	g_assert_cmpuint(lattice_config_get_warnings(c)->len, ==, 0);
	g_assert_null(lattice_config_get_path(c));
	g_assert_cmpstr(lattice_config_get_save_path(c), ==, user);
	/* Commented-out options are not set, but still answer with defaults. */
	g_assert_false(lattice_config_is_set(c, "matrix.proxy"));
	{
		g_autofree gchar *proxy = lattice_config_get_string(c, "matrix.proxy");

		g_assert_cmpstr(proxy, ==, "");
	}
}

/* ui.gif_autoplay: always by default; nothing plays by itself when motion is off */
static void
test_gif_autoplay_default(void)
{
	g_autoptr(LatticeConfig) c = lattice_config_new();
	g_autofree gchar *mode = lattice_config_get_string(c, "ui.gif_autoplay");

	g_assert_cmpstr(mode, ==, "always");
	g_assert_cmpint(lattice_media_gif_autoplay_effective(c, TRUE), ==, LATTICE_GIF_AUTOPLAY_ALWAYS);
	g_assert_cmpint(lattice_media_gif_autoplay_effective(NULL, TRUE), ==, LATTICE_GIF_AUTOPLAY_ALWAYS);
	g_assert_cmpint(lattice_media_gif_autoplay_effective(NULL, FALSE), ==, LATTICE_GIF_AUTOPLAY_CLICK);
}

/* a wrong value or a wrong type: the default, a warning, never an error */
static void
test_gif_autoplay_invalid(void)
{
	static const gchar *const bad[] = {
		"ui:\n  gif_autoplay: sometimes\n",
		"ui:\n  gif_autoplay: [always, never]\n",
		"ui:\n  gif_autoplay: 1\n",
		"ui:\n  gif_autoplay: \"always never\"\n",
		"ui:\n  gif_autoplay: {play: always}\n",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *path = write_tmp("gif.yaml", bad[i]);
		g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
		g_autofree gchar *mode = NULL;

		g_assert_no_error(error);
		mode = lattice_config_get_string(c, "ui.gif_autoplay");
		g_assert_cmpstr(mode, ==, "always");
		g_assert_cmpuint(lattice_config_get_warnings(c)->len, >=, 1);
	}

	/* empty reads as the default, as for every choice */
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *path = write_tmp("gif.yaml", "ui:\n  gif_autoplay: \"\"\n");
		g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
		g_autofree gchar *mode = NULL;

		g_assert_no_error(error);
		mode = lattice_config_get_string(c, "ui.gif_autoplay");
		g_assert_cmpstr(mode, ==, "always");
	}

	/* writes are validated against the schema */
	{
		g_autoptr(LatticeConfig) c = lattice_config_new();
		g_autoptr(GError) error = NULL;

		g_assert_false(lattice_config_set_string(c, "ui.gif_autoplay", "loud", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	}
}

/* the full table: 4 modes x ui.animations x the desktop's animations */
static void
test_gif_autoplay_effective(void)
{
	static const struct
	{
		const gchar        *mode;
		gboolean            animations;
		gboolean            desktop;
		LatticeGifAutoplay  expect;
	} rows[] = {
		{ "always", TRUE, TRUE, LATTICE_GIF_AUTOPLAY_ALWAYS },
		{ "always", FALSE, TRUE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "always", TRUE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "always", FALSE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "hover", TRUE, TRUE, LATTICE_GIF_AUTOPLAY_HOVER },
		{ "hover", FALSE, TRUE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "hover", TRUE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "hover", FALSE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "click", TRUE, TRUE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "click", FALSE, TRUE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "click", TRUE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "click", FALSE, FALSE, LATTICE_GIF_AUTOPLAY_CLICK },
		{ "never", TRUE, TRUE, LATTICE_GIF_AUTOPLAY_NEVER },
		{ "never", FALSE, TRUE, LATTICE_GIF_AUTOPLAY_NEVER },
		{ "never", TRUE, FALSE, LATTICE_GIF_AUTOPLAY_NEVER },
		{ "never", FALSE, FALSE, LATTICE_GIF_AUTOPLAY_NEVER },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
	{
		g_autoptr(LatticeConfig) c = lattice_config_new();
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_config_set_string(c, "ui.gif_autoplay", rows[i].mode, &error));
		g_assert_no_error(error);
		g_assert_true(lattice_config_set_boolean(c, "ui.animations", rows[i].animations, &error));
		g_assert_no_error(error);
		g_assert_cmpint(lattice_media_gif_autoplay_effective(c, rows[i].desktop), ==, rows[i].expect);
	}
}

/* Security-relevant defaults are the strict ones. */
static void
test_secure_defaults(void)
{
	g_autoptr(LatticeConfig) c = lattice_config_new();
	g_autofree gchar *share = lattice_config_get_string(c, "security.share_keys_with");
	g_autofree gchar *fwd = lattice_config_get_string(c, "security.accept_forwarded_keys");

	g_assert_cmpstr(share, ==, "verified");
	g_assert_cmpstr(fwd, ==, "own_verified");
	g_assert_false(lattice_config_get_boolean(c, "security.url_previews"));
	g_assert_false(lattice_config_get_boolean(c, "matrix.allow_insecure_loopback"));
	g_assert_true(lattice_config_get_boolean(c, "media.strip_metadata"));
	g_assert_false(lattice_config_get_boolean(c, "calls.allow_unencrypted"));
	g_assert_false(lattice_config_get_boolean(c, "calls.default_camera_on"));
	g_assert_true(lattice_config_needs_confirmation(c, "calls.allow_unencrypted", "true"));
	/* macOS: strangers' animations stay still in encrypted rooms */
	g_assert_true(lattice_config_get_boolean(c, "media.macos.animate_unencrypted"));
	g_assert_false(lattice_config_get_boolean(c, "media.macos.animate_encrypted"));
	g_assert_true(lattice_config_needs_confirmation(c, "media.macos.animate_encrypted", "true"));
	g_assert_false(lattice_config_needs_confirmation(c, "media.macos.animate_encrypted", "false"));
	g_assert_false(lattice_config_get_boolean(c, "security.verify_unencrypted"));
	g_assert_true(lattice_config_needs_confirmation(c, "security.verify_unencrypted", "true"));
	g_assert_false(lattice_config_needs_confirmation(c, "security.verify_unencrypted", "false"));
	/* who may verify without encryption: nobody; one more asks, one less does not */
	{
		g_auto(GStrv) nobody = lattice_config_get_string_list(c, "security.verify_unencrypted_users");

		g_assert_true(nobody == NULL || nobody[0] == NULL);
		g_assert_true(lattice_config_needs_confirmation(c, "security.verify_unencrypted_users", "@a:b.org"));
		g_assert_false(lattice_config_needs_confirmation(c, "security.verify_unencrypted_users", ""));
	}
	/* the tray puts an unread count (encrypted rooms too) on the session bus */
	g_assert_false(lattice_config_get_boolean(c, "ui.tray"));
	g_assert_true(lattice_config_needs_confirmation(c, "ui.tray", "true"));
	g_assert_false(lattice_config_needs_confirmation(c, "ui.tray", "false"));
	g_assert_false(lattice_config_needs_confirmation(c, "calls.allow_unencrypted", "false"));
	{
		/* a list of what was agreed to: more needs an answer, less does not */
		const gchar *agreed[] = { "unencrypted:claude", "unencrypted:openai", NULL };

		g_assert_true(lattice_config_needs_confirmation(c, "ai.confirmed", "unencrypted:claude"));
		g_assert_true(lattice_config_set_string_list(c, "ai.confirmed", agreed, NULL));
		g_assert_false(lattice_config_needs_confirmation(c, "ai.confirmed", "unencrypted:openai"));
		g_assert_false(lattice_config_needs_confirmation(c, "ai.confirmed", ""));
		g_assert_true(lattice_config_needs_confirmation(c, "ai.confirmed", "unencrypted:openai\nencrypted:claude"));
		g_assert_true(lattice_config_set_string_list(c, "ai.confirmed", agreed + 2, NULL));
	}
	/* the web frontend stays on loopback unless the user confirms otherwise */
	{
		g_autofree gchar *listen = lattice_config_get_string(c, "web.listen");
		const LatticeConfigOption *opt = lattice_config_schema_lookup("web.listen");

		g_assert_cmpstr(listen, ==, "127.0.0.1");
		g_assert_true(lattice_net_address_is_loopback(listen));
		g_assert_nonnull(opt);
		g_assert_true((opt->flags & LATTICE_CONFIG_FLAG_SECURITY) != 0);
		g_assert_true(lattice_config_needs_confirmation(c, "web.listen", "0.0.0.0"));
		g_assert_false(lattice_config_needs_confirmation(c, "web.listen", "127.0.0.1"));
	}
}

/* lrg.*: what the libregnum frontend starts with, and what it refuses */
static void
test_lrg_options(void)
{
	static const gchar *const levels[] = { "off", "subtle", "balanced", "full" };
	g_autoptr(LatticeConfig) c = lattice_config_new();
	g_autofree gchar *scene = lattice_config_get_string(c, "lrg.scene");
	g_autofree gchar *effects = lattice_config_get_string(c, "lrg.effects");
	guint i;

	g_assert_cmpstr(scene, ==, LATTICE_SCENE_DEFAULT);
	g_assert_cmpstr(effects, ==, "balanced");
	g_assert_true(lattice_config_get_boolean(c, "lrg.particles"));
	g_assert_true(lattice_config_get_boolean(c, "lrg.glass"));
	g_assert_true(lattice_config_get_boolean(c, "lrg.bloom"));
	g_assert_cmpint(lattice_config_get_int(c, "lrg.background_fps"), ==, 30);
	for (i = 0; i < G_N_ELEMENTS(levels); i++)
		g_assert_true(lattice_config_set_string(c, "lrg.effects", levels[i], NULL));
	g_assert_false(lattice_config_set_string(c, "lrg.effects", "ridiculous", NULL));
	g_assert_false(lattice_config_set_int(c, "lrg.background_fps", 0, NULL));
	g_assert_false(lattice_config_set_int(c, "lrg.background_fps", 241, NULL));
	g_assert_true(lattice_config_set_string(c, "ui.backend", "libregnum", NULL));
	g_assert_true(lattice_config_set_string(c, "ui.backend", "lrg", NULL));
}

/* Invalid values warn and fall back; unknown keys warn but are kept. */
static void
test_invalid_values_fall_back(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = write_tmp("bad.yaml",
		"ui:\n"
		"  backend: qt\n"
		"  chat_width: 99999\n"
		"  compact: maybe\n"
		"  show_avatars: TRUE\n"
		"  theme: [not, a, scalar]\n"
		"  frobnicate: 1\n"
		"futuristic:\n"
		"  setting: yes\n");
	g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
	g_autofree gchar *backend = NULL;
	g_autofree gchar *theme = NULL;
	g_autofree gchar *out = NULL;

	g_assert_no_error(error);
	backend = lattice_config_get_string(c, "ui.backend");
	theme = lattice_config_get_string(c, "ui.theme");
	g_assert_cmpstr(backend, ==, "gtk4");
	/* no editor-style keys out of the box: desktop shortcuts only */
	{
		g_autofree gchar *keymap = lattice_config_get_string(c, "ui.keymap");

		g_assert_cmpstr(keymap, ==, "none");
		g_assert_cmpint(lattice_keymap_profile_from_string(keymap), ==, LATTICE_KEYMAP_PROFILE_NONE);
	}
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 0);
	g_assert_false(lattice_config_get_boolean(c, "ui.compact"));
	g_assert_true(lattice_config_get_boolean(c, "ui.show_avatars")); /* case-insensitive */
	g_assert_cmpstr(theme, ==, "system");
	/* qt, 99999, maybe, the sequence, ui.frobnicate, futuristic(.setting) */
	g_assert_cmpuint(lattice_config_get_warnings(c)->len, >=, 6);

	out = lattice_config_to_string(c, &error);
	g_assert_nonnull(strstr(out, "futuristic"));
	g_assert_nonnull(strstr(out, "frobnicate"));
	g_unlink(path);
}

/* Syntax errors, non-mapping roots and NUL bytes are hard errors. */
static void
test_malformed_files(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *p1 = write_tmp("syntax.yaml", "ui: [unclosed\n");
	g_autofree gchar *p2 = write_tmp("list.yaml", "- a\n- b\n");
	g_autofree gchar *p3 = g_build_filename(g_get_tmp_dir(), "null-byte.yaml", NULL);
	g_autofree gchar *p4 = write_tmp("empty.yaml", "");
	LatticeConfig *c;

	g_assert_null(lattice_config_new_from_file(p1, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);

	g_assert_null(lattice_config_new_from_file(p2, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);

	g_assert_true(g_file_set_contents(p3, "ui:\n  theme: a\0b\n", 15, NULL));
	g_assert_null(lattice_config_new_from_file(p3, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);

	/* An empty file means "all defaults". */
	c = lattice_config_new_from_file(p4, &error);
	g_assert_no_error(error);
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 0);
	g_object_unref(c);

	g_assert_null(lattice_config_new_from_file("/nonexistent/lattice.yaml", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_unlink(p1);
	g_unlink(p2);
	g_unlink(p3);
	g_unlink(p4);
}

/* Search order: $LATTICE_CONFIG, user, XDG_CONFIG_DIRS, built-in. */
static void
test_search_order(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *user = lattice_config_get_user_path();
	g_autofree gchar *user_dir = g_path_get_dirname(user);
	g_autofree gchar *env_path = write_tmp("env.yaml", "ui:\n  chat_width: 500\n");
	const gchar * const *sysdirs = g_get_system_config_dirs();
	g_autofree gchar *sys_dir = g_build_filename(sysdirs[0], "lattice", NULL);
	g_autofree gchar *sys_path = g_build_filename(sys_dir, "config.yaml", NULL);
	LatticeConfig *c;

#ifdef G_OS_WIN32
	g_test_skip("there is no system config on Windows: any user can write to the folders it would be in");
	return;
#endif
	/* Nothing anywhere: built-in. */
	g_assert_null(lattice_config_find_path());

	/* System config is read, but saves go to the user path. */
	g_assert_cmpint(g_mkdir_with_parents(sys_dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(sys_path, "ui:\n  chat_width: 400\n", -1, NULL));
	c = lattice_config_load(NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 400);
	g_assert_cmpstr(lattice_config_get_save_path(c), ==, user);
	g_object_unref(c);

	/* User config beats the system one. */
	g_assert_cmpint(g_mkdir_with_parents(user_dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(user, "ui:\n  chat_width: 600\n", -1, NULL));
	c = lattice_config_load(NULL, &error);
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 600);
	g_object_unref(c);

	/* $LATTICE_CONFIG beats both. */
	g_setenv("LATTICE_CONFIG", env_path, TRUE);
	c = lattice_config_load(NULL, &error);
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 500);
	g_object_unref(c);

	/* An explicit path beats everything; a missing one is an error. */
	g_assert_null(lattice_config_load("/nonexistent.yaml", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);

	/* A missing $LATTICE_CONFIG is an error too, never a silent fallback. */
	g_setenv("LATTICE_CONFIG", "/nonexistent-env.yaml", TRUE);
	g_assert_null(lattice_config_load(NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_unsetenv("LATTICE_CONFIG");

	g_unlink(user);
	g_unlink(sys_path);
	g_unlink(env_path);
}

/*
 * The core promise: changing a value from the UI keeps the user's own
 * comments (leading and trailing), blank lines and unknown keys.
 */
static void
test_set_preserves_comments(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = write_tmp("comments.yaml",
		"# my lattice setup\n"
		"\n"
		"ui:\n"
		"  # I like it wide\n"
		"  chat_width: 900  # was 760\n"
		"  # my favourite\n"
		"  theme: nord\n"
		"  my_own_note: keep me\n");
	g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
	g_autofree gchar *text = NULL;

	g_assert_no_error(error);
	g_assert_true(lattice_config_set_int(c, "ui.chat_width", 1000, &error));
	g_assert_true(lattice_config_set_string(c, "ui.theme", "gruvbox-dark", &error));
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);

	text = read_all(path);
	g_assert_nonnull(strstr(text, "# my lattice setup"));
	g_assert_nonnull(strstr(text, "# I like it wide"));
	g_assert_nonnull(strstr(text, "# was 760"));
	g_assert_nonnull(strstr(text, "# my favourite"));
	g_assert_nonnull(strstr(text, "chat_width: 1000"));
	g_assert_nonnull(strstr(text, "gruvbox-dark"));
	g_assert_nonnull(strstr(text, "my_own_note: keep me"));
	g_assert_null(strstr(text, "900"));

	/* And it re-reads to the new values. */
	{
		g_autoptr(LatticeConfig) again = lattice_config_new_from_file(path, &error);

		g_assert_cmpint(lattice_config_get_int(again, "ui.chat_width"), ==, 1000);
	}
	g_unlink(path);
}

/*
 * A comment block that stands alone (a blank line after it) stays: every
 * line of the documented default configuration, the options it only shows
 * included, is still there after a setting was saved.
 */
static void
test_save_keeps_comment_blocks(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *whole = g_strconcat("# standing alone\n\n", lattice_config_get_default_yaml(), NULL);
	g_autofree gchar *path = write_tmp("blocks.yaml", whole);
	g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) before = g_strsplit(whole, "\n", -1);
	g_auto(GStrv) after = NULL;
	guint comments = 0;
	guint at = 0;
	guint i;

	g_assert_no_error(error);
	g_assert_true(lattice_config_set_string(c, "ui.theme", "nord", &error));
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);
	text = read_all(path);
	after = g_strsplit(text, "\n", -1);
	/* the same comments in the same order */
	for (i = 0; before[i] != NULL; i++)
	{
		const gchar *line = g_strchug(before[i]);

		if (*line != '#')
			continue;
		comments++;
		while (after[at] != NULL && strcmp(g_strchug(after[at]), line) != 0)
			at++;
		if (after[at] == NULL)
			g_error("lost: %s", line);
		at++;
	}
	g_assert_cmpuint(comments, >, 100);
	g_unlink(path);
}

/* A new key (and section) gets the schema documentation as a comment. */
static void
test_new_key_gets_doc(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = write_tmp("sparse.yaml", "ui:\n  theme: dark\n");
	g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
	g_autofree gchar *text = NULL;
	const gchar *dirs[] = { "/a", "~/b", NULL };
	g_auto(GStrv) back = NULL;

	g_assert_true(lattice_config_set_boolean(c, "security.url_previews", TRUE, &error));
	g_assert_true(lattice_config_set_string_list(c, "plugins.dirs", dirs, &error));
	text = lattice_config_to_string(c, &error);
	g_assert_nonnull(strstr(text, "Fetch link previews"));
	g_assert_nonnull(strstr(text, "url_previews: true"));
	back = lattice_config_get_string_list(c, "plugins.dirs");
	g_assert_cmpuint(g_strv_length(back), ==, 2);
	g_assert_cmpstr(back[1], ==, "~/b");
	g_unlink(path);
}

/* Setters validate: unknown key, wrong type, range, enum. */
static void
test_setter_validation(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) c = lattice_config_new();

	g_assert_false(lattice_config_set_int(c, "ui.chat_width", 99999, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lattice_config_set_string(c, "ui.backend", "qt", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lattice_config_set_boolean(c, "ui.chat_width", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lattice_config_set_string(c, "no.such.key", "x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	g_assert_false(lattice_config_set_string(c, "ui", "x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	g_clear_error(&error);
	/* Values unchanged after refused writes. */
	g_assert_cmpint(lattice_config_get_int(c, "ui.chat_width"), ==, 0);
	/* Enum alias "gtk" is accepted. */
	g_assert_true(lattice_config_set_string(c, "ui.backend", "gtk", &error));
}

typedef struct
{
	guint  count;
	gchar *last;
} ChangedSpy;

static void
on_changed(
	LatticeConfig *c,
	const gchar   *key,
	gpointer       user_data
){
	ChangedSpy *spy = user_data;

	(void)c;
	spy->count++;
	g_free(spy->last);
	spy->last = g_strdup(key);
}

/* ::changed fires once per successful set, detailed by key; not on refusal. */
static void
test_changed_signal(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) c = lattice_config_new();
	ChangedSpy all = { 0, NULL };
	ChangedSpy theme = { 0, NULL };

	g_signal_connect(c, "changed", G_CALLBACK(on_changed), &all);
	g_signal_connect(c, "changed::ui.theme", G_CALLBACK(on_changed), &theme);
	lattice_config_set_int(c, "ui.chat_width", 800, &error);
	lattice_config_set_string(c, "ui.theme", "nord", &error);
	lattice_config_set_int(c, "ui.chat_width", 99999, NULL);
	g_assert_cmpuint(all.count, ==, 2);
	g_assert_cmpuint(theme.count, ==, 1);
	g_assert_cmpstr(theme.last, ==, "ui.theme");
	g_free(all.last);
	g_free(theme.last);
}

/* Saving refuses to clobber a file edited on disk since it was loaded. */
static void
test_save_conflict(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = write_tmp("conflict.yaml", "ui:\n  theme: dark\n");
	g_autoptr(LatticeConfig) c = lattice_config_new_from_file(path, &error);
	g_autofree gchar *text = NULL;

	lattice_config_set_string(c, "ui.theme", "light", &error);
	g_assert_true(g_file_set_contents(path, "ui:\n  theme: nord  # hand edit\n", -1, NULL));
	g_assert_false(lattice_config_save(c, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	text = read_all(path);
	g_assert_nonnull(strstr(text, "hand edit"));
	g_unlink(path);
}

/* Saves are 0600 and create a 0700 directory; consecutive saves work. */
static void
test_save_permissions(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) c = lattice_config_new();
	g_autofree gchar *dir = g_build_filename(g_get_tmp_dir(), "perm", "nested", NULL);
	g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *text = NULL;
	GStatBuf st;

	lattice_config_set_save_path(c, path);
	g_assert_true(lattice_config_set_boolean(c, "ui.compact", TRUE, &error));
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_assert_cmpstr(lattice_config_get_path(c), ==, path);

	/* Saving from built-in defaults writes the whole commented template. */
	text = read_all(path);
	g_assert_nonnull(strstr(text, "# lattice configuration"));
	g_assert_nonnull(strstr(text, "compact: true"));

	/* A second save (no external edit) is not a conflict. */
	g_assert_true(lattice_config_set_boolean(c, "ui.compact", FALSE, &error));
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);
	g_unlink(path);
}

/*
 * A configuration linked into a dotfiles repository (Stow): the link stays
 * and the repository's file is written, also when it is only missing.  A
 * link into a place that is not the user's own is refused and nothing is
 * replaced.
 */
static void
test_save_through_link(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) c = NULL;
	g_autofree gchar *top = g_build_filename(g_get_tmp_dir(), "linked", NULL);
	g_autofree gchar *repo = g_build_filename(top, "dotfiles", NULL);
	g_autofree gchar *home = g_build_filename(top, "home", NULL);
	g_autofree gchar *alias = g_build_filename(top, "alias", NULL);
	g_autofree gchar *file = g_build_filename(repo, "config.yaml", NULL);
	g_autofree gchar *link = g_build_filename(alias, "config.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *target = NULL;
	GStatBuf st;

#ifdef G_OS_WIN32
	g_test_skip("a config file that is a link is replaced by a file there");
	return;
#endif
	g_assert_cmpint(g_mkdir_with_parents(repo, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(home, 0700), ==, 0);
	/* reached through a directory that is a link itself, as /home may be */
	g_assert_cmpint(symlink("home", alias), ==, 0);
	g_assert_true(g_file_set_contents(file, "ui:\n  theme: dark  # mine\n", -1, NULL));
	g_assert_cmpint(symlink("../dotfiles/config.yaml", link), ==, 0);
	c = lattice_config_new_from_file(link, &error);
	g_assert_no_error(error);
	g_assert_true(lattice_config_set_string(c, "ui.theme", "nord", &error));
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);
	target = g_file_read_link(link, &error);
	g_assert_cmpstr(target, ==, "../dotfiles/config.yaml");
	g_assert_cmpint(g_lstat(file, &st), ==, 0);
	g_assert_true(S_ISREG(st.st_mode));
	text = read_all(file);
	g_assert_nonnull(strstr(text, "nord"));
	g_assert_nonnull(strstr(text, "# mine"));

	/* only the file is missing: it is made where the link says */
	g_unlink(file);
	g_assert_true(lattice_config_save(c, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
	g_assert_cmpint(g_lstat(file, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	/* the repository is gone: refused, and no directory is made for it */
	g_unlink(file);
	g_assert_cmpint(g_rmdir(repo), ==, 0);
	g_assert_false(lattice_config_save(c, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);
	g_assert_false(g_file_test(repo, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));

	/* a circle */
	g_unlink(link);
	g_assert_cmpint(symlink("config.yaml", link), ==, 0);
	g_assert_false(lattice_config_save(c, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);

	/* a directory anybody may write to */
	g_assert_cmpint(g_mkdir(repo, 0700), ==, 0);
	g_assert_cmpint(g_chmod(repo, 0777), ==, 0);
	g_unlink(link);
	g_assert_cmpint(symlink(file, link), ==, 0);
	g_assert_false(lattice_config_save(c, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_nonnull(strstr(error->message, file));
	g_clear_error(&error);
	g_assert_false(g_file_test(file, G_FILE_TEST_EXISTS));

	/* one that is not the user's (the tests never run as root, but a
	 * container may) */
	if (geteuid() != 0)
	{
		g_unlink(link);
		g_assert_cmpint(symlink("/etc/lattice-test-config.yaml", link), ==, 0);
		g_assert_false(lattice_config_save(c, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
		g_clear_error(&error);
		g_assert_true(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
	}

	/* something else than a file */
	g_assert_cmpint(g_chmod(repo, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(file, 0700), ==, 0);
	g_unlink(link);
	g_assert_cmpint(symlink(file, link), ==, 0);
	g_assert_false(lattice_config_save(c, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);

	g_rmdir(file);
	g_rmdir(repo);
	g_unlink(link);
	g_unlink(alias);
	g_rmdir(home);
	g_rmdir(top);
}

/* Loosening a SECURITY-flagged option needs confirmation; tightening does not. */
static void
test_needs_confirmation(void)
{
	g_autoptr(LatticeConfig) c = lattice_config_new();

	g_assert_true(lattice_config_needs_confirmation(c, "notifications.show_content", "true"));
	g_assert_false(lattice_config_needs_confirmation(c, "notifications.show_content", "false"));
	g_assert_true(lattice_config_needs_confirmation(c, "security.share_keys_with", "all"));
	g_assert_false(lattice_config_needs_confirmation(c, "security.share_keys_with", "verified"));
	g_assert_true(lattice_config_needs_confirmation(c, "media.strip_metadata", "FALSE"));
	g_assert_true(lattice_config_needs_confirmation(c, "security.url_previews", NULL));
	/* Ordinary options never ask. */
	g_assert_false(lattice_config_needs_confirmation(c, "ui.compact", "true"));
	g_assert_false(lattice_config_needs_confirmation(c, "no.such.key", "x"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/config/defaults", test_defaults);
	g_test_add_func("/config/secure-defaults", test_secure_defaults);
	g_test_add_func("/config/gif-autoplay-default", test_gif_autoplay_default);
	g_test_add_func("/config/gif-autoplay-invalid", test_gif_autoplay_invalid);
	g_test_add_func("/config/gif-autoplay-effective", test_gif_autoplay_effective);
	g_test_add_func("/config/lrg-options", test_lrg_options);
	g_test_add_func("/config/invalid-values-fall-back", test_invalid_values_fall_back);
	g_test_add_func("/config/malformed-files", test_malformed_files);
	g_test_add_func("/config/search-order", test_search_order);
	g_test_add_func("/config/set-preserves-comments", test_set_preserves_comments);
	g_test_add_func("/config/save-keeps-comment-blocks", test_save_keeps_comment_blocks);
	g_test_add_func("/config/save-through-link", test_save_through_link);
	g_test_add_func("/config/new-key-gets-doc", test_new_key_gets_doc);
	g_test_add_func("/config/setter-validation", test_setter_validation);
	g_test_add_func("/config/changed-signal", test_changed_signal);
	g_test_add_func("/config/save-conflict", test_save_conflict);
	g_test_add_func("/config/save-permissions", test_save_permissions);
	g_test_add_func("/config/needs-confirmation", test_needs_confirmation);
	return g_test_run();
}
