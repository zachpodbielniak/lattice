/* test-scene.c - the libregnum frontend's scene files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeScene without libregnum: the shipped scenes, inheritance, and
 * everything a file may get wrong.  A scene is a file somebody may have
 * copied from anywhere, so the bad cases matter as much as the good ones.
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/* ── helpers ──────────────────────────────────────────────────────────── */

static gchar *
scene_dir_new(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("lattice-scenes-XXXXXX", &error);

	g_assert_no_error(error);
	return dir;
}

static void
put(
	const gchar *dir,
	const gchar *name,
	const gchar *text,
	gssize       length
){
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, text, length, &error);
	g_assert_no_error(error);
}

static LatticeScene *
find_exact(
	GListModel  *scenes,
	const gchar *nick
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(scenes); i++)
	{
		g_autoptr(LatticeScene) s = g_list_model_get_item(scenes, i);

		if (g_strcmp0(lattice_scene_get_nick(s), nick) == 0)
			return g_steal_pointer(&s);
	}
	return NULL;
}

/* One scene from text, on top of the default scene. */
static LatticeScene *
from_text(
	const gchar *yaml
){
	g_autofree gchar *none = scene_dir_new();
	g_autoptr(GListModel) shipped = lattice_scene_list(none);
	g_autoptr(LatticeScene) base = lattice_scene_find(shipped, LATTICE_SCENE_DEFAULT);
	g_autoptr(GError) error = NULL;
	LatticeScene *s = lattice_scene_new_from_yaml("test", yaml, -1, base, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(s);
	return s;
}

static void
assert_warning(
	LatticeScene *scene,
	const gchar  *part
){
	g_auto(GStrv) warnings = lattice_scene_get_warnings(scene);
	guint i;

	for (i = 0; warnings[i] != NULL; i++)
		if (strstr(warnings[i], part) != NULL)
			return;
	g_test_message("no warning mentions \"%s\"", part);
	g_test_fail();
}

static guint
n_warnings(
	LatticeScene *scene
){
	g_auto(GStrv) warnings = lattice_scene_get_warnings(scene);

	return g_strv_length(warnings);
}

/* ── the shipped scenes ───────────────────────────────────────────────── */

static void
test_shipped(void)
{
	static const gchar *nicks[] = { "deep-space", "holographic", "aurora", "underwater" };
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = lattice_scene_list(dir);
	guint i;
	guint k;

	g_assert_cmpuint(g_list_model_get_n_items(scenes), ==, G_N_ELEMENTS(nicks));
	for (i = 0; i < G_N_ELEMENTS(nicks); i++)
	{
		g_autoptr(LatticeScene) s = g_list_model_get_item(scenes, i);

		g_assert_cmpstr(lattice_scene_get_nick(s), ==, nicks[i]);
		g_assert_cmpstr(lattice_scene_get_label(s), !=, nicks[i]);
		g_assert_false(lattice_scene_is_user_scene(s));
		g_assert_cmpuint(n_warnings(s), ==, 0);
		g_assert_nonnull(lattice_scene_get_builtin_yaml(nicks[i]));
		/* every key has a value, whoever reads it */
		for (k = 0; k < lattice_scene_get_n_keys(); k++)
		{
			const gchar *key = lattice_scene_get_key(k, NULL, NULL, NULL, NULL, NULL);

			if (lattice_scene_get_text(s, key) == NULL)
				g_error("%s: nothing sets %s", nicks[i], key);
		}
	}
	g_assert_null(lattice_scene_get_builtin_yaml("nope"));
	g_assert_null(lattice_scene_get_builtin_yaml(NULL));
	g_rmdir(dir);
}

/* The key table is complete and usable: it is documentation too. */
static void
test_keys(void)
{
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;

	for (i = 0; i < lattice_scene_get_n_keys(); i++)
	{
		LatticeSceneKeyType type;
		gdouble min;
		gdouble max;
		const gchar *choices;
		const gchar *text;
		const gchar *key = lattice_scene_get_key(i, &type, &min, &max, &choices, &text);

		g_assert_true(g_hash_table_add(seen, (gpointer)key));
		g_assert_nonnull(strchr(key, '.'));
		g_assert_cmpuint(strlen(text), >, 5);
		if (type == LATTICE_SCENE_KEY_NUMBER)
			g_assert_cmpfloat(min, <, max);
		if (type == LATTICE_SCENE_KEY_CHOICE || type == LATTICE_SCENE_KEY_EFFECT)
			g_assert_nonnull(choices);
	}
}

/* docs/frontends/lrg/scenes.org has every key as the program checks it */
static void
test_documented(void)
{
	g_autofree gchar *path = g_build_filename(LATTICE_SRCDIR, "docs", "frontends", "lrg", "scenes.org", NULL);
	g_autofree gchar *page = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeScene) scene = lattice_scene_new_from_yaml(LATTICE_SCENE_DEFAULT,
	                                                            lattice_scene_get_builtin_yaml(LATTICE_SCENE_DEFAULT), -1,
	                                                            NULL, NULL, &error);
	guint missing = 0;
	guint i;

	g_assert_no_error(error);
	g_assert_true(g_file_get_contents(path, &page, NULL, &error));
	g_assert_no_error(error);
	for (i = 0; i < lattice_scene_get_n_keys(); i++)
	{
		static const gchar *const types[] = { "number", "choice", "color", "effect" };
		LatticeSceneKeyType type;
		gdouble min;
		gdouble max;
		const gchar *choices;
		const gchar *description;
		const gchar *name = lattice_scene_get_key(i, &type, &min, &max, &choices, &description);
		g_auto(GStrv) words = g_strsplit(choices != NULL ? choices : "", "|", -1);
		g_autofree gchar *list = g_strjoinv(", ", words);
		g_autofree gchar *allowed = type == LATTICE_SCENE_KEY_NUMBER ? g_strdup_printf("%g to %g", min, max)
		                            : type == LATTICE_SCENE_KEY_COLOR ? g_strdup("a colour")
		                            : type == LATTICE_SCENE_KEY_EFFECT ? g_strconcat(list, ", or a =.glsl= file", NULL)
		                            : g_strdup(list);
		g_autofree gchar *row = g_strdup_printf("| =%s= | %s | %s | =%s= | %s |\n", name, types[type], allowed,
		                                        lattice_scene_get_text(scene, name), description);

		if (strstr(page, row) == NULL)
		{
			g_printerr("docs/frontends/lrg/scenes.org lacks: %s", row);
			missing++;
		}
	}
	g_assert_cmpuint(missing, ==, 0);
}

