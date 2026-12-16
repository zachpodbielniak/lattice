/* test-keymap.c - key names, fuzzy matching, key sequences and which-key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice-key.c (canonical names, sequence checks, orderless fuzzy
 * matching) and LatticeKeymap (profiles, pending sequences, undefined
 * keys, C-g, typing, overrides, the which-key list, the none profile),
 * all headless.
 */

#include <lattice.h>
#include <string.h>

/* The name of a key, freed by the caller's g_autofree. */
static void
expect_name(
	gunichar             ch,
	const gchar         *named,
	LatticeKeyModifiers  mods,
	const gchar         *expected
){
	g_autofree gchar *name = lattice_key_name(ch, named, mods);

	g_assert_cmpstr(name, ==, expected);
}

static void
test_names(void)
{
	expect_name('x', NULL, LATTICE_KEY_CTRL, "C-x");
	expect_name('x', NULL, LATTICE_KEY_ALT, "M-x");
	expect_name('P', NULL, LATTICE_KEY_CTRL | LATTICE_KEY_SHIFT, "C-P");
	expect_name('G', NULL, LATTICE_KEY_SHIFT, "G");
	expect_name(':', NULL, LATTICE_KEY_SHIFT, ":");
	expect_name(' ', NULL, LATTICE_KEY_NONE, "SPC");
	expect_name(' ', NULL, LATTICE_KEY_ALT, "M-SPC");
	expect_name(0, "space", LATTICE_KEY_CTRL, "C-SPC");
	expect_name(0, "Return", LATTICE_KEY_ALT, "M-RET");
	expect_name(0, "KP_Enter", LATTICE_KEY_NONE, "RET");
	expect_name(0, "ISO_Left_Tab", LATTICE_KEY_SHIFT, "S-TAB");
	expect_name(0, "Escape", LATTICE_KEY_NONE, "ESC");
	expect_name(0, "BackSpace", LATTICE_KEY_ALT, "M-DEL");
	expect_name(0, "Page_Down", LATTICE_KEY_NONE, "Page_Down");
	expect_name(0, "Next", LATTICE_KEY_NONE, "Page_Down");
	expect_name('x', NULL, LATTICE_KEY_CTRL | LATTICE_KEY_ALT | LATTICE_KEY_SUPER, "C-M-s-x");
	expect_name(0x00e9, NULL, LATTICE_KEY_NONE, "\xc3\xa9");
	/* bare modifiers and nothing name no key */
	expect_name(0, "Control_L", LATTICE_KEY_CTRL, NULL);
	expect_name(0, "Shift_R", LATTICE_KEY_SHIFT, NULL);
	expect_name(0, NULL, LATTICE_KEY_CTRL, NULL);
	/* a control character is not printable: the name decides */
	expect_name(0x18, "x", LATTICE_KEY_CTRL, "C-x");

	g_assert_true(lattice_key_sequence_is_valid("C-x C-f"));
	g_assert_true(lattice_key_sequence_is_valid("SPC b b"));
	g_assert_true(lattice_key_sequence_is_valid("M-SPC :"));
	g_assert_true(lattice_key_sequence_is_valid("g g"));
	g_assert_true(lattice_key_sequence_is_valid("C-M-S-Page_Down"));
	g_assert_false(lattice_key_sequence_is_valid(""));
	g_assert_false(lattice_key_sequence_is_valid(NULL));
	g_assert_false(lattice_key_sequence_is_valid("C-x  C-f"));
	g_assert_false(lattice_key_sequence_is_valid("C-"));
	g_assert_false(lattice_key_sequence_is_valid("a b c d e f g h i"));
	g_assert_false(lattice_key_sequence_is_valid("C-x\tC-f"));
	g_assert_false(lattice_key_sequence_is_valid("Foo-Bar"));
}

