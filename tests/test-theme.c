/* test-theme.c - built-in palettes, user themes, colour parsing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>

static gchar *
theme_dir(void)
{
	gchar *dir = g_build_filename(g_get_tmp_dir(), "themes", NULL);

	g_mkdir_with_parents(dir, 0700);
	return dir;
}

/* Built-ins are complete, uniquely named and include the documented set. */
static void
test_builtins_complete(void)
{
	g_autofree gchar *empty = g_build_filename(g_get_tmp_dir(), "no-themes", NULL);
	g_autoptr(GListModel) all = lattice_theme_list(empty);
	const gchar *expected[] = { "system", "light", "dark", "catppuccin-mocha",
	                            "catppuccin-latte", "gruvbox-dark", "nord", NULL };
	guint i;

	/* the built-ins first; the shipped themes (data/themes) follow */
	g_assert_cmpuint(g_list_model_get_n_items(all), >=, g_strv_length((gchar **)expected));
	g_assert_true(g_list_model_get_item_type(all) == LATTICE_TYPE_THEME);
	for (i = 0; i < g_strv_length((gchar **)expected); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(all, i);
		g_auto(GStrv) missing = lattice_theme_get_missing_colors(t);
		g_autofree gchar *nick_prop = NULL;

		g_assert_cmpstr(lattice_theme_get_nick(t), ==, expected[i]);
		if (missing[0] != NULL)
			g_error("theme %s lacks %s", lattice_theme_get_nick(t), missing[0]);
		g_object_get(t, "nick", &nick_prop, NULL);
		g_assert_cmpstr(nick_prop, ==, expected[i]);
	}
	/* "system" keeps colours for the TUI but gives GTK nothing. */
	{
		g_autoptr(LatticeTheme) sys = g_list_model_get_item(all, 0);

		g_assert_cmpstr(lattice_theme_get_css(sys), ==, "");
		g_assert_nonnull(lattice_theme_get_color(sys, "view_bg_color"));
	}
}

/* Hex parsing: #rgb expands, case folds, non-hex values are ignored. */
static void
test_color_parsing(void)
{
	g_autoptr(LatticeTheme) t = lattice_theme_new_from_css("x", "X", LATTICE_THEME_VARIANT_DARK,
		"@define-color a #ABC;\n"
		"@define-color b #10ff20;\n"
		"@define-color c rgb(1,2,3);\n"
		"@define-color d #12;\n"
		"@define-color e #zzzzzz;\n"
		"@define-color b #000001;\n");
	guint8 r;
	guint8 g;
	guint8 bl;

	g_assert_cmpstr(lattice_theme_get_color(t, "a"), ==, "#aabbcc");
	g_assert_cmpstr(lattice_theme_get_color(t, "b"), ==, "#000001"); /* last wins */
	g_assert_null(lattice_theme_get_color(t, "c"));
	g_assert_null(lattice_theme_get_color(t, "d"));
	g_assert_null(lattice_theme_get_color(t, "e"));
	g_assert_true(lattice_theme_get_rgb(t, "a", &r, &g, &bl));
	g_assert_cmpuint(r, ==, 0xaa);
	g_assert_cmpuint(g, ==, 0xbb);
	g_assert_cmpuint(bl, ==, 0xcc);
	g_assert_false(lattice_theme_get_rgb(t, "nope", &r, &g, &bl));
}

