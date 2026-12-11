/* lattice-spell.c - spell checking for composers that draw their own text
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * composer.spellcheck for the terminal (the GTK composer uses libspelling
 * on its GtkSourceBuffer).  A thin layer over enchant-2 (SPELL=1): one
 * dictionary per checker, words found in the composer's text and the
 * misspelled ones reported as byte ranges for underlining, suggestions
 * on request.  Words the user waves through are added to the session
 * only: nothing is written to the personal word list.
 *
 * What is a word: a run of letters (with apostrophes or hyphens inside),
 * not touching a digit.  Never checked: links (scheme:// and www.),
 * @mentions, #rooms and !room ids, :shortcodes:, a /command at the start,
 * `inline code`, e-mail addresses, and words longer than
 * LATTICE_SPELL_MAX_WORD bytes.  Without enchant (SPELL=0) the checker
 * cannot be made (%LATTICE_ERROR_NOT_SUPPORTED); the API stays.
 */

#include "lattice.h"

#include <string.h>

#ifdef LATTICE_HAVE_SPELL
#include <enchant.h>
#endif

struct _LatticeSpellChecker
{
	GObject       parent_instance;

	gchar        *language;
#ifdef LATTICE_HAVE_SPELL
	EnchantBroker *broker;
	EnchantDict   *dict;
#endif
};

G_DEFINE_FINAL_TYPE(LatticeSpellChecker, lattice_spell_checker, G_TYPE_OBJECT)

static void
lattice_spell_checker_finalize(
	GObject *object
){
	LatticeSpellChecker *self;

	self = LATTICE_SPELL_CHECKER(object);
#ifdef LATTICE_HAVE_SPELL
	if (self->dict != NULL)
		enchant_broker_free_dict(self->broker, self->dict);
	if (self->broker != NULL)
		enchant_broker_free(self->broker);
#endif
	g_free(self->language);
	G_OBJECT_CLASS(lattice_spell_checker_parent_class)->finalize(object);
}

static void
lattice_spell_checker_class_init(
	LatticeSpellCheckerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_spell_checker_finalize;
}

static void
lattice_spell_checker_init(
	LatticeSpellChecker *self
){
}

/**
 * lattice_spell_is_supported:
 *
 * Returns: whether this build can spell-check (enchant-2, SPELL=1)
 */
gboolean
lattice_spell_is_supported(void)
{
#ifdef LATTICE_HAVE_SPELL
	return TRUE;
#else
	return FALSE;
#endif
}

#ifdef LATTICE_HAVE_SPELL
static void
collect_language(
	const char * const lang_tag,
	const char * const provider_name,
	const char * const provider_desc,
	const char * const provider_file,
	void              *user_data
){
	GPtrArray *langs = user_data;
	guint i;

	for (i = 0; i < langs->len; i++)
		if (g_strcmp0(langs->pdata[i], lang_tag) == 0)
			return;
	g_ptr_array_add(langs, g_strdup(lang_tag));
}
#endif

/**
 * lattice_spell_list_languages:
 *
 * The dictionaries installed on this system (e.g. `en_US`), sorted.
 *
 * Returns: (transfer full) (array zero-terminated=1): language tags,
 *   empty without enchant or without dictionaries
 */
gchar **
lattice_spell_list_languages(void)
{
	GPtrArray *langs;

	langs = g_ptr_array_new();
#ifdef LATTICE_HAVE_SPELL
	{
		EnchantBroker *broker = enchant_broker_init();

		if (broker != NULL)
		{
			enchant_broker_list_dicts(broker, collect_language, langs);
			enchant_broker_free(broker);
		}
	}
	g_ptr_array_sort(langs, (GCompareFunc)g_strcmp0);
#endif
	g_ptr_array_add(langs, NULL);
	return (gchar **)g_ptr_array_free(langs, FALSE);
}

#ifdef LATTICE_HAVE_SPELL
/* The two helpers below only feed enchant: without SPELL=1 nothing calls
 * them (and -Wunused-function would say so). */

