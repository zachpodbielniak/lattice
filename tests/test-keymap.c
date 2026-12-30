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

/* The normal mode's message keys: in modal profiles, outside of text */
static void
test_message_keys(void)
{
	static const struct
	{
		LatticeKeymapProfile profile;
		gboolean             modal;
	} profiles[] = {
		{ LATTICE_KEYMAP_PROFILE_NONE, FALSE }, { LATTICE_KEYMAP_PROFILE_EMACS, FALSE },
		{ LATTICE_KEYMAP_PROFILE_DOOM, TRUE },  { LATTICE_KEYMAP_PROFILE_VIM, TRUE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(profiles); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(profiles[i].profile);
		g_autofree gchar *command = NULL;

		lattice_keymap_bind_messages(map);
		g_assert_cmpint(feed_one(map, "j", FALSE, &command), ==,
		                profiles[i].modal ? LATTICE_KEY_RESULT_COMMAND : LATTICE_KEY_RESULT_PASS);
		g_assert_cmpstr(command, ==, profiles[i].modal ? "select-next" : NULL);
		g_clear_pointer(&command, g_free);
		/* it is a letter while writing */
		g_assert_cmpint(feed_one(map, "j", TRUE, &command), ==, LATTICE_KEY_RESULT_PASS);
		g_clear_pointer(&command, g_free);
		/* the user's binding goes over it */
		g_assert_true(lattice_keymap_bind_from_string(map, "normal: j = scroll-down", NULL));
		(void)feed_one(map, "j", FALSE, &command);
		g_assert_cmpstr(command, ==, "scroll-down");
	}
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
		{ "C-L", "query" },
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

/* M-x sticker-picker has the same place in both: C-c i s, and doom's
 * leader i s; none and vim have no key for it */
static void
test_sticker_picker_keys(void)
{
	static const struct
	{
		LatticeKeymapProfile  profile;
		const gchar          *keys;
		gboolean              typing;
	} cases[] = {
		{ LATTICE_KEYMAP_PROFILE_EMACS, "C-c i s", TRUE },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "C-c i s", TRUE },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "C-c i s", FALSE },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "SPC i s", FALSE },
		{ LATTICE_KEYMAP_PROFILE_DOOM, "M-SPC i s", TRUE },
	};
	static const LatticeKeymapProfile without[] = { LATTICE_KEYMAP_PROFILE_NONE, LATTICE_KEYMAP_PROFILE_VIM };
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(cases[i].profile);
		g_autofree gchar *command = NULL;

		g_assert_cmpint(feed_all(map, cases[i].keys, cases[i].typing, &command), ==, LATTICE_KEY_RESULT_COMMAND);
		g_assert_cmpstr(command, ==, "sticker-picker");
	}
	for (i = 0; i < G_N_ELEMENTS(without); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(without[i]);
		g_autofree gchar *where = lattice_keymap_where_is(map, "sticker-picker");

		g_assert_null(where);
	}

	/* which-key names the prefix */
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
		g_autoptr(GPtrArray) next = NULL;
		g_autofree gchar *command = NULL;
		gboolean labelled = FALSE;

		g_assert_cmpint(feed_one(map, "C-c", TRUE, &command), ==, LATTICE_KEY_RESULT_PENDING);
		next = lattice_keymap_get_continuations(map, TRUE);
		for (j = 0; j < next->len; j++)
		{
			LatticeKeyHint *hint = g_ptr_array_index(next, j);

			if (strcmp(lattice_key_hint_get_key(hint), "i") == 0)
				labelled = lattice_key_hint_get_is_prefix(hint) &&
				           g_strcmp0(lattice_key_hint_get_description(hint), "+insert") == 0;
		}
		g_assert_true(labelled);
	}
}

/*
 * test_picker:
 *
 * What a key does in a picker, per profile, while its search has the
 * keyboard and while its items do.
 */
