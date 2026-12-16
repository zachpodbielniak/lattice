/* test-theme-import.c - importing a theme file and removing one again
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GOOD_JSON "{\"name\": \"Sunset Glow\", \"variant\": \"light\", " \
                  "\"colors\": {\"view_bg_color\": \"#FFEEDD\", \"accent_color\": \"#c40\"}}"
#define COLOR     "@define-color view_bg_color #102030;\n"

/* An app with its own config and a theme folder that does not exist yet. */
typedef struct
{
	gchar         *root;
	gchar         *themes;
	gchar         *config_path;
	LatticeConfig *config;
	LatticeApp    *app;
	GAsyncResult  *result;
} Fixture;

static void
setup(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->root = g_dir_make_tmp("theme-import-XXXXXX", NULL);
	g_assert_nonnull(f->root);
	f->themes = g_build_filename(f->root, "config", "themes", NULL);
	f->config_path = g_build_filename(f->root, "config.yaml", NULL);
	f->config = lattice_config_new();
	lattice_config_set_save_path(f->config, f->config_path);
	f->app = lattice_app_new(f->config);
	lattice_app_set_theme_dir(f->app, f->themes);
}

static void
teardown(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	lattice_io_flush();
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->config_path);
	g_free(f->themes);
	g_free(f->root);
}

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	((Fixture *)user_data)->result = g_object_ref(result);
}

static void
wait_done(
	Fixture *f
){
	while (f->result == NULL)
		g_main_context_iteration(NULL, TRUE);
}

static gchar *
import_path(
	Fixture                  *f,
	const gchar              *path,
	LatticeThemeImportFlags   flags,
	GError                  **error
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	gchar *nick;

	lattice_app_import_theme_async(f->app, file, flags, NULL, on_done, f);
	wait_done(f);
	nick = lattice_app_import_theme_finish(f->app, f->result, error);
	g_clear_object(&f->result);
	return nick;
}

/* Writes @text to a file called @name outside the theme folder and imports it. */
static gchar *
import(
	Fixture                  *f,
	const gchar              *name,
	const gchar              *text,
	LatticeThemeImportFlags   flags,
	GError                  **error
){
	g_autofree gchar *path = g_build_filename(f->root, name, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	return import_path(f, path, flags, error);
}

static gboolean
remove_theme(
	Fixture      *f,
	const gchar  *nick,
	GError      **error
){
	gboolean ok;

	lattice_app_remove_theme_async(f->app, nick, NULL, on_done, f);
	wait_done(f);
	ok = lattice_app_remove_theme_finish(f->app, f->result, error);
	g_clear_object(&f->result);
	return ok;
}

static LatticeTheme *
listed(
	Fixture     *f,
	const gchar *nick
){
	g_autoptr(GListModel) all = lattice_app_list_themes(f->app);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(all, i);

		if (g_strcmp0(lattice_theme_get_nick(t), nick) == 0)
			return g_steal_pointer(&t);
	}
	return NULL;
}

/* How many files the theme folder holds (0 when there is no folder). */
static guint
stored(
	Fixture *f
){
	g_autoptr(GDir) dir = g_dir_open(f->themes, 0, NULL);
	guint n = 0;

	while (dir != NULL && g_dir_read_name(dir) != NULL)
		n++;
	return n;
}