/* `en_US.UTF-8@euro` -> `en_US`; NULL when the locale names no language. */
static gchar *
language_from_locale(void)
{
	const gchar * const *names = g_get_language_names();
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		gsize len = strcspn(names[i], ".@");

		if (len >= 2 && g_ascii_isalpha(names[i][0]) && strcmp(names[i], "C") != 0 &&
		    strncmp(names[i], "POSIX", 5) != 0)
			return g_strndup(names[i], len);
	}
	return NULL;
}

/* Language tags are letters, digits, '_' and '-': nothing else reaches enchant. */
static gboolean
language_valid(
	const gchar *tag
){
	const gchar *p;

	if (tag == NULL || *tag == '\0' || strlen(tag) > 32)
		return FALSE;
	for (p = tag; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
			return FALSE;
	return TRUE;
}
#endif /* LATTICE_HAVE_SPELL */

/**
 * lattice_spell_checker_new:
 * @language: (nullable): a dictionary tag (`en_US`, `de_DE`); %NULL
 *   follows the locale, then `en_US`
 * @error: return location for a #GError
 *
 * A checker for one language.  %LATTICE_ERROR_NOT_SUPPORTED without
 * enchant (SPELL=0), %LATTICE_ERROR_INVALID for a malformed tag,
 * %LATTICE_ERROR_NOT_FOUND when no such dictionary is installed.
 *
 * Returns: (transfer full) (nullable): the checker
 */
LatticeSpellChecker *
lattice_spell_checker_new(
	const gchar  *language,
	GError      **error
){
#ifdef LATTICE_HAVE_SPELL
	g_autoptr(LatticeSpellChecker) self = NULL;
	g_autofree gchar *wanted = NULL;

	wanted = (language != NULL) ? g_strdup(language) : language_from_locale();
	if (wanted == NULL)
		wanted = g_strdup("en_US");
	if (!language_valid(wanted))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a language tag");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_SPELL_CHECKER, NULL);
	self->broker = enchant_broker_init();
	if (self->broker == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "spell checking is not available");
		return NULL;
	}
	/*
	 * Asked for directly: enchant_broker_dict_exists() leaks inside the
	 * hunspell provider (enchant 2.8), request_dict() answers the same.
	 * The locale's language without a dictionary falls back to en_US.
	 */
	self->dict = enchant_broker_request_dict(self->broker, wanted);
	if (self->dict == NULL && language == NULL && g_strcmp0(wanted, "en_US") != 0)
	{
		g_free(wanted);
		wanted = g_strdup("en_US");
		self->dict = enchant_broker_request_dict(self->broker, wanted);
	}
	if (self->dict == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no %s dictionary is installed", wanted);
		return NULL;
	}
	self->language = g_steal_pointer(&wanted);
	return g_steal_pointer(&self);
#else
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "this build has no spell checking (SPELL=0)");
	return NULL;
#endif
}

/**
 * lattice_spell_checker_get_language:
 * @self: a #LatticeSpellChecker
 *
 * Returns: (transfer none): the dictionary's tag
 */
const gchar *
lattice_spell_checker_get_language(
	LatticeSpellChecker *self
){
	g_return_val_if_fail(LATTICE_IS_SPELL_CHECKER(self), NULL);
	return self->language;
}

/**
 * lattice_spell_checker_check_word:
 * @self: a #LatticeSpellChecker
 * @word: one word (UTF-8)
 *
 * Returns: %TRUE when @word is spelled right (or is not something to
 *   check: empty, too long, not UTF-8)
 */
gboolean
lattice_spell_checker_check_word(
	LatticeSpellChecker *self,
	const gchar         *word
){
	gsize len;

	g_return_val_if_fail(LATTICE_IS_SPELL_CHECKER(self), TRUE);
	if (word == NULL)
		return TRUE;
	len = strlen(word);
	if (len == 0 || len > LATTICE_SPELL_MAX_WORD || !g_utf8_validate(word, (gssize)len, NULL))
		return TRUE;
#ifdef LATTICE_HAVE_SPELL
	return enchant_dict_check(self->dict, word, (ssize_t)len) == 0;
#else
	return TRUE;
#endif
}