/* User themes: header parsed, override a built-in, bad files skipped. */
static void
test_user_themes(void)
{
	g_autofree gchar *dir = theme_dir();
	g_autofree gchar *mine = g_build_filename(dir, "sunset.css", NULL);
	g_autofree gchar *over = g_build_filename(dir, "nord.css", NULL);
	g_autofree gchar *bin = g_build_filename(dir, "broken.css", NULL);
	g_autofree gchar *big = g_build_filename(dir, "huge.css", NULL);
	g_autofree gchar *hidden = g_build_filename(dir, ".hidden.css", NULL);
	g_autofree gchar *huge = g_strnfill(300 * 1024, 'a');
	g_autoptr(GListModel) all = NULL;
	g_autoptr(LatticeTheme) sunset = NULL;
	g_autoptr(LatticeTheme) nord = NULL;
	g_autoptr(LatticeTheme) broken = NULL;
	guint i;

	g_assert_true(g_file_set_contents(mine,
		"/* lattice-theme: label=\"Sunset Glow\" variant=light */\n"
		"@define-color view_bg_color #ffeedd;\n", -1, NULL));
	g_assert_true(g_file_set_contents(over, "@define-color view_bg_color #010203;\n", -1, NULL));
	g_assert_true(g_file_set_contents(bin, "\x00\x01\x02", 3, NULL));
	g_assert_true(g_file_set_contents(big, huge, -1, NULL));
	g_assert_true(g_file_set_contents(hidden, "@define-color x #000;\n", -1, NULL));

	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	all = lattice_theme_list(dir);
	g_test_assert_expected_messages();
	/* 7 built-in (nord replaced) + the shipped ones + sunset */
	{
		g_autofree gchar *none = g_build_filename(g_get_tmp_dir(), "no-themes-here", NULL);
		g_autoptr(GListModel) base = lattice_theme_list(none);

		g_assert_cmpuint(g_list_model_get_n_items(all), ==, g_list_model_get_n_items(base) + 1);
	}
	for (i = 0; i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(all, i);

		g_assert_cmpstr(lattice_theme_get_nick(t), !=, ".hidden");
	}

	/* Every lookup re-scans the directory, so the two bad files warn again. */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	sunset = lattice_theme_lookup("sunset", dir);
	g_test_assert_expected_messages();
	g_assert_nonnull(sunset);
	g_assert_cmpstr(lattice_theme_get_label(sunset), ==, "Sunset Glow");
	g_assert_cmpint(lattice_theme_get_variant(sunset), ==, LATTICE_THEME_VARIANT_LIGHT);
	g_assert_cmpstr(lattice_theme_get_color(sunset, "view_bg_color"), ==, "#ffeedd");

	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	nord = lattice_theme_lookup("nord", dir);
	g_test_assert_expected_messages();
	g_assert_cmpstr(lattice_theme_get_color(nord, "view_bg_color"), ==, "#010203");
	g_assert_cmpstr(lattice_theme_get_label(nord), ==, "nord");

	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme*");
	broken = lattice_theme_lookup("broken", dir);
	g_test_assert_expected_messages();
	g_assert_null(broken);

	g_unlink(mine);
	g_unlink(over);
	g_unlink(bin);
	g_unlink(big);
	g_unlink(hidden);
}

/* The structural CSS only uses named colours (so every palette applies). */
static void
test_structure_css(void)
{
	const gchar *css = lattice_theme_get_structure_css();

	g_assert_nonnull(strstr(css, ".lattice-bubble"));
	g_assert_null(strstr(css, "#"));
	/* ui.code_style: Slack's two colours are names a style.css may set */
	g_assert_nonnull(strstr(css, "@define-color lattice_code_slack_light "));
	g_assert_nonnull(strstr(css, "@define-color lattice_code_slack_dark "));
	/* and the default look's are the theme's */
	g_assert_nonnull(strstr(css, "@define-color lattice_code_inline_fg @accent_color;"));
	g_assert_nonnull(strstr(css, "@define-color lattice_code_block_bg @view_bg_color;"));
}

