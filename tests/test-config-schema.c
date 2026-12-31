/* test-config-schema.c - the schema and the files generated from it agree
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/default-config.yaml and the schema must never drift: if this fails,
 * run `make config-files`.
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>

/* The checked-in files and the renderers match. */
static void
test_no_drift(void)
{
	g_autofree gchar *rendered = lattice_config_schema_render_yaml();
	g_autofree gchar *path = g_build_filename(LATTICE_SRCDIR, "data", "default-config.yaml", NULL);
	g_autofree gchar *file = NULL;
	g_autofree gchar *org_path = g_build_filename(LATTICE_SRCDIR, "docs", "configuration", "options.org", NULL);
	g_autofree gchar *org_file = NULL;
	g_autofree gchar *org = lattice_config_schema_render_org();

	g_assert_true(g_file_get_contents(path, &file, NULL, NULL));
	if (g_strcmp0(rendered, file) != 0)
		g_test_message("data/default-config.yaml is stale: run `make config-files`");
	g_assert_cmpstr(rendered, ==, file);
	g_assert_true(g_file_get_contents(org_path, &org_file, NULL, NULL));
	g_assert_cmpstr(org, ==, org_file);
}

/* An option only another system reads is in the reference, and nowhere a
 * person of this one is shown options. */
static void
test_other_systems(void)
{
	g_autofree gchar *all = lattice_config_schema_render_yaml();
	g_autofree gchar *here = lattice_config_schema_render_system_yaml();
	const gchar * const ios[] = { "notifications.push", "notifications.push_previews", "notifications.push_gateway" };
	const gchar * const macos[] = { "media.macos", "media.macos.animate_unencrypted", "media.macos.animate_encrypted" };
#ifdef __APPLE__
	gboolean shown = TRUE;
#else
	gboolean shown = FALSE;
#endif
	guint others = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(macos); i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_lookup(macos[i]);

		g_assert_nonnull(o);
		g_assert_cmpint(lattice_config_option_is_for_this_system(o), ==, shown);
	}
	for (i = 0; i < G_N_ELEMENTS(ios); i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_lookup(ios[i]);

		g_assert_nonnull(o);
		g_assert_false(lattice_config_option_is_for_this_system(o));
	}
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
		if (!lattice_config_option_is_for_this_system(lattice_config_schema_get_option(i)))
			others++;
	g_assert_cmpuint(others, ==, G_N_ELEMENTS(ios) + (shown ? 0 : G_N_ELEMENTS(macos)));
	g_assert_nonnull(strstr(all, "  push: false\n"));
	g_assert_null(strstr(here, "  push: false\n"));
	g_assert_true(lattice_config_option_is_for_this_system(lattice_config_schema_lookup("media.strip_metadata")));

	g_assert_nonnull(strstr(all, "  macos:\n"));
	g_assert_nonnull(strstr(all, "animate_encrypted: false\n"));
	g_assert_cmpint(strstr(here, "macos") != NULL, ==, shown);
	g_assert_cmpint(strstr(here, "animate_") != NULL, ==, shown);
	/* what follows it is still there */
	g_assert_nonnull(strstr(here, "  compress_images: true\n"));
	g_assert_nonnull(strstr(here, "  video:\n"));
	/* `lattice --generate-yaml-config`, and what a new file is made of */
	g_assert_cmpstr(lattice_config_get_default_yaml(), ==, here);
	{
		g_autoptr(LatticeConfig) config = lattice_config_new();
		g_autofree gchar *saved = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_config_set_string(config, "ui.theme", "nord", &error));
		g_assert_true(lattice_config_save(config, &error));
		g_assert_true(g_file_get_contents(lattice_config_get_save_path(config), &saved, NULL, &error));
		g_assert_no_error(error);
		g_assert_cmpint(strstr(saved, "macos") != NULL, ==, shown);
		g_unlink(lattice_config_get_save_path(config));
	}
}