static void
test_find(void)
{
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = lattice_scene_list(dir);
	g_autoptr(LatticeScene) known = lattice_scene_find(scenes, "aurora");
	g_autoptr(LatticeScene) unknown = lattice_scene_find(scenes, "no-such-scene");
	g_autoptr(LatticeScene) none = lattice_scene_find(scenes, NULL);

	g_assert_cmpstr(lattice_scene_get_nick(known), ==, "aurora");
	g_assert_cmpstr(lattice_scene_get_nick(unknown), ==, LATTICE_SCENE_DEFAULT);
	g_assert_cmpstr(lattice_scene_get_nick(none), ==, LATTICE_SCENE_DEFAULT);
	g_rmdir(dir);
}

/* ── inheritance and the user's folder ────────────────────────────────── */

static void
test_extends(void)
{
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = NULL;
	g_autoptr(LatticeScene) mine = NULL;
	g_autoptr(LatticeScene) child = NULL;
	g_autoptr(LatticeScene) plain = NULL;
	g_autoptr(LatticeScene) aurora = NULL;

	/* the child is read before the scene it extends */
	put(dir, "a-child.yaml", "extends: mine\npanel:\n  blur: 7\n", -1);
	put(dir, "mine.yaml", "name: Mine\nextends: aurora\npanel:\n  radius: 5\nbackground:\n  color2: \"#ff5fa2\"\n", -1);
	put(dir, "plain.yaml", "motion:\n  response: 0\n", -1);
	put(dir, "ignored.txt", "not a scene", -1);
	put(dir, ".hidden.yaml", "name: hidden\n", -1);
	scenes = lattice_scene_list(dir);
	g_assert_cmpuint(g_list_model_get_n_items(scenes), ==, 7);
	mine = find_exact(scenes, "mine");
	child = find_exact(scenes, "a-child");
	plain = find_exact(scenes, "plain");
	aurora = find_exact(scenes, "aurora");

	g_assert_cmpstr(lattice_scene_get_label(mine), ==, "Mine");
	g_assert_true(lattice_scene_is_user_scene(mine));
	g_assert_cmpfloat(lattice_scene_get_number(mine, "panel.radius"), ==, 5.0);
	g_assert_true(lattice_scene_is_set(mine, "panel.radius"));
	g_assert_false(lattice_scene_is_set(mine, "panel.blur"));
	/* only what it names changes */
	g_assert_cmpfloat(lattice_scene_get_number(mine, "panel.blur"), ==,
	                  lattice_scene_get_number(aurora, "panel.blur"));
	g_assert_cmpstr(lattice_scene_get_text(mine, "background.effect"), ==, "flow");

	/* two steps up, and the default for a scene that names none */
	g_assert_cmpfloat(lattice_scene_get_number(child, "panel.blur"), ==, 7.0);
	g_assert_cmpfloat(lattice_scene_get_number(child, "panel.radius"), ==, 5.0);
	g_assert_cmpstr(lattice_scene_get_text(child, "background.effect"), ==, "flow");
	g_assert_cmpstr(lattice_scene_get_text(plain, "background.effect"), ==, "nebula");
	g_assert_cmpfloat(lattice_scene_get_number(plain, "motion.response"), ==, 0.0);
	lattice_file_wipe_dir(dir);
}