/* ui.font / ui.monospace_font: rules only for set, plain family names. */
static void
test_font_css(void)
{
	const struct { const gchar *font; const gchar *mono; const gchar *css; } cases[] = {
		{ NULL, NULL, "" },
		{ "", "  ", "" },
		{ "Inter 11", NULL, "window { font-family: \"Inter\"; font-size: 11pt; }\n" },
		{ "Noto Sans 10.5", "", "window { font-family: \"Noto Sans\"; font-size: 10.5pt; }\n" },
		{ "Cantarell", NULL, "window { font-family: \"Cantarell\"; }\n" },
		{ NULL, "JetBrains Mono 10",
		  ".monospace, .lattice-recovery-key, .lattice-code { font-family: \"JetBrains Mono\"; font-size: 10pt; }\n" },
		/* a size alone: the desktop's font, larger */
		{ "14", "9", "window { font-size: 14pt; }\n"
		             ".monospace, .lattice-recovery-key, .lattice-code { font-size: 9pt; }\n" },
		{ "2", NULL, "" },
		/* the last word of a family is no style */
		{ "Arial Black 12", NULL, "window { font-family: \"Arial Black\"; font-size: 12pt; }\n" },
		{ "Source Sans 3", NULL, "window { font-family: \"Source Sans 3\"; }\n" },
		/* hostile values never reach the CSS */
		{ "Evil\"; } * { color: red; /*", NULL, "" },
		{ "x{}", "mono;", "" },
		{ "Inter 999", NULL, "window { font-family: \"Inter 999\"; }\n" },
		{ "\xff\xfe", NULL, "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *css = lattice_theme_get_font_css(cases[i].font, cases[i].mono);

		g_assert_cmpstr(css, ==, cases[i].css);
	}
	/* what Preferences shows is what is applied */
	{
		g_autofree gchar *family = NULL;
		gdouble size = 1.0;

		g_assert_true(lattice_theme_split_font("Segoe UI Semibold 11", &family, &size));
		g_assert_cmpstr(family, ==, "Segoe UI Semibold");
		g_assert_cmpfloat(size, ==, 11.0);
		g_clear_pointer(&family, g_free);
		g_assert_true(lattice_theme_split_font("14", &family, &size));
		g_assert_null(family);
		g_assert_cmpfloat(size, ==, 14.0);
		g_assert_false(lattice_theme_split_font("a;b 12", &family, &size));
		g_assert_null(family);
		g_assert_cmpfloat(size, ==, 0.0);
		g_assert_true(lattice_theme_split_font("Inter", NULL, NULL));
	}
}

/*
 * The web stylesheet: every required colour as a custom property, the
 * variant's color-scheme, system following the browser, a partial user
 * palette completed from the built-in one, hostile fonts never in CSS.
 */
static void
test_web_css(void)
{
	g_autoptr(LatticeTheme) dark = lattice_theme_lookup("dark", NULL);
	g_autoptr(LatticeTheme) light = lattice_theme_lookup("light", NULL);
	g_autoptr(LatticeTheme) system = lattice_theme_lookup("system", NULL);
	g_autoptr(LatticeTheme) partial = NULL;
	g_autofree gchar *dark_css = NULL;
	g_autofree gchar *light_css = NULL;
	g_autofree gchar *system_css = NULL;
	g_autofree gchar *partial_css = NULL;
	g_autofree gchar *hostile = NULL;
	const gchar * const *required = lattice_theme_get_required_colors();
	guint i;

	g_assert_nonnull(dark);
	dark_css = lattice_theme_get_web_css(dark, NULL, NULL);
	for (i = 0; required[i] != NULL; i++)
	{
		g_autofree gchar *name = g_strdup(required[i]);
		g_autofree gchar *needle = NULL;

		g_strdelimit(name, "_", '-');
		needle = g_strdup_printf("--%s: %s;", name, lattice_theme_get_color(dark, required[i]));
		g_assert_nonnull(strstr(dark_css, needle));
	}
	g_assert_nonnull(strstr(dark_css, "color-scheme: dark;"));
	g_assert_null(strstr(dark_css, "font-family"));
	light_css = lattice_theme_get_web_css(light, "Inter 11", "JetBrains Mono 10");
	g_assert_nonnull(strstr(light_css, "color-scheme: light;"));
	g_assert_nonnull(strstr(light_css, "body { font-family: \"Inter\"; font-size: 11pt; }"));
	g_assert_nonnull(strstr(light_css, "code, pre, kbd { font-family: \"JetBrains Mono\"; font-size: 10pt; }"));
	/* the code colours, for the hl-* classes */
	g_assert_nonnull(strstr(light_css, "--code-keyword: #"));
	system_css = lattice_theme_get_web_css(system, NULL, NULL);
	g_assert_nonnull(strstr(system_css, "color-scheme: light dark;"));
	g_assert_nonnull(strstr(system_css, "@media (prefers-color-scheme: dark)"));

	/* a user palette with one colour: the rest from the dark built-in */
	partial = lattice_theme_new_from_css("mine", "Mine", LATTICE_THEME_VARIANT_DARK,
	                                     "@define-color accent_color #123456;\n"
	                                     "@define-color window_bg_color red;\n");
	partial_css = lattice_theme_get_web_css(partial, NULL, NULL);
	g_assert_nonnull(strstr(partial_css, "--accent-color: #123456;"));
	g_assert_nonnull(strstr(partial_css, "--window-bg-color: #242424;"));
	g_assert_null(strstr(partial_css, "red"));

	/* hostile font values never reach the CSS */
	hostile = lattice_theme_get_web_css(dark, "Evil\"; } * { color: red; /*", "x{}");
	g_assert_null(strstr(hostile, "Evil"));
	g_assert_null(strstr(hostile, "x{}"));
	g_assert_null(strstr(hostile, "font-family"));
}

/* Every shipped theme parses and defines the whole palette; they are listed. */
static void
test_shipped(void)
{
	g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "themes", NULL);
	g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
	g_auto(GStrv) dirs = lattice_theme_get_shipped_dirs();
	g_autoptr(GListModel) all = lattice_theme_list(NULL);
	const gchar *name;
	guint shipped = 0;
	guint i;

	g_assert_nonnull(handle);
	g_assert_true(g_strv_length(dirs) >= 1);
	while ((name = g_dir_read_name(handle)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeTheme) theme = NULL;
		const gchar * const *required = lattice_theme_get_required_colors();
		gboolean listed = FALSE;

		if (!g_str_has_suffix(name, ".css"))
			continue;
		theme = lattice_theme_new_from_file(path, &error);
		g_assert_no_error(error);
		g_assert_cmpint(lattice_theme_get_variant(theme), !=, LATTICE_THEME_VARIANT_SYSTEM);
		for (i = 0; required[i] != NULL; i++)
			g_assert_nonnull(lattice_theme_get_color(theme, required[i]));
		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeTheme) t = g_list_model_get_item(all, i);

			listed = listed || g_strcmp0(lattice_theme_get_nick(t), lattice_theme_get_nick(theme)) == 0;
		}