static gboolean
has_file(
	Fixture     *f,
	const gchar *name
){
	g_autofree gchar *path = g_build_filename(f->themes, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/* Puts a file in the theme folder by hand and has the app read it. */
static void
put_by_hand(
	Fixture     *f,
	const gchar *name,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(f->themes, name, NULL);

	g_assert_cmpint(g_mkdir_with_parents(f->themes, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	lattice_app_set_theme_dir(f->app, f->themes);
}

/* A good file: stored under its own name, listed and active at once, saved. */
static void
test_good(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeTheme) theme = NULL;
	g_autoptr(LatticeTheme) css = NULL;
	g_autofree gchar *nick = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *saved = NULL;
	GStatBuf st;

	(void)data;
	nick = import(f, "Some Download (3).JSON", GOOD_JSON, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(nick, ==, "sunset-glow");
	theme = listed(f, "sunset-glow");
	g_assert_nonnull(theme);
	g_assert_true(lattice_app_get_theme(f->app) == theme);
	g_assert_true(lattice_theme_is_user_theme(theme));
	g_assert_cmpstr(lattice_theme_get_label(theme), ==, "Sunset Glow");
	g_assert_cmpint(lattice_theme_get_variant(theme), ==, LATTICE_THEME_VARIANT_LIGHT);
	g_assert_cmpstr(lattice_theme_get_color(theme, "view_bg_color"), ==, "#ffeedd");
	g_assert_cmpstr(lattice_theme_get_color(theme, "accent_color"), ==, "#cc4400");

	/* the file, as it was chosen, for the user only */
	path = g_build_filename(f->themes, "sunset-glow.json", NULL);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, GOOD_JSON);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(f->themes, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
	lattice_io_flush();
	g_assert_true(g_file_get_contents(f->config_path, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "theme: sunset-glow"));

	/* CSS without a header is named after its file */
	second = import(f, "Deep Sea.css", "/* url(x) and @import are only words here */\n" COLOR,
	                LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(second, ==, "deep-sea");
	css = listed(f, "deep-sea");
	g_assert_true(lattice_app_get_theme(f->app) == css);
	g_assert_cmpuint(stored(f), ==, 2);
}

/* Bad files: the error says so, nothing is stored, nothing is switched. */
static void
test_bad(
	Fixture       *f,
	gconstpointer  data
){
	const struct { const gchar *name; const gchar *text; } cases[] = {
		{ "a.json", "{\"name\": \"A\", \"variant\": \"dark\"" },
		{ "a.json", "{\"name\": \"A\", \"variant\": \"dark\", \"colors\": {\"x\": \"red\"}}" },
		{ "a.json", "{\"name\": \"A\", \"variant\": \"dark\", \"colors\": {\"x y\": \"#fff\"}}" },
		{ "a.json", COLOR },
		{ "a.css", GOOD_JSON },
		{ "a.css", "" },
		{ "a.css", ".window { color: red; }" },
		{ "a.txt", COLOR },
		{ "css", COLOR },
		{ "a.css.gz", COLOR },
		{ "a.css", "\xff\xfe" COLOR },
	};
	g_autofree gchar *big = g_strnfill(257 * 1024, ' ');
	g_autofree gchar *fifo = g_build_filename(f->root, "pipe.css", NULL);
	g_autofree gchar *missing = g_build_filename(f->root, "missing.css", NULL);
	g_autofree gchar *dir = g_build_filename(f->root, "folder.css", NULL);
	g_autofree gchar *nul = g_build_filename(f->root, "nul.css", NULL);
	const struct { const gchar *path; gint code; } files[] = {
		{ fifo, LATTICE_ERROR_THEME },
		{ dir, LATTICE_ERROR_THEME },
		{ nul, LATTICE_ERROR_THEME },
		{ missing, LATTICE_ERROR_IO },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;

		/* agreeing to everything does not make a bad file good */
		g_assert_null(import(f, cases[i].name, cases[i].text,
		                     LATTICE_THEME_IMPORT_ALLOW_STYLES | LATTICE_THEME_IMPORT_REPLACE, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
	}
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(import(f, "big.css", big, LATTICE_THEME_IMPORT_NONE, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
		g_assert_nonnull(strstr(error->message, "256 KiB"));
	}
	/* a pipe would never answer, a folder is no file */
	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(nul, COLOR "\0" COLOR, sizeof (COLOR "\0" COLOR) - 1, NULL));
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(import_path(f, files[i].path, LATTICE_THEME_IMPORT_NONE, &error));
		g_assert_error(error, LATTICE_ERROR, files[i].code);
	}
	g_assert_false(g_file_test(f->themes, G_FILE_TEST_EXISTS));
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(f->app)), ==, "system");
}

/* CSS that could load a file is refused, however it is written. */
static void
test_css_loads_files(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar * const refused[] = {
		"@import \"other.css\";",
		"@import url(other.css);",
		"@IMPORT 'other.css';",
		"@import/**/\"other.css\";",
		"\n\t@Import\n\"other.css\";",
		".a { @import \"other.css\"; }",
		".a { background-image: url(x.png); }",
		".a { background-image: url(\"http://example.org/x.png\"); }",
		".a { background-image: URL( 'x.png' ); }",
		".a { background-image: uRl(x.png); }",
		".a { background-image: cross-fade(50% url(x.png), url(y.png)); }",
		".a { -gtk-icon-source: -gtk-recolor(url(x.svg)); }",
		".a { --x: url(x.png); }",
		"@define-color x url(x.png);",
		"@define-color x mix(red, url(x.png), 0.5);",
		/* words that run into it */
		"<!--url(x.png)",
		"-->url(x.png)",
		".a { background-image: 1url(x.png); }",
		/* escapes: \75 is u, \69 is i */
		".a { background-image: \\75rl(x.png); }",
		".a { background-image: \\000075rl(x.png); }",
		".a { background-image: \\75 rl(x.png); }",
		".a { background-image: \\75\r\nrl(x.png); }",
		".a { background-image: u\\72l(x.png); }",
		".a { background-image: ur\\l(x.png); }",
		".a { background-image: ur\\6c(x.png); }",
		"@\\69mport \"other.css\";",
		"@impor\\74 \"other.css\";",
		"\\@import \"other.css\";",
		/* a comment or a string that only looks open, or closed */
		".a { content: \"/*\"; background-image: url(x.png); } /* */",
		".a { content: '/*'; background-image: url(x.png); } .b { content: '*/'; }",
		"/* \" */ .a { background-image: url(x.png); } /* \" */",
		"/* ' */ @import \"other.css\"; /* ' */",
		"/*/ */ @import \"other.css\";",
		"/**/@import \"other.css\";/**/",
		"/* /* */ @import \"other.css\"; /* */",
		".a { content: \"\\\"\"; background-image: url(x.png); }",
		".a { content: \"\\\\\"; background-image: url(x.png); } .b { content: \"\"; }",
		".a { content: \"'\"; background-image: url(x.png); } .b { content: \"'\"; }",
		/* where a comment or a string ends is in doubt */
		"/* never closed @import \"other.css\";",
		".a { content: \"never closed; background-image: url(x.png); }",
		".a { content: \"a line\n\"; background-image: url(x.png); } .b { content: \"\"; }",
		".a { content: \"a line\\\n\"; }",
		".a { content: \"\\\"; }",
		".a { content: \"a\fb\"; }",
		"\f.a { color: red; }",
		"\x01.a { color: red; }",
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autofree gchar *css = g_strconcat(COLOR, refused[i], NULL);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *nick = NULL;

		/* never, whatever the user agrees to */
		nick = import(f, "theme.css", css, LATTICE_THEME_IMPORT_ALLOW_STYLES | LATTICE_THEME_IMPORT_REPLACE, &error);
		if (nick != NULL)
			g_error("accepted: %s", refused[i]);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
	}
	g_assert_cmpuint(stored(f), ==, 0);
}

/* CSS with anything but plain colours is stored only after the user agreed. */
static void
test_css_styles(
	Fixture       *f,
	gconstpointer  data
){
	static const gchar * const more[] = {
		".a { color: red; }",
		"window { opacity: 0; }",
		":root { --accent-bg-color: #ff0000; }",
		"@media (prefers-color-scheme: dark) { }",
		"@keyframes x { to { opacity: 0; } }",
		"/* url(x) @import */ .a { color: red; }",
		".a { content: \"url(x) @import /* \"; }",
		".a { content: 'it\\'s'; }",
		/* almost a colour */
		"@define-color a-b #ffffff;",
		"@define-color 1a #ffffff;",
		"@define-color a;",
		"@define-color a ;",
		"@define-color a #ffffff",
		"@DEFINE-COLOR a #ffffff;",
		"@define-colors a #ffffff;",
		"@define-color/**/a #ffffff;",
		"@define-color a/**/#ffffff;",
		"@define-color a #ffffff/**/;",
		"@define-color a \"#ffffff\";",
		"@define-color a { color: red; };",
		"@define-color a rgb(1, 2, 3;",
		"@define-color a rgb(1, 2, 3));",
		"@define-color a (1);",
		"@define-color a rgb (1, 2, 3);",
		"@define-color a calc(1 + 2);",
		"@define-color a RGB(1, 2, 3);",
		"@define-color a #fff; } .b { color: red;",
		"#ffffff;",
		";",
		"}",
		"x",
		"<!-- -->",
		"\xc3\xa9",
	};
	g_autoptr(GError) last = NULL;
	g_autofree gchar *nick = NULL;
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(more); i++)
	{
		g_autofree gchar *css = g_strconcat(COLOR, more[i], NULL);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *made = NULL;

		made = import(f, "theme.css", css, LATTICE_THEME_IMPORT_REPLACE, &error);
		if (made != NULL)
			g_error("taken for colours only: %s", more[i]);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_assert_nonnull(strstr(error->message, "change or hide any part of the window"));
		g_assert_cmpuint(stored(f), ==, 0);
	}
	nick = import(f, "theme.css", COLOR ".a { color: red; }", LATTICE_THEME_IMPORT_ALLOW_STYLES, &last);
	g_assert_no_error(last);
	g_assert_cmpstr(nick, ==, "theme");
	g_assert_nonnull(strstr(lattice_theme_get_css(lattice_app_get_theme(f->app)), ".a { color: red; }"));
}

/* CSS that is only colours needs no question, in any of their spellings. */
static void
test_css_colors_only(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *nick = NULL;

	(void)data;
	nick = import(f, "x.css",
	              "/* lattice-theme: label=\"Plain\" variant=light */\n/* it's \"quoted\" { } */\n" COLOR
	              "@define-color _a #FFF;@define-color b2 rgba(0, 0, 0, 0.5);\r\n"
	              "\t@define-color  c\n  alpha(@b2, .5) ;\n"
	              "@define-color d mix(shade(@a, 1.2), rgb(10% 20% 30% / 0.5), 0.25);\n"
	              "@define-color e @d;\n@define-color f color-mix(in oklab, red 20%, oklch(0.5 0.1 -20));\n/**/",
	              LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(nick, ==, "plain");
	g_assert_cmpint(lattice_theme_get_variant(lattice_app_get_theme(f->app)), ==, LATTICE_THEME_VARIANT_LIGHT);
}

/*
 * The themes lattice ships pass the checks themselves: the palettes are
 * colours only, the Christmas ones also decorate.  They are stored beside
 * the shipped ones, never in their place.
 */
static void
test_shipped(
	Fixture       *f,
	gconstpointer  data
){
	const struct { const gchar *nick; gboolean styles; } cases[] = {
		{ "dracula", FALSE }, { "solarized-dark", FALSE }, { "solarized-light", FALSE }, { "tokyo-night", FALSE },
		{ "christmas-dark", TRUE }, { "christmas-light", TRUE },
	};
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *name = g_strconcat(cases[i].nick, ".css", NULL);
		g_autofree gchar *path = g_build_filename(LATTICE_SRCDIR, "data", "themes", name, NULL);
		g_autofree gchar *expected = g_strconcat(cases[i].nick, "-imported", NULL);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *nick = import_path(f, path, LATTICE_THEME_IMPORT_NONE, &error);
		g_autoptr(LatticeTheme) original = NULL;

		if (cases[i].styles)
		{
			g_assert_null(nick);
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
			g_clear_error(&error);
			nick = import_path(f, path, LATTICE_THEME_IMPORT_ALLOW_STYLES, &error);
		}
		g_assert_no_error(error);
		g_assert_cmpstr(nick, ==, expected);
		original = listed(f, cases[i].nick);
		g_assert_nonnull(original);
		g_assert_false(lattice_theme_is_user_theme(original));
	}
}

/* The file's name comes from the theme's, stays in the folder and is never
 * that of a theme lattice comes with. */
static void
test_names(
	Fixture       *f,
	gconstpointer  data
){
	const struct { const gchar *name; const gchar *nick; } cases[] = {
		{ "../../evil", "evil" },
		{ "/etc/passwd", "etc-passwd" },
		{ "..", NULL },
		{ ".hidden", "hidden" },
		{ "a  --  b", "a-b" },
		{ "\xc3\x89t\xc3\xa9 2", "ete-2" },
		{ "System", "system-imported" },
		{ "Nord", "nord-imported" },
		{ "Dracula", "dracula-imported" },
		{ "!!!", NULL },
		{ "\xe9\x9b\xaa", NULL },        /* snow */
		{ "\xe5\xa4\x9c", NULL },        /* night */
		{ "\xe9\x9b\xaa 2", NULL },
		{ "what?", "what" },
	};
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint i;

	(void)data;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *json = g_strdup_printf("{\"name\": \"%s\", \"variant\": \"dark\", "
		                                         "\"colors\": {\"a\": \"#123\"}}", cases[i].name);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *nick = import(f, "names.json", json, LATTICE_THEME_IMPORT_NONE, &error);
		g_autofree gchar *file = NULL;
		const gchar *p;

		g_assert_no_error(error);
		if (cases[i].nick != NULL)
			g_assert_cmpstr(nick, ==, cases[i].nick);
		for (p = nick; *p != '\0'; p++)
			g_assert_true(g_ascii_islower(*p) || g_ascii_isdigit(*p) || (*p == '-' && p > nick));
		file = g_strconcat(nick, ".json", NULL);
		g_assert_true(has_file(f, file));
		g_assert_true(g_hash_table_add(seen, g_steal_pointer(&nick)));
		g_assert_cmpuint(stored(f), ==, i + 1);
	}
}

/* A name the user has already is asked about; a replaced theme is gone,
 * whatever its file was called. */
static void
test_replace(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;

	(void)data;
	first = import(f, "a.css", "/* lattice-theme: label=\"Sunset Glow\" */\n" COLOR, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first, ==, "sunset-glow");

	second = import(f, "b.json", GOOD_JSON, LATTICE_THEME_IMPORT_ALLOW_STYLES, &error);
	g_assert_null(second);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_assert_nonnull(strstr(error->message, "\"Sunset Glow\""));
	g_clear_error(&error);
	g_assert_true(has_file(f, "sunset-glow.css"));
	g_assert_false(has_file(f, "sunset-glow.json"));
	g_assert_cmpstr(lattice_theme_get_color(lattice_app_get_theme(f->app), "view_bg_color"), ==, "#102030");

	/* the active theme is replaced: its new colours apply at once */
	second = import(f, "b.json", GOOD_JSON, LATTICE_THEME_IMPORT_REPLACE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(second, ==, "sunset-glow");
	g_assert_false(has_file(f, "sunset-glow.css"));
	g_assert_cmpuint(stored(f), ==, 1);
	g_assert_cmpstr(lattice_theme_get_color(lattice_app_get_theme(f->app), "view_bg_color"), ==, "#ffeedd");

	/* a file put there by hand has the name inside it */
	g_assert_true(remove_theme(f, "sunset-glow", &error));
	put_by_hand(f, "mine.css", "/* lattice-theme: label=\"Sunset glow\" */\n" COLOR);
	third = import(f, "b.json", GOOD_JSON, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_null(third);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	third = import(f, "b.json", GOOD_JSON, LATTICE_THEME_IMPORT_REPLACE, &error);
	g_assert_no_error(error);
	g_assert_false(has_file(f, "mine.css"));
	g_assert_true(has_file(f, "sunset-glow.json"));
	/* the stored file itself, chosen again */
	{
		g_autofree gchar *path = g_build_filename(f->themes, "sunset-glow.json", NULL);
		g_autofree gchar *again = import_path(f, path, LATTICE_THEME_IMPORT_REPLACE, &error);

		g_assert_no_error(error);
		g_assert_cmpstr(again, ==, "sunset-glow");
		g_assert_true(has_file(f, "sunset-glow.json"));
		g_assert_cmpuint(stored(f), ==, 1);
	}
}

/* A theme named like a shipped one goes to "<nick>-imported": the user's own
 * override of the shipped theme (its file named the same) is another theme,
 * never asked about and never replaced. */
static void
test_replace_keeps_override(
	Fixture       *f,
	gconstpointer  data
){
	const gchar *json = "{\"name\": \"Dracula\", \"variant\": \"dark\", \"colors\": {\"a\": \"#123\"}}";
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	(void)data;
	put_by_hand(f, "dracula.css", "/* lattice-theme: label=\"Dracula\" */\n" COLOR);
	first = import(f, "d.json", json, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first, ==, "dracula-imported");
	g_assert_true(has_file(f, "dracula.css"));

	/* the imported one itself is asked about, and only it is replaced */
	second = import(f, "d.json", json, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_null(second);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	second = import(f, "d.json", json, LATTICE_THEME_IMPORT_REPLACE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(second, ==, "dracula-imported");
	g_assert_true(has_file(f, "dracula.css"));
	g_assert_true(has_file(f, "dracula-imported.json"));
	g_assert_cmpuint(stored(f), ==, 2);
}

/* Only the user's own themes can be removed; the active one leaves "system". */
static void
test_remove(
	Fixture       *f,
	gconstpointer  data
){
	const struct { const gchar *nick; gint code; } refused[] = {
		{ "system", LATTICE_ERROR_DENIED },
		{ "nord", LATTICE_ERROR_DENIED },
		{ "dracula", LATTICE_ERROR_DENIED },
		{ "no-such-theme", LATTICE_ERROR_NOT_FOUND },
		{ "", LATTICE_ERROR_INVALID },
		{ ".", LATTICE_ERROR_INVALID },
		{ "../outside", LATTICE_ERROR_INVALID },
		{ "/outside", LATTICE_ERROR_INVALID },
	};
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeTheme) gone = NULL;
	g_autofree gchar *outside = g_build_filename(f->root, "config", "outside.css", NULL);
	g_autofree gchar *nick = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *saved = NULL;
	guint i;

	(void)data;
	nick = import(f, "a.json", GOOD_JSON, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_true(g_file_set_contents(outside, COLOR, -1, NULL));
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autoptr(GError) why = NULL;

		g_assert_false(remove_theme(f, refused[i].nick, &why));
		g_assert_error(why, LATTICE_ERROR, refused[i].code);
	}
	g_assert_true(g_file_test(outside, G_FILE_TEST_EXISTS));
	g_assert_cmpuint(stored(f), ==, 1);

	/* not the active one: the active one stays */
	other = import(f, "other.css", COLOR, LATTICE_THEME_IMPORT_NONE, &error);
	g_assert_no_error(error);
	g_assert_true(remove_theme(f, "sunset-glow", &error));
	g_assert_no_error(error);
	gone = listed(f, "sunset-glow");
	g_assert_null(gone);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(f->app)), ==, "other");

	/* the active one */
	g_assert_true(remove_theme(f, "other", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(stored(f), ==, 0);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(f->app)), ==, "system");
	lattice_io_flush();
	g_assert_true(g_file_get_contents(f->config_path, &saved, NULL, NULL));
	g_assert_nonnull(strstr(saved, "theme: system"));
}

/* A file that stands in for a built-in theme: removing it brings the
 * built-in back, and a link is removed without what it points to. */
static void
test_remove_by_hand(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeTheme) mine = NULL;
	g_autoptr(LatticeTheme) nord = NULL;
	g_autofree gchar *target = g_build_filename(f->root, "target.css", NULL);
	g_autofree gchar *link = g_build_filename(f->themes, "linked.css", NULL);

	(void)data;
	put_by_hand(f, "nord.css", COLOR);
	mine = listed(f, "nord");
	g_assert_true(lattice_theme_is_user_theme(mine));
	g_assert_true(lattice_app_set_theme(f->app, "nord", &error));
	g_assert_true(remove_theme(f, "nord", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(f->app)), ==, "system");
	nord = listed(f, "nord");
	g_assert_false(lattice_theme_is_user_theme(nord));
	g_assert_cmpstr(lattice_theme_get_color(nord, "window_bg_color"), ==, "#2e3440");

	g_assert_true(g_file_set_contents(target, COLOR, -1, NULL));
	g_assert_cmpint(symlink(target, link), ==, 0);
	lattice_app_set_theme_dir(f->app, f->themes);
	g_assert_true(remove_theme(f, "linked", &error));
	g_assert_no_error(error);
	g_assert_false(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
	g_assert_true(g_file_test(target, G_FILE_TEST_EXISTS));
}

/* A cancelled import stores nothing. */
static void
test_cancelled(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autofree gchar *path = g_build_filename(f->root, "a.json", NULL);
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_true(g_file_set_contents(path, GOOD_JSON, -1, NULL));
	g_cancellable_cancel(cancellable);
	lattice_app_import_theme_async(f->app, file, LATTICE_THEME_IMPORT_NONE, cancellable, on_done, f);
	wait_done(f);
	g_assert_null(lattice_app_import_theme_finish(f->app, f->result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_object(&f->result);
	g_assert_cmpuint(stored(f), ==, 0);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
#define ADD(path, func) g_test_add(path, Fixture, NULL, setup, func, teardown)
	ADD("/theme-import/good", test_good);
	ADD("/theme-import/bad", test_bad);
	ADD("/theme-import/css-loads-files", test_css_loads_files);
	ADD("/theme-import/css-styles", test_css_styles);
	ADD("/theme-import/css-colors-only", test_css_colors_only);
	ADD("/theme-import/shipped", test_shipped);
	ADD("/theme-import/names", test_names);
	ADD("/theme-import/replace", test_replace);
	ADD("/theme-import/replace-keeps-override", test_replace_keeps_override);
	ADD("/theme-import/remove", test_remove);
	ADD("/theme-import/remove-by-hand", test_remove_by_hand);
	ADD("/theme-import/cancelled", test_cancelled);
#undef ADD
	return g_test_run();
}