static void
test_picker(void)
{
#define P_NONE  LATTICE_KEYMAP_PROFILE_NONE
#define P_EMACS LATTICE_KEYMAP_PROFILE_EMACS
#define P_DOOM  LATTICE_KEYMAP_PROFILE_DOOM
#define P_VIM   LATTICE_KEYMAP_PROFILE_VIM
	static const struct
	{
		LatticeKeymapProfile  profile;
		gboolean              typing;
		const gchar          *key;
		LatticePickerAction   action;
	} cases[] = {
		/* none: a desktop grid; letters and Ctrl chords are the entry's */
		{ P_NONE, TRUE, "Left", LATTICE_PICKER_LEFT },
		{ P_NONE, TRUE, "Right", LATTICE_PICKER_RIGHT },
		{ P_NONE, TRUE, "Home", LATTICE_PICKER_FIRST },
		{ P_NONE, TRUE, "ESC", LATTICE_PICKER_CLOSE },
		{ P_NONE, TRUE, "j", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "q", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "/", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "SPC", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "C-n", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "C-v", LATTICE_PICKER_PASS },
		{ P_NONE, TRUE, "C-g", LATTICE_PICKER_PASS },
		/* emacs */
		{ P_EMACS, TRUE, "C-n", LATTICE_PICKER_DOWN },
		{ P_EMACS, TRUE, "C-p", LATTICE_PICKER_UP },
		{ P_EMACS, TRUE, "C-f", LATTICE_PICKER_RIGHT },
		{ P_EMACS, TRUE, "C-b", LATTICE_PICKER_LEFT },
		{ P_EMACS, TRUE, "C-v", LATTICE_PICKER_PAGE_DOWN },
		{ P_EMACS, TRUE, "M-v", LATTICE_PICKER_PAGE_UP },
		{ P_EMACS, TRUE, "M-<", LATTICE_PICKER_FIRST },
		{ P_EMACS, TRUE, "M->", LATTICE_PICKER_LAST },
		{ P_EMACS, TRUE, "C-g", LATTICE_PICKER_CLOSE },
		{ P_EMACS, TRUE, "ESC", LATTICE_PICKER_CLOSE },
		{ P_EMACS, TRUE, "j", LATTICE_PICKER_PASS },
		{ P_EMACS, TRUE, "g", LATTICE_PICKER_PASS },
		/* doom on the items: vim's motions, C-f a page */
		{ P_DOOM, FALSE, "h", LATTICE_PICKER_LEFT },
		{ P_DOOM, FALSE, "j", LATTICE_PICKER_DOWN },
		{ P_DOOM, FALSE, "k", LATTICE_PICKER_UP },
		{ P_DOOM, FALSE, "l", LATTICE_PICKER_RIGHT },
		{ P_DOOM, FALSE, "G", LATTICE_PICKER_LAST },
		{ P_DOOM, FALSE, "C-d", LATTICE_PICKER_HALF_PAGE_DOWN },
		{ P_DOOM, FALSE, "C-u", LATTICE_PICKER_HALF_PAGE_UP },
		{ P_DOOM, FALSE, "C-f", LATTICE_PICKER_PAGE_DOWN },
		{ P_DOOM, FALSE, "C-b", LATTICE_PICKER_PAGE_UP },
		{ P_DOOM, FALSE, "/", LATTICE_PICKER_SEARCH },
		{ P_DOOM, FALSE, "i", LATTICE_PICKER_SEARCH },
		{ P_DOOM, FALSE, "SPC", LATTICE_PICKER_CHOOSE },
		{ P_DOOM, FALSE, "q", LATTICE_PICKER_CLOSE },
		{ P_DOOM, FALSE, "ESC", LATTICE_PICKER_CLOSE },
		{ P_DOOM, FALSE, "C-g", LATTICE_PICKER_CLOSE },
		/* and in its search: letters type, Escape goes back */
		{ P_DOOM, TRUE, "j", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "q", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "g", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "SPC", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "Left", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "C-u", LATTICE_PICKER_PASS },
		{ P_DOOM, TRUE, "C-j", LATTICE_PICKER_DOWN },
		{ P_DOOM, TRUE, "C-k", LATTICE_PICKER_UP },
		{ P_DOOM, TRUE, "ESC", LATTICE_PICKER_BROWSE },
		{ P_DOOM, TRUE, "C-g", LATTICE_PICKER_CLOSE },
		/* vim: the same, without Emacs's chords */
		{ P_VIM, FALSE, "j", LATTICE_PICKER_DOWN },
		{ P_VIM, FALSE, "/", LATTICE_PICKER_SEARCH },
		{ P_VIM, FALSE, "q", LATTICE_PICKER_CLOSE },
		{ P_VIM, FALSE, "C-g", LATTICE_PICKER_PASS },
		{ P_VIM, FALSE, "M-<", LATTICE_PICKER_PASS },
		{ P_VIM, TRUE, "C-n", LATTICE_PICKER_DOWN },
		{ P_VIM, TRUE, "ESC", LATTICE_PICKER_BROWSE },
	};
	static const LatticeKeymapProfile all[] = { P_NONE, P_EMACS, P_DOOM, P_VIM };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(cases[i].profile);

		g_test_message("case %u: %s", i, cases[i].key);
		g_assert_cmpint(lattice_keymap_feed_picker(map, cases[i].key, cases[i].typing), ==, cases[i].action);
	}
	for (i = 0; i < G_N_ELEMENTS(all); i++)
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(all[i]);
		gboolean typing;

		/* every profile, whoever has the keyboard */
		for (typing = FALSE; typing <= TRUE; typing++)
		{
			g_autoptr(GPtrArray) hints = lattice_keymap_get_picker_hints(map, typing);

			g_assert_cmpint(lattice_keymap_feed_picker(map, "Up", typing), ==, LATTICE_PICKER_UP);
			g_assert_cmpint(lattice_keymap_feed_picker(map, "Down", typing), ==, LATTICE_PICKER_DOWN);
			g_assert_cmpint(lattice_keymap_feed_picker(map, "Page_Down", typing), ==, LATTICE_PICKER_PAGE_DOWN);
			g_assert_cmpint(lattice_keymap_feed_picker(map, "RET", typing), ==, LATTICE_PICKER_CHOOSE);
			g_assert_cmpint(lattice_keymap_feed_picker(map, "F5", typing), ==, LATTICE_PICKER_PASS);
			g_assert_cmpint(lattice_keymap_feed_picker(map, NULL, typing), ==, LATTICE_PICKER_PASS);
			g_assert_cmpuint(hints->len, >, 0);
		}
	}

	/* g g: the first; a g and another key is that key; a reset forgets it */
	{
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(P_VIM);

		g_assert_cmpint(lattice_keymap_feed_picker(map, "g", FALSE), ==, LATTICE_PICKER_PENDING);
		g_assert_cmpint(lattice_keymap_feed_picker(map, "g", FALSE), ==, LATTICE_PICKER_FIRST);
		g_assert_cmpint(lattice_keymap_feed_picker(map, "g", FALSE), ==, LATTICE_PICKER_PENDING);
		g_assert_cmpint(lattice_keymap_feed_picker(map, "j", FALSE), ==, LATTICE_PICKER_DOWN);
		g_assert_cmpint(lattice_keymap_feed_picker(map, "g", FALSE), ==, LATTICE_PICKER_PENDING);
		lattice_keymap_reset(map);
		g_assert_cmpint(lattice_keymap_feed_picker(map, "g", FALSE), ==, LATTICE_PICKER_PENDING);
	}