static void
test_fuzzy(void)
{
	g_autoptr(GArray) pos = g_array_new(FALSE, FALSE, sizeof(guint));
	gint word = 0;
	gint middle = 0;
	gint score = 0;

	g_assert_true(lattice_fuzzy_match("", "anything", &score, NULL));
	g_assert_cmpint(score, ==, 0);
	g_assert_true(lattice_fuzzy_match("ld", "Lattice Dev", NULL, pos));
	g_assert_cmpuint(pos->len, ==, 2);
	/* the word starts are preferred: L and D */
	g_assert_cmpuint(g_array_index(pos, guint, 0), ==, 0);
	g_assert_cmpuint(g_array_index(pos, guint, 1), ==, 8);
	/* within a term the order counts */
	g_assert_false(lattice_fuzzy_match("dl", "Lattice Dev", NULL, NULL));
	/* orderless: terms in any order */
	g_assert_true(lattice_fuzzy_match("dev lat", "Lattice Dev", NULL, NULL));
	g_assert_true(lattice_fuzzy_match("LATTICE", "lattice dev", NULL, NULL));
	g_assert_false(lattice_fuzzy_match("xyz", "Lattice Dev", NULL, NULL));
	g_assert_false(lattice_fuzzy_match("lattice devs", "Lattice Dev", NULL, NULL));
	/* a word start scores more than a match inside a word */
	g_assert_true(lattice_fuzzy_match("m", "Matrix HQ", &word, NULL));
	g_assert_true(lattice_fuzzy_match("m", "Alice Chen (dm)", &middle, NULL));
	g_assert_cmpint(word, >, 0);
	g_assert_true(lattice_fuzzy_match("ac", "Alice Chen", &word, NULL));
	g_assert_true(lattice_fuzzy_match("ac", "space", &middle, NULL));
	g_assert_cmpint(word, >, middle);
	/* consecutive beats scattered */
	g_assert_true(lattice_fuzzy_match("dev", "Lattice Dev", &word, NULL));
	g_assert_true(lattice_fuzzy_match("dev", "Design every voice", &middle, NULL));
	g_assert_cmpint(word, >, middle);
	/* UTF-8 */
	g_array_set_size(pos, 0);
	g_assert_true(lattice_fuzzy_match("\xc3\xa9t\xc3\xa9", "L'\xc3\x89t\xc3\xa9", NULL, pos));
	g_assert_cmpuint(pos->len, ==, 3);
	/* invalid UTF-8 never matches a query */
	g_assert_false(lattice_fuzzy_match("a", "\xff\xfe", NULL, NULL));
}

/* One key; the previous command (if any) is freed first. */
static LatticeKeyResult
feed_one(
	LatticeKeymap *map,
	const gchar   *key,
	gboolean       typing,
	gchar        **command
){
	g_clear_pointer(command, g_free);
	return lattice_keymap_feed(map, key, typing, command);
}

/* Feeds the keys of @sequence; returns the last result and its command. */
static LatticeKeyResult
feed_all(
	LatticeKeymap *map,
	const gchar   *sequence,
	gboolean       typing,
	gchar        **command
){
	g_auto(GStrv) keys = g_strsplit(sequence, " ", -1);
	LatticeKeyResult result = LATTICE_KEY_RESULT_PASS;
	guint i;

	for (i = 0; keys[i] != NULL; i++)
	{
		g_clear_pointer(command, g_free);
		result = lattice_keymap_feed(map, keys[i], typing, command);
	}
	return result;
}