#ifndef G_OS_WIN32
		g_assert_true(listed);
#else
		/* they are beside lattice.exe, not beside a test program */
		(void)listed;
#endif
		shipped++;
	}
	g_assert_cmpuint(shipped, >=, 6);
}

/*
 * Every palette also defines the colours libadwaita uses for a nested
 * ("secondary") sidebar and for an unfocused window, following its own
 * sidebar and header bar: the threads pane is a sidebar inside another
 * split view and showed libadwaita's grey in a themed window.  A theme's
 * own value wins; the system theme gives GTK no CSS at all.
 */
static void
test_derived_colors(void)
{
	static const gchar * const pairs[][2] = {
		{ "secondary_sidebar_bg_color", "sidebar_bg_color" },
		{ "secondary_sidebar_fg_color", "sidebar_fg_color" },
		{ "secondary_sidebar_backdrop_color", "sidebar_bg_color" },
		{ "sidebar_backdrop_color", "sidebar_bg_color" },
		{ "headerbar_backdrop_color", "headerbar_bg_color" },
	};
	g_autofree gchar *dir = g_build_filename(LATTICE_SRCDIR, "data", "themes", NULL);
	g_autoptr(GListModel) all = lattice_theme_list(NULL);
	g_autoptr(LatticeTheme) own = NULL;
	guint i;
	guint j;

	for (i = 0; i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeTheme) theme = g_list_model_get_item(all, i);

		if (lattice_theme_get_variant(theme) == LATTICE_THEME_VARIANT_SYSTEM)
		{
			/* colours for the TUI, but no CSS for GTK: libadwaita's own stay */
			g_assert_null(strstr(lattice_theme_get_css(theme), "secondary_sidebar"));
			continue;
		}
		for (j = 0; j < G_N_ELEMENTS(pairs); j++)
		{
			g_assert_nonnull(lattice_theme_get_color(theme, pairs[j][0]));
			g_assert_cmpstr(lattice_theme_get_color(theme, pairs[j][0]), ==,
			                lattice_theme_get_color(theme, pairs[j][1]));
			/* and GTK sees it */
			g_assert_nonnull(strstr(lattice_theme_get_css(theme), pairs[j][0]));
		}
	}
	/* a shipped theme read from its file, too */
	{
		g_autofree gchar *path = g_build_filename(dir, "dracula.css", NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeTheme) dracula = lattice_theme_new_from_file(path, &error);

		g_assert_no_error(error);
		g_assert_cmpstr(lattice_theme_get_color(dracula, "secondary_sidebar_bg_color"), ==,
		                lattice_theme_get_color(dracula, "sidebar_bg_color"));
	}
	/* a theme's own value is kept */
	own = lattice_theme_new_from_css("own", "Own", LATTICE_THEME_VARIANT_DARK,
	                                 "@define-color sidebar_bg_color #101010;\n"
	                                 "@define-color secondary_sidebar_bg_color #202020;\n");
	g_assert_cmpstr(lattice_theme_get_color(own, "secondary_sidebar_bg_color"), ==, "#202020");
	g_assert_cmpstr(lattice_theme_get_color(own, "sidebar_backdrop_color"), ==, "#101010");
}

