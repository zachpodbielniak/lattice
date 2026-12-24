/* test-backend.c - backend registry, selection precedence and LatticeApp
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Uses fake backends so no display or terminal is ever touched.
 */

#include <lattice.h>
#include <string.h>

#define TEST_TYPE_FAKE (test_fake_get_type ())
G_DECLARE_FINAL_TYPE(TestFake, test_fake, TEST, FAKE, LatticeBackend)

struct _TestFake
{
	LatticeBackend  parent_instance;
	gchar          *name;
	gchar         **aliases;
	gboolean        available;
	gboolean        explicit_only;
	gint            runs;
};

G_DEFINE_FINAL_TYPE(TestFake, test_fake, LATTICE_TYPE_BACKEND)

static const gchar *
fake_name(
	LatticeBackend *b
){
	return TEST_FAKE(b)->name;
}

static const gchar * const *
fake_aliases(
	LatticeBackend *b
){
	return (const gchar * const *)TEST_FAKE(b)->aliases;
}

static gboolean
fake_available(
	LatticeBackend  *b,
	GError         **error
){
	if (TEST_FAKE(b)->available)
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "fake: no display");
	return FALSE;
}

static gboolean
fake_explicit_only(
	LatticeBackend *b
){
	return TEST_FAKE(b)->explicit_only;
}

static gint
fake_run(
	LatticeBackend  *b,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	(void)app;
	(void)argc;
	(void)argv;
	TEST_FAKE(b)->runs++;
	return 42;
}

static void
test_fake_finalize(
	GObject *o
){
	g_free(TEST_FAKE(o)->name);
	g_strfreev(TEST_FAKE(o)->aliases);
	G_OBJECT_CLASS(test_fake_parent_class)->finalize(o);
}

static void
test_fake_class_init(
	TestFakeClass *k
){
	LatticeBackendClass *bk = LATTICE_BACKEND_CLASS(k);

	G_OBJECT_CLASS(k)->finalize = test_fake_finalize;
	bk->get_name = fake_name;
	bk->get_aliases = fake_aliases;
	bk->is_available = fake_available;
	bk->run = fake_run;
	bk->get_explicit_only = fake_explicit_only;
}

static void
test_fake_init(
	TestFake *f
){
	(void)f;
}

static LatticeBackend *
fake_new(
	const gchar *name,
	const gchar *alias,
	gboolean     available
){
	TestFake *f = g_object_new(TEST_TYPE_FAKE, NULL);

	f->name = g_strdup(name);
	f->aliases = g_new0(gchar *, 2);
	f->aliases[0] = g_strdup(alias);
	f->available = available;
	return LATTICE_BACKEND(f);
}

/* gtk4 (alias gtk) + tui, with a switch for "is there a display". */
static LatticeBackendRegistry *
make_registry(
	gboolean display
){
	LatticeBackendRegistry *r = lattice_backend_registry_new();
	g_autoptr(LatticeBackend) gtk = fake_new("gtk4", "gtk", display);
	g_autoptr(LatticeBackend) tui = fake_new("tui", NULL, TRUE);

	g_assert_true(lattice_backend_registry_register(r, gtk, NULL));
	g_assert_true(lattice_backend_registry_register(r, tui, NULL));
	return r;
}

static const gchar *
pick(
	LatticeBackendRegistry  *r,
	const gchar             *cli,
	const gchar             *env,
	const gchar             *config,
	gboolean                 explicit_config,
	gchar                  **notice,
	GError                 **error
){
	LatticeBackend *b = lattice_backend_registry_select(r, cli, env, config, explicit_config, notice, error);

	return b != NULL ? lattice_backend_get_name(b) : NULL;
}

/* Default is gtk4; CLI > env > explicit config; aliases and case work. */
static void
test_precedence(void)
{
	g_autoptr(LatticeBackendRegistry) r = make_registry(TRUE);
	g_autofree gchar *notice = NULL;

	g_assert_cmpstr(pick(r, NULL, NULL, NULL, FALSE, &notice, NULL), ==, "gtk4");
	g_assert_null(notice);
	g_assert_cmpstr(pick(r, NULL, NULL, "tui", TRUE, NULL, NULL), ==, "tui");
	g_assert_cmpstr(pick(r, NULL, "tui", "gtk4", TRUE, NULL, NULL), ==, "tui");
	g_assert_cmpstr(pick(r, "gtk", "tui", "tui", TRUE, NULL, NULL), ==, "gtk4");
	g_assert_cmpstr(pick(r, "GTK4", NULL, NULL, FALSE, NULL, NULL), ==, "gtk4");
	g_assert_cmpstr(pick(r, "", "", "tui", TRUE, NULL, NULL), ==, "tui"); /* empty = unset */
}