/* ── finding words ───────────────────────────────────────────────────── */

static gboolean
is_space(
	gunichar c
){
	return c == 0 || g_unichar_isspace(c);
}

/* The end of the whitespace-separated token starting at @p. */
static const gchar *
token_end(
	const gchar *p
){
	while (*p != '\0' && !is_space(g_utf8_get_char(p)))
		p = g_utf8_next_char(p);
	return p;
}

/* Whether a token is never checked (links, mentions, room ids, shortcodes, e-mail). */
static gboolean
token_skipped(
	const gchar *start,
	const gchar *end,
	gboolean     first
){
	g_autofree gchar *token = g_strndup(start, (gsize)(end - start));

	if (token[0] == '@' || token[0] == '#' || token[0] == '!' || (first && token[0] == '/'))
		return TRUE;
	if (strstr(token, "://") != NULL || g_str_has_prefix(token, "www.") || strchr(token, '@') != NULL)
		return TRUE;
	if (strlen(token) >= 3 && token[0] == ':' && strchr(token + 1, ':') != NULL)
		return TRUE;
	return FALSE;
}

static gboolean
word_char(
	gunichar c
){
	return g_unichar_isalpha(c) || g_unichar_ismark(c);
}

/**
 * lattice_spell_checker_next_misspelled:
 * @self: a #LatticeSpellChecker
 * @text: the composer's text (UTF-8)
 * @from: byte offset to start at (on a character boundary)
 * @start: (out): byte offset of the misspelled word
 * @end: (out): byte offset just past it
 *
 * Finds the next misspelled word at or after @from.  Links, @mentions,
 * #rooms, :shortcodes:, a /command at the start, `inline code`, e-mail
 * addresses, words touching digits and overlong words are skipped.
 * Call again from @end for the next one.
 *
 * Returns: %TRUE when one was found
 */
gboolean
lattice_spell_checker_next_misspelled(
	LatticeSpellChecker *self,
	const gchar         *text,
	gsize                from,
	gsize               *start,
	gsize               *end
){
	const gchar *p;
	const gchar *tok_start;
	const gchar *tok_end;
	gboolean in_code;
	gsize len;

	g_return_val_if_fail(LATTICE_IS_SPELL_CHECKER(self), FALSE);
	if (text == NULL)
		return FALSE;
	len = strlen(text);
	if (from >= len || !g_utf8_validate(text, (gssize)len, NULL))
		return FALSE;

	/* inline code: count the backticks before @from */
	in_code = FALSE;
	for (p = text; p < text + from; p++)
		if (*p == '`')
			in_code = !in_code;

	p = text + from;
	while (*p != '\0')
	{
		gunichar c = g_utf8_get_char(p);

		if (c == '`')
		{
			in_code = !in_code;
			p++;
			continue;
		}
		if (in_code || is_space(c))
		{
			p = g_utf8_next_char(p);
			continue;
		}
		/* a whole token to judge: the one around p */
		tok_start = p;
		while (tok_start > text)
		{
			const gchar *prev = g_utf8_prev_char(tok_start);

			if (is_space(g_utf8_get_char(prev)))
				break;
			tok_start = prev;
		}
		tok_end = token_end(p);
		if (token_skipped(tok_start, tok_end, tok_start == text))
		{
			p = tok_end;
			continue;
		}
		if (!word_char(c))
		{
			p = g_utf8_next_char(p);
			continue;
		}

		/* a word: letters with inner apostrophes or hyphens */
		{
			const gchar *w = p;
			const gchar *q = p;
			gboolean digits = FALSE;

			while (*q != '\0')
			{
				gunichar d = g_utf8_get_char(q);

				if (word_char(d))
					q = g_utf8_next_char(q);
				else if ((d == '\'' || d == 0x2019 || d == '-') && word_char(g_utf8_get_char(g_utf8_next_char(q))))
					q = g_utf8_next_char(q);
				else
				{
					digits = g_unichar_isdigit(d) || d == '_';
					break;
				}
			}
			if (w > text && (g_unichar_isdigit(g_utf8_get_char(g_utf8_prev_char(w))) ||
			                 g_utf8_get_char(g_utf8_prev_char(w)) == '_'))
				digits = TRUE;
			p = q;
			if (digits || (gsize)(q - w) > LATTICE_SPELL_MAX_WORD)
				continue;
			{
				g_autofree gchar *word = g_strndup(w, (gsize)(q - w));

				if (!lattice_spell_checker_check_word(self, word))
				{
					*start = (gsize)(w - text);
					*end = (gsize)(q - text);
					return TRUE;
				}
			}
		}
	}
	return FALSE;
}