static void
test_doom(void)
{
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	g_autoptr(GPtrArray) hints = NULL;
	g_autofree gchar *command = NULL;
	gboolean saw_find = FALSE;
	gboolean saw_prefix = FALSE;
	guint i;

	/* a chord works while typing */
	g_assert_cmpint(feed_one(map, "C-x", TRUE, &command), ==, LATTICE_KEY_RESULT_PENDING);
	g_assert_cmpstr(lattice_keymap_get_pending(map), ==, "C-x");
	g_assert_null(command);
	hints = lattice_keymap_get_continuations(map, TRUE);
	for (i = 0; i < hints->len; i++)
	{
		LatticeKeyHint *h = g_ptr_array_index(hints, i);

		if (g_strcmp0(lattice_key_hint_get_key(h), "C-f") == 0)
		{
			saw_find = TRUE;
			g_assert_cmpstr(lattice_key_hint_get_description(h), ==, "find-file");
			g_assert_false(lattice_key_hint_get_is_prefix(h));
		}
	}
	g_assert_true(saw_find);
	g_assert_cmpint(feed_one(map, "C-f", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "find-file");
	g_assert_null(lattice_keymap_get_pending(map));
	g_clear_pointer(&command, g_free);

	/* send and clear, M-x */
	g_assert_cmpint(feed_all(map, "C-c C-c", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "send-message");
	g_assert_cmpint(feed_all(map, "C-c C-k", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "clear-message");
	g_assert_cmpint(feed_all(map, "M-x", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "execute-command");
	g_assert_cmpint(feed_all(map, "C-x C-s", FALSE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "save");

	/* undefined ends the sequence; C-g quits it */
	g_assert_cmpint(feed_all(map, "C-x C-z", TRUE, &command), ==, LATTICE_KEY_RESULT_UNDEFINED);
	g_assert_cmpstr(command, ==, "C-x C-z");
	g_assert_null(lattice_keymap_get_pending(map));
	g_assert_cmpint(feed_all(map, "C-x C-g", TRUE, &command), ==, LATTICE_KEY_RESULT_QUIT);
	g_assert_cmpint(lattice_keymap_feed(map, "C-x", TRUE, NULL), ==, LATTICE_KEY_RESULT_PENDING);
	g_assert_cmpint(feed_one(map, "C-g", TRUE, &command), ==, LATTICE_KEY_RESULT_QUIT);
	g_assert_null(lattice_keymap_get_pending(map));
	/* a lone C-g is keyboard-quit (the frontend cancels what it has) */
	g_assert_cmpint(feed_one(map, "C-g", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "keyboard-quit");

	/* the leader: SPC out of the composer, never while typing */
	g_assert_cmpint(feed_one(map, "SPC", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_assert_cmpint(feed_one(map, "SPC", FALSE, &command), ==, LATTICE_KEY_RESULT_PENDING);
	g_clear_pointer(&hints, g_ptr_array_unref);
	hints = lattice_keymap_get_continuations(map, FALSE);
	for (i = 0; i < hints->len; i++)
	{
		LatticeKeyHint *h = g_ptr_array_index(hints, i);

		if (g_strcmp0(lattice_key_hint_get_key(h), "b") == 0)
		{
			saw_prefix = TRUE;
			g_assert_true(lattice_key_hint_get_is_prefix(h));
			g_assert_cmpstr(lattice_key_hint_get_description(h), ==, "+room");
		}
	}
	g_assert_true(saw_prefix);
	g_assert_cmpint(feed_all(map, "b b", FALSE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "switch-room");
	/* M-SPC is the leader while typing */
	g_assert_cmpint(feed_all(map, "M-SPC f f", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "find-file");
	/* plain letters are text while typing */
	g_assert_cmpint(feed_one(map, "j", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_assert_cmpint(feed_one(map, "RET", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);

	/* where-is, for M-x */
	g_clear_pointer(&command, g_free);
	command = lattice_keymap_where_is(map, "find-file");
	g_assert_cmpstr(command, ==, "C-x C-f");
}

static void
test_profiles_and_overrides(void)
{
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autofree gchar *command = NULL;

	/* emacs: the chords, no leader */
	g_assert_cmpint(feed_all(map, "C-x b", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "switch-room");
	g_assert_cmpint(feed_one(map, "SPC", FALSE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_assert_cmpint(feed_one(map, "M-SPC", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);

	/* a frontend's normal key and a user's override */
	g_assert_true(lattice_keymap_bind(map, LATTICE_KEYMAP_STATE_NORMAL, "g g", "scroll-top", &error));
	g_assert_no_error(error);
	g_assert_cmpint(feed_all(map, "g g", FALSE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "scroll-top");
	g_assert_cmpint(feed_one(map, "g", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_assert_true(lattice_keymap_bind_from_string(map, "C-c t = next-theme", &error));
	g_assert_true(lattice_keymap_bind_from_string(map, "  normal:  g r = mark-all-read ", &error));
	g_assert_true(lattice_keymap_bind_from_string(map, "C-x C-c = none", &error));
	g_assert_no_error(error);
	g_assert_cmpint(feed_all(map, "C-c t", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "next-theme");
	g_assert_cmpint(feed_all(map, "g r", FALSE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "mark-all-read");
	g_assert_cmpint(feed_all(map, "C-x C-c", TRUE, &command), ==, LATTICE_KEY_RESULT_UNDEFINED);
	g_assert_null(lattice_keymap_lookup(map, LATTICE_KEYMAP_STATE_GLOBAL, "C-x C-c"));
	all = lattice_keymap_list_bindings(map);
	g_assert_cmpuint(all->len, >, 10);

	/* malformed lines and sequences are refused */
	g_assert_false(lattice_keymap_bind_from_string(map, "C-c t next-theme", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_keymap_bind_from_string(map, "C-c t =", &error));
	g_clear_error(&error);
	g_assert_false(lattice_keymap_bind(map, LATTICE_KEYMAP_STATE_GLOBAL, "C-  x", "quit", &error));
	g_clear_error(&error);
	g_assert_false(lattice_keymap_bind(map, LATTICE_KEYMAP_STATE_GLOBAL, "C-x x", "rm -rf;", &error));
	g_clear_error(&error);

	/* vim: no chords; switching profile keeps the overrides */
	lattice_keymap_set_profile(map, LATTICE_KEYMAP_PROFILE_VIM);
	g_assert_cmpint(feed_all(map, "M-x", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_assert_cmpint(feed_all(map, "C-c t", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "next-theme");
	g_assert_cmpint(lattice_keymap_profile_from_string("vim"), ==, LATTICE_KEYMAP_PROFILE_VIM);
	g_assert_cmpint(lattice_keymap_profile_from_string("emacs"), ==, LATTICE_KEYMAP_PROFILE_EMACS);
	g_assert_cmpint(lattice_keymap_profile_from_string("doom"), ==, LATTICE_KEYMAP_PROFILE_DOOM);
	g_assert_cmpint(lattice_keymap_profile_from_string("none"), ==, LATTICE_KEYMAP_PROFILE_NONE);
	/* anything else (or nothing) is the default, none */
	g_assert_cmpint(lattice_keymap_profile_from_string("anything"), ==, LATTICE_KEYMAP_PROFILE_NONE);
	g_assert_cmpint(lattice_keymap_profile_from_string(NULL), ==, LATTICE_KEYMAP_PROFILE_NONE);
	g_assert_cmpint(lattice_keymap_profile_from_string("DOOM"), ==, LATTICE_KEYMAP_PROFILE_NONE);
}

/*
 * test_none:
 *
 * The none profile: a desktop application's shortcuts, also while
 * typing; no chord prefix, no leader and no normal state, so C-x, C-c,
 * M-x, SPC and letters pass on to the text.  Only doom and vim are modal.
 */
static void
test_none(void)
{
	static const struct
	{
		const gchar *key;
		const gchar *command;
	} desktop[] = {
		{ "C-f", "search-room" },     { "C-F", "search-all" },  { "C-P", "execute-command" },
		{ "C-p", "execute-command" }, { "C-,", "preferences" }, { "C-A", "attach-file" },
		{ "C-I", "room-info" },       { "C-T", "threads" },     { "F1", "describe-bindings" },
	};
	static const gchar *const passes[] = { "C-x", "C-c", "M-x", "SPC", "M-SPC", "j", "g", "C-g", "ESC", "C-u",
	                                       "C-a", "C-e", "C-w", "C-k" };
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_NONE);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *command = NULL;
	g_autofree gchar *where = NULL;
	guint i;

	g_assert_cmpint(lattice_keymap_get_profile(map), ==, LATTICE_KEYMAP_PROFILE_NONE);
	g_assert_false(lattice_keymap_is_modal(map));
	g_assert_true(lattice_keymap_profile_is_modal(LATTICE_KEYMAP_PROFILE_DOOM));
	g_assert_true(lattice_keymap_profile_is_modal(LATTICE_KEYMAP_PROFILE_VIM));
	g_assert_false(lattice_keymap_profile_is_modal(LATTICE_KEYMAP_PROFILE_EMACS));
	g_assert_false(lattice_keymap_profile_is_modal(LATTICE_KEYMAP_PROFILE_NONE));

	for (i = 0; i < G_N_ELEMENTS(desktop); i++)
	{
		/* in the composer and out of it */
		g_assert_cmpint(feed_one(map, desktop[i].key, TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
		g_assert_cmpstr(command, ==, desktop[i].command);
		g_clear_pointer(&command, g_free);
		g_assert_cmpint(feed_one(map, desktop[i].key, FALSE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
		g_assert_cmpstr(command, ==, desktop[i].command);
		g_clear_pointer(&command, g_free);
	}
	for (i = 0; i < G_N_ELEMENTS(passes); i++)
	{
		g_assert_cmpint(feed_one(map, passes[i], TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
		g_assert_null(lattice_keymap_get_pending(map));
		g_clear_pointer(&command, g_free);
	}
	where = lattice_keymap_where_is(map, "search-room");
	g_assert_cmpstr(where, ==, "C-f");

	/* the user's keys still go over it, chords included */
	g_assert_true(lattice_keymap_bind_from_string(map, "C-f = none", &error));
	g_assert_true(lattice_keymap_bind_from_string(map, "C-c s = search-room", &error));
	g_assert_no_error(error);
	/* unbound, a single key goes on to the text again */
	g_assert_cmpint(feed_one(map, "C-f", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_clear_pointer(&command, g_free);
	g_assert_cmpint(feed_all(map, "C-c s", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "search-room");
	g_clear_pointer(&command, g_free);

	/* another profile drops none's keys, and back */
	lattice_keymap_set_profile(map, LATTICE_KEYMAP_PROFILE_EMACS);
	g_assert_cmpint(feed_one(map, "C-F", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	g_clear_pointer(&command, g_free);
	lattice_keymap_set_profile(map, LATTICE_KEYMAP_PROFILE_NONE);
	g_assert_cmpint(feed_one(map, "C-F", TRUE, &command), ==, LATTICE_KEY_RESULT_COMMAND);
	g_assert_cmpstr(command, ==, "search-all");
}

/*
 * test_dashboard_keys:
 *
 * The dashboard's and the room info's commands are bound in every
 * profile: doom's SPC d leader and SPC r w, emacs's C-c d and C-c w,
 * vim's g d and g i (the normal state only: g while typing is text).
 */
static void
test_dashboard_keys(void)
{
	static const struct
	{
		LatticeKeymapProfile  profile;
		const gchar          *keys;
		gboolean              typing;
		const gchar          *command;
	} cases[] = {
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC d d", FALSE, "dashboard" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC d a", FALSE, "widget-add" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC d e", FALSE, "dashboard-edit" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC d n", FALSE, "dashboard-next" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC d r", FALSE, "widget-refresh" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC r w", FALSE, "widget-add" },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "M-SPC d d", TRUE, "dashboard" },
		{ LATTICE_KEYMAP_PROFILE_EMACS, "C-c d", TRUE, "dashboard" },
		{ LATTICE_KEYMAP_PROFILE_EMACS, "C-c w", TRUE, "widget-add" },
		{ LATTICE_KEYMAP_PROFILE_VIM, "g d", FALSE, "dashboard" },
		{ LATTICE_KEYMAP_PROFILE_VIM, "g i", FALSE, "room-info" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(cases[i].profile);
		g_autofree gchar *command = NULL;

		g_assert_cmpint(feed_all(map, cases[i].keys, cases[i].typing, &command), ==, LATTICE_KEY_RESULT_COMMAND);
		g_assert_cmpstr(command, ==, cases[i].command);
	}

	/* vim: g d is no binding while typing */
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_VIM);
		g_autofree gchar *command = NULL;

		g_assert_cmpint(feed_one(map, "g", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/keys/names", test_names);
	g_test_add_func("/keys/fuzzy", test_fuzzy);
	g_test_add_func("/keys/doom", test_doom);
	g_test_add_func("/keys/profiles-and-overrides", test_profiles_and_overrides);
	g_test_add_func("/keys/none", test_none);
	g_test_add_func("/keys/dashboard", test_dashboard_keys);
	return g_test_run();
}