/* Every option's default (and example) validates; keys are unique. */
static void
test_defaults_valid(void)
{
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;
	guint n;

	n = lattice_config_schema_get_n_options();
	g_assert_cmpuint(n, >, 40);
	g_assert_null(lattice_config_schema_get_option(n));
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_get_option(i);
		g_autoptr(GError) error = NULL;

		g_assert_false(g_hash_table_contains(seen, o->key));
		g_hash_table_add(seen, (gpointer)o->key);
		g_assert_nonnull(o->doc);
		g_assert_true(o == lattice_config_schema_lookup(o->key));
		if (o->type == LATTICE_CONFIG_TYPE_SECTION || o->type == LATTICE_CONFIG_TYPE_STRING_LIST)
			continue;
		if (!lattice_config_option_validate(o, o->default_value, &error))
			g_error("default of %s invalid: %s", o->key, error->message);
		if (o->example != NULL && !lattice_config_option_validate(o, o->example, &error))
			g_error("example of %s invalid: %s", o->key, error->message);
	}
}

/* Each option's parent section is declared earlier, children contiguous. */
static void
test_sections_order(void)
{
	guint i;
	guint n;

	n = lattice_config_schema_get_n_options();
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_get_option(i);
		const gchar *dot = strrchr(o->key, '.');
		g_autofree gchar *parent = NULL;
		const LatticeConfigOption *p;

		if (dot == NULL)
		{
			g_assert_cmpint(o->type, ==, LATTICE_CONFIG_TYPE_SECTION);
			continue;
		}
		parent = g_strndup(o->key, dot - o->key);
		p = lattice_config_schema_lookup(parent);
		g_assert_nonnull(p);
		g_assert_cmpint(p->type, ==, LATTICE_CONFIG_TYPE_SECTION);
		g_assert_true(p < o);
	}
}

/* The rendered default parses with zero warnings and sets no commented key,
 * nor another system's. */
static void
test_rendered_parses_clean(void)
{
	g_autoptr(LatticeConfig) c = lattice_config_new();
	guint i;

	g_assert_cmpuint(lattice_config_get_warnings(c)->len, ==, 0);
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_get_option(i);

		if ((o->flags & LATTICE_CONFIG_FLAG_COMMENTED) || !lattice_config_option_is_for_this_system(o))
			g_assert_false(lattice_config_is_set(c, o->key));
		else
			g_assert_true(lattice_config_is_set(c, o->key));
	}
}

/* Validator edge cases. */
static void
test_validator_edges(void)
{
	const LatticeConfigOption *w = lattice_config_schema_lookup("ui.chat_width");
	const LatticeConfigOption *b = lattice_config_schema_lookup("ui.compact");
	const LatticeConfigOption *e = lattice_config_schema_lookup("ui.backend");

	g_assert_false(lattice_config_option_validate(w, "", NULL));
	g_assert_false(lattice_config_option_validate(w, "12px", NULL));
	g_assert_false(lattice_config_option_validate(w, "99999999999999999999", NULL));
	g_assert_false(lattice_config_option_validate(w, "-1", NULL));
	g_assert_true(lattice_config_option_validate(w, "360", NULL));
	g_assert_true(lattice_config_option_validate(w, "4000", NULL));
	g_assert_false(lattice_config_option_validate(w, "4001", NULL));
	g_assert_false(lattice_config_option_validate(b, "yes", NULL));
	g_assert_true(lattice_config_option_validate(b, "False", NULL));
	g_assert_false(lattice_config_option_validate(e, "GTK4", NULL));
	g_assert_false(lattice_config_option_validate(e, "gtk4|tui", NULL));
	g_assert_false(lattice_config_option_validate(e, NULL, NULL));
}

/*
 * test_start_page:
 *
 * ui.start_page starts on the dashboard unless asked for the first room
 * (no other value); ui.tui.room_info_width is 36 columns, 24 to 80.
 */