/**
 * lattice_spell_checker_suggest:
 * @self: a #LatticeSpellChecker
 * @word: a misspelled word
 *
 * Returns: (transfer full) (array zero-terminated=1): at most
 *   %LATTICE_SPELL_MAX_SUGGESTIONS replacements, best first (empty when
 *   there are none)
 */
gchar **
lattice_spell_checker_suggest(
	LatticeSpellChecker *self,
	const gchar         *word
){
	GPtrArray *out;
	gsize len;

	g_return_val_if_fail(LATTICE_IS_SPELL_CHECKER(self), NULL);
	out = g_ptr_array_new();
	len = (word != NULL) ? strlen(word) : 0;
#ifdef LATTICE_HAVE_SPELL
	if (len > 0 && len <= LATTICE_SPELL_MAX_WORD && g_utf8_validate(word, (gssize)len, NULL))
	{
		size_t n = 0;
		char **list = enchant_dict_suggest(self->dict, word, (ssize_t)len, &n);
		size_t i;

		for (i = 0; list != NULL && i < n && out->len < LATTICE_SPELL_MAX_SUGGESTIONS; i++)
			if (list[i] != NULL && g_utf8_validate(list[i], -1, NULL))
				g_ptr_array_add(out, g_strdup(list[i]));
		if (list != NULL)
			enchant_dict_free_string_list(self->dict, list);
	}
#else
	(void)len;
#endif
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * lattice_spell_checker_ignore_word:
 * @self: a #LatticeSpellChecker
 * @word: a word to accept
 *
 * Accepts @word for the rest of this checker's life.  Nothing is written
 * to the personal word list.
 */
void
lattice_spell_checker_ignore_word(
	LatticeSpellChecker *self,
	const gchar         *word
){
	gsize len;

	g_return_if_fail(LATTICE_IS_SPELL_CHECKER(self));
	len = (word != NULL) ? strlen(word) : 0;
	if (len == 0 || len > LATTICE_SPELL_MAX_WORD || !g_utf8_validate(word, (gssize)len, NULL))
		return;
#ifdef LATTICE_HAVE_SPELL
	enchant_dict_add_to_session(self->dict, word, (ssize_t)len);
#endif
}

/* ── made off the main loop ─────────────────────────────────────────── */

static void
new_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GError *error = NULL;
	LatticeSpellChecker *checker;

	(void)source;
	(void)cancellable;
	checker = lattice_spell_checker_new(data, &error);
	if (checker == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, checker, g_object_unref);
}

/**
 * lattice_spell_checker_new_async:
 * @language: (nullable): a dictionary tag; %NULL follows the locale
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the checker
 * @user_data: data for @callback
 *
 * lattice_spell_checker_new() on a worker thread: opening the enchant
 * broker and loading a dictionary reads files a frontend never waits for
 * on its UI thread.
 */
void
lattice_spell_checker_new_async(
	const gchar         *language,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_spell_checker_new_async);
	g_task_set_task_data(task, g_strdup(language), g_free);
	g_task_run_in_thread(task, new_thread);
}

/**
 * lattice_spell_checker_new_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the checker
 */
LatticeSpellChecker *
lattice_spell_checker_new_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