static void
test_bad_extends(void)
{
	static const gchar *names[] = { "loop-a", "loop-b", "self", "missing", "list" };
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = NULL;
	guint i;

	put(dir, "loop-a.yaml", "extends: loop-b\n", -1);
	put(dir, "loop-b.yaml", "extends: loop-a\n", -1);
	put(dir, "self.yaml", "extends: self\n", -1);
	put(dir, "missing.yaml", "extends: nowhere\n", -1);
	put(dir, "list.yaml", "extends: [a, b]\n", -1);
	/* a long chain is cut, not followed for ever */
	for (i = 0; i < 40; i++)
	{
		g_autofree gchar *name = g_strdup_printf("chain-%02u.yaml", i);
		g_autofree gchar *text = g_strdup_printf("extends: chain-%02u\n", i + 1);

		put(dir, name, text, -1);
	}
	scenes = lattice_scene_list(dir);
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(LatticeScene) s = find_exact(scenes, names[i]);

		g_assert_nonnull(s);
		/* still a whole scene, from the default */
		g_assert_nonnull(lattice_scene_get_text(s, "background.effect"));
		/* a loop is cut once, where it closes */
		if (strcmp(names[i], "loop-a") != 0)
			assert_warning(s, "extends");
	}
	{
		g_autoptr(LatticeScene) first = find_exact(scenes, "chain-00");

		g_assert_nonnull(lattice_scene_get_text(first, "panel.radius"));
	}
	lattice_file_wipe_dir(dir);
}

/* A user's file cannot take the place of a scene lattice ships. */
static void
test_reserved_name(void)
{
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = NULL;
	g_autoptr(LatticeScene) s = NULL;

	put(dir, "aurora.yaml", "name: Fake\n", -1);
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*aurora*rename*");
	scenes = lattice_scene_list(dir);
	g_test_assert_expected_messages();
	g_assert_cmpuint(g_list_model_get_n_items(scenes), ==, 4);
	s = find_exact(scenes, "aurora");
	g_assert_cmpstr(lattice_scene_get_label(s), ==, "Liquid aurora");
	g_assert_false(lattice_scene_is_user_scene(s));
	lattice_file_wipe_dir(dir);
}