static void
test_start_page(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autofree gchar *start = lattice_config_get_string(config, "ui.start_page");
	const LatticeConfigOption *page = lattice_config_schema_lookup("ui.start_page");
	const LatticeConfigOption *width = lattice_config_schema_lookup("ui.tui.room_info_width");

	g_assert_cmpstr(start, ==, "dashboard");
	g_assert_nonnull(page);
	g_assert_true(lattice_config_option_validate(page, "dashboard", NULL));
	g_assert_true(lattice_config_option_validate(page, "first-room", NULL));
	g_assert_false(lattice_config_option_validate(page, "last-room", NULL));
	g_assert_false(lattice_config_option_validate(page, "Dashboard", NULL));
	g_assert_false(lattice_config_option_validate(page, "", NULL));

	g_assert_cmpint(lattice_config_get_int(config, "ui.tui.room_info_width"), ==, 36);
	g_assert_nonnull(width);
	g_assert_true(lattice_config_option_validate(width, "24", NULL));
	g_assert_true(lattice_config_option_validate(width, "80", NULL));
	g_assert_false(lattice_config_option_validate(width, "23", NULL));
	g_assert_false(lattice_config_option_validate(width, "81", NULL));
}

/*
 * test_ai_options:
 *
 * Every ai.* option (sections aside) says what it does: Preferences > AI
 * shows the doc under each row.  Every section's provider, model and
 * effort (unencrypted, encrypted, media, vision) is DYNAMIC, so a settings
 * view offers what the provider really has (lattice_ai_list_choices_async())
 * in a drop-down instead of free text.
 */
static void
test_ai_options(void)
{
	static const gchar *const sections[] = { "unencrypted", "encrypted", "media", "vision", NULL };
	static const gchar *const fields[] = { "provider", "model", "effort", NULL };
	guint n_ai = 0;
	guint n_dynamic = 0;
	guint i;
	guint j;

	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_get_option(i);
		const gchar *last;

		if (!g_str_has_prefix(o->key, "ai.") || o->type == LATTICE_CONFIG_TYPE_SECTION)
			continue;
		n_ai++;
		if (o->doc == NULL || *o->doc == '\0')
			g_error("%s has no doc", o->key);
		/* any other section's provider, model or effort is dynamic too */
		last = strrchr(o->key, '.') + 1;
		if (strcmp(last, "provider") == 0 || strcmp(last, "model") == 0 || strcmp(last, "effort") == 0)
		{
			if ((o->flags & LATTICE_CONFIG_FLAG_DYNAMIC) == 0)
				g_error("%s is not LATTICE_CONFIG_FLAG_DYNAMIC", o->key);
			n_dynamic++;
		}
	}
	g_assert_cmpuint(n_ai, >, 20);

	/* the four sections' rows are all there */
	for (i = 0; sections[i] != NULL; i++)
	{
		for (j = 0; fields[j] != NULL; j++)
		{
			g_autofree gchar *key = g_strdup_printf("ai.%s.%s", sections[i], fields[j]);
			const LatticeConfigOption *o = lattice_config_schema_lookup(key);

			if (o == NULL)
				g_error("%s is not in the schema", key);
			g_assert_true((o->flags & LATTICE_CONFIG_FLAG_DYNAMIC) != 0);
		}
	}
	g_assert_cmpuint(n_dynamic, >=, 12);
}

