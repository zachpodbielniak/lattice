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
		g_assert_true(listed);
		shipped++;
	}
	g_assert_cmpuint(shipped, >=, 4);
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
	return g_test_run();
}