static void
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	*(GListModel **)user_data = lattice_scene_list_finish(result, &error);
	g_assert_no_error(error);
}

static void
test_list_async(void)
{
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = NULL;

	put(dir, "mine.yaml", "name: Mine\n", -1);
	lattice_scene_list_async(dir, NULL, on_listed, &scenes);
	g_assert_null(scenes);
	while (scenes == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(g_list_model_get_n_items(scenes), ==, 5);
	lattice_file_wipe_dir(dir);
}

/* ── wrong values ─────────────────────────────────────────────────────── */

static void
test_wrong_values(void)
{
	static const struct { const gchar *yaml; const gchar *key; } cases[] = {
		{ "panel:\n  blur: lots\n", "panel.blur" },
		{ "panel:\n  blur: 65\n", "panel.blur" },
		{ "panel:\n  blur: -1\n", "panel.blur" },
		{ "panel:\n  blur: nan\n", "panel.blur" },
		{ "panel:\n  blur: inf\n", "panel.blur" },
		{ "panel:\n  blur: 1e99\n", "panel.blur" },
		{ "panel:\n  blur: 12px\n", "panel.blur" },
		{ "panel:\n  blur: \"\"\n", "panel.blur" },
		{ "panel:\n  blur: [1, 2]\n", "panel.blur" },
		{ "panel:\n  blur: {a: 1}\n", "panel.blur" },
		{ "panel:\n  material: jelly\n", "panel.material" },
		{ "panel:\n  material: \"glass|frosted\"\n", "panel.material" },
		{ "panel:\n  border: \"#12345\"\n", "panel.border" },
		{ "panel:\n  border: \"#12345g\"\n", "panel.border" },
		{ "panel:\n  border: \"red; }\"\n", "panel.border" },
		{ "background:\n  effect: warp\n", "background.effect" },
		{ "send:\n  count: 100000\n", "send.count" },
		{ "send:\n  glyph: skull\n", "send.glyph" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeScene) s = from_text(cases[i].yaml);

		g_test_message("%s", cases[i].yaml);
		assert_warning(s, cases[i].key);
		g_assert_cmpuint(n_warnings(s), ==, 1);
		g_assert_false(lattice_scene_is_set(s, cases[i].key));
		/* the default scene's value stands in */
		g_assert_nonnull(lattice_scene_get_text(s, cases[i].key));
	}
}

static void
test_unknown_keys(void)
{
	g_autoptr(LatticeScene) s = from_text("colour: blue\npanel:\n  bluur: 3\n  blur: 3\nnoise:\n  level: 2\n");

	assert_warning(s, "colour");
	assert_warning(s, "panel.bluur");
	assert_warning(s, "noise.level");
	g_assert_cmpuint(n_warnings(s), ==, 3);
	g_assert_cmpfloat(lattice_scene_get_number(s, "panel.blur"), ==, 3.0);
}

/* The name is shown in menus: one short, printable line. */
static void
test_name(void)
{
	g_autofree gchar *huge = g_strnfill(5000, 'x');
	g_autofree gchar *yaml = g_strdup_printf("name: %s\n", huge);
	g_autoptr(LatticeScene) lines = from_text("name: \"a\\nb\\e[31m\"\n");
	g_autoptr(LatticeScene) empty = from_text("name: \"\"\n");
	g_autoptr(LatticeScene) list = from_text("name: [a]\n");
	g_autoptr(LatticeScene) longer = from_text(yaml);

	g_assert_cmpstr(lattice_scene_get_label(lines), ==, "ab[31m");
	g_assert_cmpstr(lattice_scene_get_label(empty), ==, "test");
	g_assert_cmpstr(lattice_scene_get_label(list), ==, "test");
	g_assert_cmpuint(strlen(lattice_scene_get_label(longer)), ==, 64);
}

/* What is no scene at all is refused, never half read. */
static void
test_not_a_scene(void)
{
	g_autofree gchar *big = g_strnfill(LATTICE_SCENE_MAX_SIZE + 1, '#');
	const struct { const gchar *text; gssize length; } cases[] = {
		{ "", 0 },
		{ "- a\n- b\n", -1 },
		{ "just words", -1 },
		{ "panel: {blur: 3", -1 },
		{ "panel:\n\t- broken: [", -1 },
		{ "name: a\0b", 9 },
		{ "\xff\xfe\x00\x01", 4 },
		{ "name: \xc3\x28\n", -1 },
		{ big, -1 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(GError) error = NULL;
		LatticeScene *s = lattice_scene_new_from_yaml("bad", cases[i].text, cases[i].length, NULL, NULL, &error);

		g_assert_null(s);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
	}
}

/* Bad files in the folder cost only themselves. */
static void
test_bad_files(void)
{
	g_autofree gchar *dir = scene_dir_new();
	g_autofree gchar *big = g_strnfill(LATTICE_SCENE_MAX_SIZE + 1, '#');
	g_autofree gchar *folder = g_build_filename(dir, "c-folder.yaml", NULL);
	g_autofree gchar *link = g_build_filename(dir, "d-link.yaml", NULL);
	g_autoptr(GListModel) scenes = NULL;
	g_autoptr(LatticeScene) good = NULL;

	put(dir, "a-binary.yaml", "\x7f" "ELF\0\0", 6);
	put(dir, "b-big.yaml", big, -1);
	g_assert_cmpint(g_mkdir(folder, 0700), ==, 0);
	g_assert_cmpint(symlink("/nowhere/at/all", link), ==, 0);
	put(dir, "good.yaml", "name: Good\n", -1);
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*b-big*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*c-folder*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*d-link*");
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "*a-binary*");
	scenes = lattice_scene_list(dir);
	g_test_assert_expected_messages();
	g_assert_cmpuint(g_list_model_get_n_items(scenes), ==, 5);
	good = find_exact(scenes, "good");
	g_assert_nonnull(good);
	lattice_file_wipe_dir(dir);
}

/* ── shaders ──────────────────────────────────────────────────────────── */

static void
test_shader(void)
{
	static const gchar source[] = "vec4 lrg_effect(LrgEffect fx){return fx.color1;}\n";
	g_autofree gchar *dir = scene_dir_new();
	g_autoptr(GListModel) scenes = NULL;
	g_autoptr(LatticeScene) s = NULL;
	g_autoptr(LatticeScene) child = NULL;
	g_autoptr(LatticeScene) back = NULL;

	put(dir, "waves.glsl", source, -1);
	put(dir, "waves.yaml", "background:\n  effect: waves.glsl\n", -1);
	put(dir, "child.yaml", "extends: waves\n", -1);
	put(dir, "back.yaml", "extends: waves\nbackground:\n  effect: plasma\n", -1);
	scenes = lattice_scene_list(dir);
	s = find_exact(scenes, "waves");
	child = find_exact(scenes, "child");
	back = find_exact(scenes, "back");
	g_assert_cmpstr(lattice_scene_get_shader(s, "background.effect"), ==, source);
	g_assert_cmpstr(lattice_scene_get_shader(child, "background.effect"), ==, source);
	/* naming an effect again leaves the parent's shader behind */
	g_assert_null(lattice_scene_get_shader(back, "background.effect"));
	g_assert_cmpstr(lattice_scene_get_text(back, "background.effect"), ==, "plasma");
	lattice_file_wipe_dir(dir);
}

/* A shader comes from beside the scene, whatever the path tries. */
static void
test_shader_escapes(void)
{
	static const gchar *paths[] = {
		"../outside.glsl", "/etc/outside.glsl", "~/outside.glsl", "sub/../../outside.glsl", "./here.glsl",
		"link.glsl", "missing.glsl", "folder.glsl", "big.glsl", "binary.glsl", "a\\b.glsl"
	};
	g_autofree gchar *top = scene_dir_new();
	g_autofree gchar *dir = g_build_filename(top, "scenes", NULL);
	g_autofree gchar *folder = g_build_filename(dir, "folder.glsl", NULL);
	g_autofree gchar *link = g_build_filename(dir, "link.glsl", NULL);
	g_autofree gchar *big = g_strnfill(LATTICE_SCENE_MAX_SHADER_SIZE + 1, '/');
	guint i;

	g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
	g_assert_cmpint(g_mkdir(folder, 0700), ==, 0);
	put(top, "outside.glsl", "secret", -1);
	put(dir, "here.glsl", "fine", -1);
	put(dir, "big.glsl", big, -1);
	put(dir, "binary.glsl", "a\0b", 3);
	g_assert_cmpint(symlink("../outside.glsl", link), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(paths); i++)
	{
		g_autofree gchar *yaml = g_strdup_printf("background:\n  effect: '%s'\n", paths[i]);
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeScene) s = lattice_scene_new_from_yaml("x", yaml, -1, NULL, dir, &error);

		g_test_message("%s", paths[i]);
		g_assert_no_error(error);
		assert_warning(s, "background.effect");
		g_assert_null(lattice_scene_get_shader(s, "background.effect"));
		g_assert_null(lattice_scene_get_text(s, "background.effect"));
	}

	/* a scene that is no file has nothing beside it */
	{
		g_autoptr(LatticeScene) s = from_text("background:\n  effect: here.glsl\n");

		assert_warning(s, "background.effect");
	}
	lattice_file_wipe_dir(top);
}