/* No display: the *default* falls back to tui with a notice... */
static void
test_fallback_only_for_default(void)
{
	g_autoptr(LatticeBackendRegistry) r = make_registry(FALSE);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	g_assert_cmpstr(pick(r, NULL, NULL, "gtk4", FALSE, &notice, &error), ==, "tui");
	g_assert_no_error(error);
	g_assert_nonnull(notice);
	g_assert_nonnull(strstr(notice, "no display"));

	/* ...but an explicit choice never silently becomes something else. */
	g_assert_null(pick(r, "gtk4", NULL, NULL, FALSE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);
	g_assert_null(pick(r, NULL, "gtk", NULL, FALSE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);
	g_assert_null(pick(r, NULL, NULL, "gtk4", TRUE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
}

/* Unknown names are errors; an empty registry is an error. */
static void
test_errors(void)
{
	g_autoptr(LatticeBackendRegistry) r = make_registry(TRUE);
	g_autoptr(LatticeBackendRegistry) empty = lattice_backend_registry_new();
	g_autoptr(GError) error = NULL;

	g_assert_null(pick(r, "qt", NULL, NULL, FALSE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);
	g_assert_null(pick(empty, NULL, NULL, NULL, FALSE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
}

/* Names and aliases cannot be registered twice (no shadowing built-ins). */
static void
test_no_shadowing(void)
{
	g_autoptr(LatticeBackendRegistry) r = make_registry(TRUE);
	g_autoptr(LatticeBackend) dup = fake_new("GTK4", NULL, TRUE);
	g_autoptr(LatticeBackend) alias = fake_new("web", "tui", TRUE);
	g_autoptr(LatticeBackend) web = fake_new("web", NULL, TRUE);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) all = NULL;

	g_assert_false(lattice_backend_registry_register(r, dup, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);
	g_assert_false(lattice_backend_registry_register(r, alias, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);
	g_assert_true(lattice_backend_registry_register(r, web, &error));
	all = lattice_backend_registry_list(r);
	g_assert_cmpuint(all->len, ==, 3);
}

/* LatticeApp applies $LATTICE_BACKEND and the config's explicitness rule. */
static void
test_app_selection(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "app.yaml", NULL);
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeBackend) gtk = fake_new("gtk4", "gtk", FALSE);
	g_autoptr(LatticeBackend) tui = fake_new("tui", NULL, TRUE);
	g_autofree gchar *notice = NULL;
	LatticeBackend *b;

	/* A config that merely repeats the default does not disable fallback. */
	g_assert_true(g_file_set_contents(path, "ui:\n  backend: gtk4\n", -1, NULL));
	config = lattice_config_new_from_file(path, &error);
	app = lattice_app_new(config);
	lattice_backend_registry_register(lattice_app_get_backends(app), gtk, NULL);
	lattice_backend_registry_register(lattice_app_get_backends(app), tui, NULL);
	b = lattice_app_select_backend(app, NULL, &notice, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_backend_get_name(b), ==, "tui");
	g_assert_nonnull(notice);
	g_assert_cmpint(lattice_backend_run(b, app, 0, NULL), ==, 42);

	/* The alias (any case) names the default too: fallback still applies. */
	{
		g_autofree gchar *alias_path = g_build_filename(g_get_tmp_dir(), "alias.yaml", NULL);
		g_autoptr(LatticeConfig) alias_cfg = NULL;
		g_autoptr(LatticeApp) alias_app = NULL;
		g_autoptr(LatticeBackend) g2 = fake_new("gtk4", "gtk", FALSE);
		g_autoptr(LatticeBackend) t2 = fake_new("tui", NULL, TRUE);
		LatticeBackend *chosen;

		g_assert_true(g_file_set_contents(alias_path, "ui:\n  backend: gtk\n", -1, NULL));
		alias_cfg = lattice_config_new_from_file(alias_path, &error);
		alias_app = lattice_app_new(alias_cfg);
		lattice_backend_registry_register(lattice_app_get_backends(alias_app), g2, NULL);
		lattice_backend_registry_register(lattice_app_get_backends(alias_app), t2, NULL);
		chosen = lattice_app_select_backend(alias_app, NULL, NULL, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(lattice_backend_get_name(chosen), ==, "tui");
	}

	/* The environment is an explicit choice. */
	g_setenv("LATTICE_BACKEND", "gtk", TRUE);
	g_assert_null(lattice_app_select_backend(app, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_unsetenv("LATTICE_BACKEND");
}

/* Theme switching through the app persists ui.theme and notifies. */
static void
on_notify(
	GObject    *o,
	GParamSpec *p,
	gpointer    data
){
	(void)o;
	(void)p;
	(*(guint *)data)++;
}

static void
test_app_theme(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autofree gchar *save = g_build_filename(g_get_tmp_dir(), "theme-save", "config.yaml", NULL);
	g_autofree gchar *text = NULL;
	guint notified = 0;

	lattice_config_set_save_path(config, save);
	app = lattice_app_new(config);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(app)), ==, "system");
	g_signal_connect(app, "notify::theme", G_CALLBACK(on_notify), &notified);

	g_assert_true(lattice_app_set_theme(app, "nord", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(app)), ==, "nord");
	g_assert_cmpuint(notified, ==, 1);
	lattice_io_flush();   /* the save runs on the I/O thread */
	g_assert_true(g_file_get_contents(save, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "theme: nord"));
	g_assert_nonnull(strstr(text, "# Colour theme nick"));

	g_assert_false(lattice_app_set_theme(app, "does-not-exist", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_THEME);
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(app)), ==, "nord");
}

/* An unknown theme in the config falls back to "system" with a warning. */
static void
test_app_unknown_theme(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "badtheme.yaml", NULL);
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;

	g_assert_true(g_file_set_contents(path, "ui:\n  theme: deleted-theme\n", -1, NULL));
	config = lattice_config_new_from_file(path, &error);
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Unknown theme*");
	app = lattice_app_new(config);
	g_test_assert_expected_messages();
	g_assert_cmpstr(lattice_theme_get_nick(lattice_app_get_theme(app)), ==, "system");
}

/*
 * An explicit-only backend (the web frontend opens a port) is chosen when
 * named, and never as the fallback for a default that cannot run.
 */
static void
test_explicit_only(void)
{
	g_autoptr(LatticeBackendRegistry) r = lattice_backend_registry_new();
	g_autoptr(LatticeBackend) gtk = fake_new("gtk4", "gtk", FALSE);
	g_autoptr(LatticeBackend) web = fake_new("web", "htmx", TRUE);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;
	LatticeBackend *chosen;

	TEST_FAKE(web)->explicit_only = TRUE;
	g_assert_true(lattice_backend_get_explicit_only(web));
	g_assert_false(lattice_backend_get_explicit_only(gtk));
	g_assert_true(lattice_backend_registry_register(r, gtk, NULL));
	g_assert_true(lattice_backend_registry_register(r, web, NULL));

	/* no display: the default cannot run, and the server is no fallback */
	chosen = lattice_backend_registry_select(r, NULL, NULL, NULL, FALSE, &notice, &error);
	g_assert_null(chosen);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_assert_null(notice);
	g_clear_error(&error);

	/* named, by name or alias, it runs */
	chosen = lattice_backend_registry_select(r, "htmx", NULL, NULL, FALSE, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(chosen == web);
	chosen = lattice_backend_registry_select(r, NULL, "web", NULL, FALSE, NULL, &error);
	g_assert_no_error(error);
	g_assert_true(chosen == web);
}

/*
 * The libregnum frontend's names: found by either, never a fallback, and a
 * configuration naming it where it cannot run is an error, not GTK.
 */
static void
test_libregnum(void)
{
	static const gchar *const names[] = { "libregnum", "lrg", "LRG" };
	g_autoptr(LatticeBackendRegistry) r = make_registry(TRUE);
	g_autoptr(LatticeBackend) lrg = fake_new("libregnum", "lrg", TRUE);
	g_autoptr(LatticeBackend) thief = fake_new("mine", "lrg", TRUE);
	g_autoptr(GError) error = NULL;
	guint i;

	TEST_FAKE(lrg)->explicit_only = TRUE;
	g_assert_true(lattice_backend_registry_register(r, lrg, NULL));
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_assert_cmpstr(pick(r, names[i], "tui", "tui", TRUE, NULL, NULL), ==, "libregnum");
		g_assert_cmpstr(pick(r, NULL, names[i], NULL, FALSE, NULL, NULL), ==, "libregnum");
	}
	g_assert_cmpstr(pick(r, NULL, NULL, "lrg", TRUE, NULL, NULL), ==, "libregnum");
	g_assert_cmpstr(pick(r, NULL, NULL, NULL, FALSE, NULL, NULL), ==, "gtk4");

	/* its alias is taken */
	g_assert_false(lattice_backend_registry_register(r, thief, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
	g_clear_error(&error);

	TEST_FAKE(lrg)->available = FALSE;
	g_assert_null(pick(r, NULL, NULL, "lrg", TRUE, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/backend/precedence", test_precedence);
	g_test_add_func("/backend/fallback-only-for-default", test_fallback_only_for_default);
	g_test_add_func("/backend/errors", test_errors);
	g_test_add_func("/backend/no-shadowing", test_no_shadowing);
	g_test_add_func("/backend/explicit-only", test_explicit_only);
	g_test_add_func("/backend/libregnum", test_libregnum);
	g_test_add_func("/app/selection", test_app_selection);
	g_test_add_func("/app/theme", test_app_theme);
	g_test_add_func("/app/unknown-theme", test_app_unknown_theme);
	return g_test_run();
}