/* ── JSON themes ─────────────────────────────────────────────────────── */

static LatticeTheme *
from_json(
	const gchar  *text,
	GError      **error
){
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "a-theme.json", NULL);
	LatticeTheme *theme;

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	theme = lattice_theme_new_from_file(path, error);
	g_unlink(path);
	return theme;
}

/* A good file: name, variant and colours, the palette CSS written by
 * lattice; listed beside the CSS themes, and works for GTK, the terminal
 * and the browser. */
static void
test_json(void)
{
	g_autofree gchar *dir = theme_dir();
	g_autofree gchar *path = g_build_filename(dir, "night.json", NULL);
	g_autofree gchar *css_path = g_build_filename(dir, "night.css", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeTheme) one = NULL;
	g_autoptr(LatticeTheme) night = NULL;
	g_autofree gchar *web = NULL;
	guint8 r;
	guint8 g;
	guint8 b;

	one = from_json("{\"name\": \"  One\\n \\u001b[31mred\\u202e \", \"variant\": \"light\", "
	                "\"colors\": {\"window_bg_color\": \"#ABC\", \"_x1\": \"#010203\"}}", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_theme_get_nick(one), ==, "a-theme");
	/* names are printed and shown: one line, no escapes, no bidi tricks */
	g_assert_cmpstr(lattice_theme_get_label(one), ==, "One  [31mred");
	g_assert_cmpint(lattice_theme_get_variant(one), ==, LATTICE_THEME_VARIANT_LIGHT);
	g_assert_cmpstr(lattice_theme_get_css(one), ==,
	                "@define-color window_bg_color #aabbcc;\n@define-color _x1 #010203;\n");
	g_assert_false(lattice_theme_is_user_theme(one));

	/* in the theme folder, over a CSS theme of the same name; keys lattice
	 * does not know are ignored, and it says so */
	g_assert_true(g_file_set_contents(css_path, "@define-color view_bg_color #111111;\n", -1, NULL));
	g_assert_true(g_file_set_contents(path, "{\"name\": \"Night\", \"variant\": \"dark\", \"author\": [{\"a\": 1}], "
	                                        "\"css\": \"* { opacity: 0; }\", "
	                                        "\"colors\": {\"view_bg_color\": \"#1b1030\"}}", -1, NULL));
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Theme *night.json: ignoring unknown keys: author, css");
	night = lattice_theme_lookup("night", dir);
	g_test_assert_expected_messages();
	g_assert_nonnull(night);
	g_assert_true(lattice_theme_is_user_theme(night));
	g_assert_cmpstr(lattice_theme_get_label(night), ==, "Night");
	g_assert_cmpstr(lattice_theme_get_css(night), ==, "@define-color view_bg_color #1b1030;\n");
	g_assert_true(lattice_theme_get_rgb(night, "view_bg_color", &r, &g, &b));
	g_assert_cmpuint(r, ==, 0x1b);
	g_assert_cmpuint(g, ==, 0x10);
	g_assert_cmpuint(b, ==, 0x30);
	web = lattice_theme_get_web_css(night, NULL, NULL);
	g_assert_nonnull(strstr(web, "--view-bg-color: #1b1030;"));
	g_assert_null(strstr(web, "opacity"));
	g_unlink(path);
	g_unlink(css_path);
}

