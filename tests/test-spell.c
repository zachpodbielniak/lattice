/* test-spell.c - LatticeSpellChecker (enchant-2) for the terminal composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Uses an installed en_US (else en_GB) dictionary; skipped without
 * enchant (SPELL=0) or without either dictionary.
 *
 *   - /spell/words: right and wrong words, suggestions, ignoring a word
 *     for the session (nothing written to the personal word list)
 *   - /spell/ranges: byte ranges of misspelled words in a message,
 *     multi-byte text, and everything never checked (links, mentions,
 *     rooms, shortcodes, a leading /command, inline code, e-mail,
 *     words with digits, overlong words)
 *   - /spell/refusals: malformed language tags, a missing dictionary,
 *     hostile input (not UTF-8, empty, offsets past the end)
 */

#include <lattice.h>
#include <string.h>

static LatticeSpellChecker *
english(void)
{
	LatticeSpellChecker *checker;

	if (!lattice_spell_is_supported())
		return NULL;
	checker = lattice_spell_checker_new("en_US", NULL);
	if (checker == NULL)
		checker = lattice_spell_checker_new("en_GB", NULL);
	return checker;
}

/* Every misspelled word of @text, as "word,word". */
static gchar *
misspelled(
	LatticeSpellChecker *checker,
	const gchar         *text
){
	GString *out = g_string_new(NULL);
	gsize from = 0;
	gsize start;
	gsize end;

	while (lattice_spell_checker_next_misspelled(checker, text, from, &start, &end))
	{
		if (out->len > 0)
			g_string_append_c(out, ',');
		g_string_append_len(out, text + start, (gssize)(end - start));
		from = end;
	}
	return g_string_free(out, FALSE);
}

static void
test_words(void)
{
	g_autoptr(LatticeSpellChecker) checker = english();
	g_auto(GStrv) suggestions = NULL;
	g_autoptr(GString) files = g_string_new(NULL);
	guint i;
	gboolean found = FALSE;

	if (checker == NULL)
	{
		g_test_skip("no enchant or no English dictionary");
		return;
	}
	g_assert_true(g_str_has_prefix(lattice_spell_checker_get_language(checker), "en_"));
	g_assert_true(lattice_spell_checker_check_word(checker, "message"));
	g_assert_false(lattice_spell_checker_check_word(checker, "mesage"));
	suggestions = lattice_spell_checker_suggest(checker, "mesage");
	g_assert_nonnull(suggestions);
	g_assert_cmpuint(g_strv_length(suggestions), <=, LATTICE_SPELL_MAX_SUGGESTIONS);
	for (i = 0; suggestions[i] != NULL; i++)
		if (strcmp(suggestions[i], "message") == 0)
			found = TRUE;
	g_assert_true(found);

	/* ignored for the session only */
	g_assert_false(lattice_spell_checker_check_word(checker, "latticey"));
	lattice_spell_checker_ignore_word(checker, "latticey");
	g_assert_true(lattice_spell_checker_check_word(checker, "latticey"));
	{
		g_autoptr(LatticeSpellChecker) other = english();

		g_assert_false(lattice_spell_checker_check_word(other, "latticey"));
	}
}

static void
test_ranges(void)
{
	g_autoptr(LatticeSpellChecker) checker = english();
	g_autofree gchar *found = NULL;
	gsize start;
	gsize end;
	const gchar *text = "Thsi is a mesage";

	if (checker == NULL)
	{
		g_test_skip("no enchant or no English dictionary");
		return;
	}
	g_assert_true(lattice_spell_checker_next_misspelled(checker, text, 0, &start, &end));
	g_assert_cmpuint(start, ==, 0);
	g_assert_cmpuint(end, ==, 4);
	g_assert_true(lattice_spell_checker_next_misspelled(checker, text, end, &start, &end));
	g_assert_cmpuint(start, ==, 10);
	g_assert_cmpuint(end, ==, 16);
	g_assert_false(lattice_spell_checker_next_misspelled(checker, text, end, &start, &end));

	/* byte offsets after multi-byte text; inner apostrophes are one word */
	found = misspelled(checker, "\xe2\x9c\xa8 hello don't wrongg");
	g_assert_cmpstr(found, ==, "wrongg");
	g_clear_pointer(&found, g_free);
	g_assert_true(lattice_spell_checker_next_misspelled(checker, "\xe2\x9c\xa8 wrongg", 0, &start, &end));
	g_assert_cmpuint(start, ==, 4);
	g_assert_cmpuint(end, ==, 10);

	/* never checked */
	found = misspelled(checker, "/notfy xyzzq https://exmaple.org/pathh www.exmaple.org @alicce:srv #roomm:srv "
	                            "!abcdefg:srv :smilee: `codde blok` someone@exmaple.org h4ck abc123defg "
	                            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa wrongg");
	g_assert_cmpstr(found, ==, "xyzzq,wrongg");
	g_clear_pointer(&found, g_free);
	/* a /command only counts at the start: later, a slash is just text */
	found = misspelled(checker, "see /notfy");
	g_assert_cmpstr(found, ==, "notfy");
	g_clear_pointer(&found, g_free);
	/* starting inside inline code keeps it skipped */
	g_assert_false(lattice_spell_checker_next_misspelled(checker, "`codde blokk`", 2, &start, &end));
}

static void
test_refusals(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeSpellChecker) checker = NULL;
	g_auto(GStrv) langs = lattice_spell_list_languages();
	gsize start;
	gsize end;

	g_assert_nonnull(langs);
	if (!lattice_spell_is_supported())
	{
		g_assert_null(lattice_spell_checker_new("en_US", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		return;
	}
	g_assert_null(lattice_spell_checker_new("en_US; rm -rf", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_spell_checker_new("", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_spell_checker_new("../../etc/passwd", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_null(lattice_spell_checker_new("zz_QQ", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	checker = english();
	if (checker == NULL)
		return;
	g_assert_true(lattice_spell_checker_check_word(checker, "\xff\xfe"));
	g_assert_true(lattice_spell_checker_check_word(checker, ""));
	g_assert_false(lattice_spell_checker_next_misspelled(checker, "wrongg \xff", 0, &start, &end));
	g_assert_false(lattice_spell_checker_next_misspelled(checker, "wrongg", 100, &start, &end));
	g_assert_false(lattice_spell_checker_next_misspelled(checker, NULL, 0, &start, &end));
	{
		g_auto(GStrv) none = lattice_spell_checker_suggest(checker, "\xff\xfe");

		g_assert_cmpuint(g_strv_length(none), ==, 0);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/spell/words", test_words);
	g_test_add_func("/spell/ranges", test_ranges);
	g_test_add_func("/spell/refusals", test_refusals);
	return g_test_run();
}