/* ── colours ──────────────────────────────────────────────────────────── */

static void
test_colors(void)
{
	g_autoptr(LatticeScene) s = from_text("background:\n  color1: \"#1a2B3c\"\n  color2: accent_bg_color\n"
	                                      "  color3: no_such_color\n");
	g_autoptr(LatticeTheme) theme = lattice_theme_lookup("catppuccin-mocha", "/nonexistent");
	guint8 r;
	guint8 g;
	guint8 b;
	guint8 tr;
	guint8 tg;
	guint8 tb;

	g_assert_nonnull(theme);
	g_assert_cmpuint(n_warnings(s), ==, 0);
	g_assert_true(lattice_scene_get_rgb(s, "background.color1", theme, &r, &g, &b));
	g_assert_cmpuint(r, ==, 0x1a);
	g_assert_cmpuint(g, ==, 0x2b);
	g_assert_cmpuint(b, ==, 0x3c);
	g_assert_true(lattice_scene_get_rgb(s, "background.color2", theme, &r, &g, &b));
	g_assert_true(lattice_theme_get_rgb(theme, "accent_bg_color", &tr, &tg, &tb));
	g_assert_cmpuint(r, ==, tr);
	g_assert_cmpuint(g, ==, tg);
	g_assert_cmpuint(b, ==, tb);
	/* a name this theme lacks: its accent, never black on black */
	g_assert_true(lattice_scene_get_rgb(s, "background.color3", theme, &r, &g, &b));
	g_assert_true(lattice_theme_get_rgb(theme, "accent_color", &tr, &tg, &tb));
	g_assert_cmpuint(r, ==, tr);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/scene/shipped", test_shipped);
	g_test_add_func("/scene/keys", test_keys);
	g_test_add_func("/scene/documented", test_documented);
	g_test_add_func("/scene/find", test_find);
	g_test_add_func("/scene/extends", test_extends);
	g_test_add_func("/scene/bad-extends", test_bad_extends);
	g_test_add_func("/scene/reserved-name", test_reserved_name);
	g_test_add_func("/scene/list-async", test_list_async);
	g_test_add_func("/scene/wrong-values", test_wrong_values);
	g_test_add_func("/scene/unknown-keys", test_unknown_keys);
	g_test_add_func("/scene/name", test_name);
	g_test_add_func("/scene/not-a-scene", test_not_a_scene);
	g_test_add_func("/scene/bad-files", test_bad_files);
	g_test_add_func("/scene/shader", test_shader);
	g_test_add_func("/scene/shader-escapes", test_shader_escapes);
	g_test_add_func("/scene/colors", test_colors);
	return g_test_run();
}