#define JSON_COLORS(colors) "{\"name\": \"A\", \"variant\": \"dark\", \"colors\": " colors "}"

/* Broken and hostile files are refused whole. */
static void
test_json_bad(void)
{
	static const gchar * const bad[] = {
		/* not JSON, or not an object */
		"",
		"   ",
		"nope",
		"@define-color view_bg_color #102030;",
		"{",
		"{\"name\": \"A\", \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}",
		"{\"name\": \"A\", \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}} trailing",
		"[]",
		"[" JSON_COLORS("{\"a\": \"#fff\"}") "]",
		"\"a\"",
		"null",
		"12",
		/* missing parts and wrong types */
		"{}",
		"{\"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": null, \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": 1, \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": [\"A\"], \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"\", \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \" \\n\\u202e\", \"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"0123456789012345678901234567890123456789012345678901234567890123456789\", "
		"\"variant\": \"dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"A\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"A\", \"variant\": \"system\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"A\", \"variant\": \"Dark\", \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"A\", \"variant\": true, \"colors\": {\"a\": \"#fff\"}}",
		"{\"name\": \"A\", \"variant\": \"dark\"}",
		JSON_COLORS("null"),
		JSON_COLORS("\"#fff\""),
		JSON_COLORS("[\"#fff\"]"),
		JSON_COLORS("{}"),
		/* values that are no hex colour */
		JSON_COLORS("{\"a\": null}"),
		JSON_COLORS("{\"a\": 16777215}"),
		JSON_COLORS("{\"a\": {\"a\": \"#fff\"}}"),
		JSON_COLORS("{\"a\": [\"#fff\"]}"),
		JSON_COLORS("{\"a\": \"\"}"),
		JSON_COLORS("{\"a\": \"#\"}"),
		JSON_COLORS("{\"a\": \"#ff\"}"),
		JSON_COLORS("{\"a\": \"#ffff\"}"),
		JSON_COLORS("{\"a\": \"#fffffff\"}"),
		JSON_COLORS("{\"a\": \"#ggg\"}"),
		JSON_COLORS("{\"a\": \"fff\"}"),
		JSON_COLORS("{\"a\": \"red\"}"),
		JSON_COLORS("{\"a\": \"rgb(1,2,3)\"}"),
		JSON_COLORS("{\"a\": \" #fff\"}"),
		JSON_COLORS("{\"a\": \"#fff \"}"),
		JSON_COLORS("{\"a\": \"#fff;\"}"),
		JSON_COLORS("{\"a\": \"#fff; } * { opacity: 0; \"}"),
		JSON_COLORS("{\"a\": \"#fff\\n@import url(x);\"}"),
		JSON_COLORS("{\"a\": \"url(http://example.org/x)\"}"),
		/* one bad colour among good ones */
		JSON_COLORS("{\"a\": \"#fff\", \"b\": \"#fff\", \"c\": \"red\"}"),
		/* names that are no plain identifier */
		JSON_COLORS("{\"\": \"#fff\"}"),
		JSON_COLORS("{\"1a\": \"#fff\"}"),
		JSON_COLORS("{\"a-b\": \"#fff\"}"),
		JSON_COLORS("{\"a b\": \"#fff\"}"),
		JSON_COLORS("{\"a\\n\": \"#fff\"}"),
		JSON_COLORS("{\"a;\": \"#fff\"}"),
		JSON_COLORS("{\"a/**/\": \"#fff\"}"),
		JSON_COLORS("{\"\\u00e9\": \"#fff\"}"),
		JSON_COLORS("{\"a #000; } * { opacity: 0; } @define-color b\": \"#fff\"}"),
		JSON_COLORS("{\"a123456789012345678901234567890123456789012345678901234567890123456789\": \"#fff\"}"),
	};
	g_autofree gchar *dir = theme_dir();
	g_autofree gchar *path = g_build_filename(dir, "hostile.json", NULL);
	g_autofree gchar *deep = g_strnfill(200 * 1024, '[');
	g_autofree gchar *nested = g_strconcat("{\"x\": ", deep, NULL);
	g_autofree gchar *spaces = g_strnfill(257 * 1024, ' ');
	g_autofree gchar *big = g_strconcat(JSON_COLORS("{\"a\": \"#fff\"}"), spaces, NULL);
	const gchar *files[] = { deep, nested, big };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad) + G_N_ELEMENTS(files); i++)
	{
		const gchar *text = i < G_N_ELEMENTS(bad) ? bad[i] : files[i - G_N_ELEMENTS(bad)];
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeTheme) theme = from_json(text, &error);

		if (theme != NULL)
			g_error("accepted: %.200s", text);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
		/* the message names the file and never carries a line of it */
		g_assert_nonnull(strstr(error->message, "a-theme.json: "));
		g_assert_null(strchr(error->message, '\n'));
	}

	/* in the theme folder: skipped, the warning names the file */
	g_assert_true(g_file_set_contents(path, JSON_COLORS("{\"a\": \"#fff; } * { opacity: 0; \"}"), -1, NULL));
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Skipping theme: *hostile.json: *");
	{
		g_autoptr(GListModel) all = lattice_theme_list(dir);

		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeTheme) t = g_list_model_get_item(all, i);

			g_assert_cmpstr(lattice_theme_get_nick(t), !=, "hostile");
		}
	}
	g_test_assert_expected_messages();
	g_unlink(path);
}