#undef P_NONE
#undef P_EMACS
#undef P_DOOM
#undef P_VIM
}

static void
test_describe(void)
{
	static const struct { const gchar *sequence; const gchar *shown; } cases[] = {
		{ "C-f", "Ctrl+F" }, { "C-F", "Ctrl+Shift+F" }, { "C-S-p", "Ctrl+Shift+P" }, { "C-x C-f", "Ctrl+X Ctrl+F" },
		{ "M-x", "Alt+X" }, { "SPC h b", "Space h b" }, { "F1", "F1" }, { "C--", "Ctrl+-" }, { "-", "-" },
		{ "G", "Shift+G" }, { "C-", "C-" }, { "", "" }, { NULL, "" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *shown = lattice_key_sequence_describe(cases[i].sequence);

		g_assert_cmpstr(shown, ==, cases[i].shown);
	}
}

static void
ignore_command(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)commands;
	(void)argument;
	(void)user_data;
}

/* The keys that go with what somebody types: only commands with one. */
static void
test_search_keys(void)
{
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_NONE);
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(LatticeCommands) commands = lattice_commands_new(NULL, mb, map);
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(GPtrArray) by_key = NULL;
	g_autoptr(GPtrArray) none = NULL;
	g_autoptr(GPtrArray) null = NULL;
	const LatticeCandidate *first;

	lattice_commands_register(commands, "frobnicate", "Frobnicate the gadget", ignore_command, NULL, NULL);
	lattice_commands_register(commands, "unbound", "Another gadget, without a key", ignore_command, NULL, NULL);
	lattice_keymap_bind(map, LATTICE_KEYMAP_STATE_GLOBAL, "C-M-j", "frobnicate", NULL);

	found = lattice_commands_search_keys(commands, "how do I frobnicate gadgets");
	g_assert_cmpuint(found->len, ==, 1);
	first = g_ptr_array_index(found, 0);
	g_assert_cmpstr(lattice_candidate_get_label(first), ==, "Frobnicate the gadget");
	g_assert_cmpstr(lattice_candidate_get_detail(first), ==, "frobnicate");
	g_assert_cmpstr(lattice_candidate_get_value(first), ==, "C-M-j");
	/* the key itself */
	by_key = lattice_commands_search_keys(commands, "c-m-j");
	g_assert_cmpuint(by_key->len, >, 0);
	g_assert_cmpstr(lattice_candidate_get_detail(g_ptr_array_index(by_key, 0)), ==, "frobnicate");
	g_ptr_array_unref(by_key);
	by_key = lattice_commands_search_keys(commands, "ctrl+alt+j");
	g_assert_cmpuint(by_key->len, >, 0);
	g_assert_cmpstr(lattice_candidate_get_detail(g_ptr_array_index(by_key, 0)), ==, "frobnicate");
	none = lattice_commands_search_keys(commands, "");
	g_assert_cmpuint(none->len, ==, 0);
	null = lattice_commands_search_keys(commands, NULL);
	g_assert_cmpuint(null->len, ==, 0);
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
	g_test_add_func("/keys/messages", test_message_keys);
	g_test_add_func("/keys/dashboard", test_dashboard_keys);
	g_test_add_func("/keys/sticker-picker", test_sticker_picker_keys);
	g_test_add_func("/keys/picker", test_picker);
	g_test_add_func("/keys/search", test_search_keys);
	g_test_add_func("/keys/describe", test_describe);
	return g_test_run();
}