/* What somebody types, and the option they mean. */
static void
test_search(void)
{
	static const struct
	{
		const gchar *query;
		const gchar *key;
	} cases[] = {
		{ "presence", "security.send_presence" },
		{ "online status", "security.send_presence" },
		{ "appear offline", "security.send_presence" },
		{ "who is online", "security.show_presence" },
		{ "dark mode", "ui.theme" },
		{ "How do I change the font?", "ui.font" },
		{ "make everything bigger", "ui.zoom" },
		{ "keymap", "ui.keymap" },
		{ "vim", "ui.keymap" },
		{ "hotkeys", "ui.keymap" },
		{ "remap", "keys.bindings" },
		{ "profile pictures", "ui.show_avatars" },
		{ "pfp", "ui.show_avatars" },
		{ "Do Not Disturb", "notifications.enabled" },
		{ "link previews", "security.url_previews" },
		{ "pin", "security.app_lock" },
		{ "tor", "matrix.proxy" },
		{ "exif", "media.strip_metadata" },
		{ "microphone", "calls.audio_device" },
		{ "security.send_presence", "security.send_presence" },
		{ "SPELLING", "composer.spellcheck" },
		/* as it is typed */
		{ "onl", "security.send_presence" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_auto(GStrv) found = lattice_config_schema_search(cases[i].query);

		if (found[0] == NULL)
			g_error("nothing found for \"%s\"", cases[i].query);
		if (strcmp(found[0], cases[i].key) != 0 && (found[1] == NULL || strcmp(found[1], cases[i].key) != 0))
			g_error("\"%s\" finds %s, %s, not %s", cases[i].query, found[0], found[1], cases[i].key);
	}
	/* every option by its title, and by its key */
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *o = lattice_config_schema_get_option(i);
		g_autofree gchar *title = lattice_config_option_get_title(o);
		g_auto(GStrv) by_title = lattice_config_schema_search(title);
		g_auto(GStrv) by_key = lattice_config_schema_search(o->key);
		gboolean wanted = o->type != LATTICE_CONFIG_TYPE_SECTION && lattice_config_option_is_for_this_system(o);

		if (g_strv_contains((const gchar * const *)by_title, o->key) != wanted ||
		    g_strv_contains((const gchar * const *)by_key, o->key) != wanted)
			g_error("%s is %s", o->key, wanted ? "not found by its own title or key" : "found");
	}
}

/* The table of other names is about options there are, each once. */
static void
test_search_names(void)
{
	guint named = 0;
	guint i;

	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const gchar *names = lattice_config_schema_get_aliases(lattice_config_schema_get_option(i)->key);
		g_auto(GStrv) each = NULL;
		guint j;

		if (names == NULL)
			continue;
		named++;
		each = g_strsplit(names, "|", -1);
		for (j = 0; each[j] != NULL; j++)
			if (*each[j] == '\0' || g_strcmp0(g_strstrip(each[j]), "") == 0)
				g_error("%s has an empty name", lattice_config_schema_get_option(i)->key);
	}
	g_assert_cmpuint(named, ==, lattice_config_schema_get_n_aliases());
	g_assert_null(lattice_config_schema_get_aliases("no.such.option"));
	g_assert_null(lattice_config_schema_get_aliases(NULL));
}

/* Nothing typed, nothing sensible, too much. */
static void
test_search_edges(void)
{
	const gchar * const nothing[] = { "", "   ", "?!", "xyzzyplugh", "\xff\xfe" };
	g_autofree gchar *huge = g_strnfill(100000, 'a');
	g_auto(GStrv) null = lattice_config_schema_search(NULL);
	g_auto(GStrv) long_one = lattice_config_schema_search(huge);
	g_auto(GStrv) filler = lattice_config_schema_search("on");
	g_auto(GStrv) half = lattice_config_schema_search("xyzzy font");
	guint i;

	g_assert_null(null[0]);
	g_assert_null(long_one[0]);
	for (i = 0; i < G_N_ELEMENTS(nothing); i++)
	{
		g_auto(GStrv) found = lattice_config_schema_search(nothing[i]);

		g_assert_null(found[0]);
	}
	/* a word that says nothing is all there is: the start of "online" */
	g_assert_nonnull(filler[0]);
	/* one word that goes with nothing does not hide the other's */
	g_assert_cmpstr(half[0], ==, "ui.font");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/schema/no-drift", test_no_drift);
	g_test_add_func("/schema/other-systems", test_other_systems);
	g_test_add_func("/schema/defaults-valid", test_defaults_valid);
	g_test_add_func("/schema/sections-order", test_sections_order);
	g_test_add_func("/schema/rendered-parses-clean", test_rendered_parses_clean);
	g_test_add_func("/schema/validator-edges", test_validator_edges);
	g_test_add_func("/schema/start-page", test_start_page);
	g_test_add_func("/schema/ai-options", test_ai_options);
	g_test_add_func("/schema/search", test_search);
	g_test_add_func("/schema/search-names", test_search_names);
	g_test_add_func("/schema/search-edges", test_search_edges);
	return g_test_run();
}