/* A label in a CSS header is cleaned the same way. */
static void
test_css_label(void)
{
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "labels.css", NULL);
	g_autoptr(LatticeTheme) theme = NULL;

	g_assert_true(g_file_set_contents(path, "/* lattice-theme: label=\" A\x1b[2J\xe2\x80\xae B \" variant=light */\n",
	                                  -1, NULL));
	theme = lattice_theme_new_from_file(path, NULL);
	g_assert_cmpstr(lattice_theme_get_label(theme), ==, "A[2J B");
	g_unlink(path);
}

#define GUARD_HEAD "/* lattice-theme: label=\"By Hand\" variant=light */\n@define-color view_bg_color #123;\n"

/*
 * A CSS file put in the theme folder by hand: one that loads other files,
 * or is too broken to tell, keeps its colours and nothing else, so GTK
 * never follows an @import or a url() and never sees an ending its
 * tokenizer loops on.
 */
static void
test_css_guard(void)
{
	static const gchar * const refused[] = {
		"@import \"other.css\";",
		"@IMPORT url(other.css);",
		".a { background-image: url(\"http://example.org/x.png\"); }",
		".a { background-image: \\75rl(x.png); }",
		"@\\69mport \"other.css\";",
		"/* \" */ .a { background-image: url(x.png); } /* \" */",
		"/* never closed",
		".a { content: \"never closed",
		"\x01.a { color: red; }",
		/* GTK's tokenizer reads past the end of these */
		"x{} .a { color: \\61",
		"\\5",
		".a { b: url(x\n",
	};
	static const gchar * const kept[] = {
		".a { margin: 3px; } @keyframes k { from { opacity: 0; } to { opacity: 1; } }",
		".a { content: \"url(x.png) @import \\75\"; }",
		"/* url(x.png) */ @define-color a mix(red, #fff, 0.5);",
	};
	g_autofree gchar *dir = theme_dir();
	g_autofree gchar *path = g_build_filename(dir, "by-hand.css", NULL);
	g_autoptr(LatticeTheme) gone = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autofree gchar *css = g_strconcat(GUARD_HEAD, refused[i], NULL);
		g_autoptr(LatticeTheme) theme = NULL;
		g_autoptr(LatticeTheme) listed = NULL;

		g_assert_true(g_file_set_contents(path, css, -1, NULL));
		theme = lattice_theme_new_from_file(path, NULL);
		g_assert_nonnull(theme);
		/* nothing of the file but its checked colours */
		g_assert_cmpstr(lattice_theme_get_css(theme), ==, "@define-color view_bg_color #112233;\n");
		g_assert_cmpstr(lattice_theme_get_color(theme, "view_bg_color"), ==, "#112233");
		g_assert_cmpstr(lattice_theme_get_label(theme), ==, "By Hand");
		g_assert_cmpint(lattice_theme_get_variant(theme), ==, LATTICE_THEME_VARIANT_LIGHT);
		/* still listed, and the log says why it looks plain */
		g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Theme *by-hand.css: only its colours are used. *");
		listed = lattice_theme_lookup("by-hand", dir);
		g_test_assert_expected_messages();
		g_assert_nonnull(listed);
		g_assert_cmpstr(lattice_theme_get_css(listed), ==, lattice_theme_get_css(theme));
	}
	/* the user's own file may restyle the window, and no question is asked */
	for (i = 0; i < G_N_ELEMENTS(kept); i++)
	{
		g_autofree gchar *css = g_strconcat(GUARD_HEAD, kept[i], NULL);
		g_autoptr(LatticeTheme) theme = NULL;

		g_assert_true(g_file_set_contents(path, css, -1, NULL));
		theme = lattice_theme_lookup("by-hand", dir);
		g_assert_nonnull(theme);
		g_assert_cmpstr(lattice_theme_get_css(theme), ==, css);
	}
	/* no colours: nothing is left of it */
	g_assert_true(g_file_set_contents(path, "@import \"other.css\";\n", -1, NULL));
	gone = lattice_theme_new_from_file(path, &error);
	g_assert_null(gone);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
	g_unlink(path);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/theme/builtins-complete", test_builtins_complete);
	g_test_add_func("/theme/color-parsing", test_color_parsing);
	g_test_add_func("/theme/user-themes", test_user_themes);
	g_test_add_func("/theme/structure-css", test_structure_css);
	g_test_add_func("/theme/font-css", test_font_css);
	g_test_add_func("/theme/web-css", test_web_css);
	g_test_add_func("/theme/shipped", test_shipped);
	g_test_add_func("/theme/derived-colors", test_derived_colors);
	g_test_add_func("/theme/json", test_json);
	g_test_add_func("/theme/json-bad", test_json_bad);
	g_test_add_func("/theme/css-label", test_css_label);
	g_test_add_func("/theme/css-guard", test_css_guard);
	return g_test_run();
}
