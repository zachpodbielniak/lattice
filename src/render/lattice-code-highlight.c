/* lattice-code-highlight.c - syntax highlighting for code blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A fenced code block that names its language (```c, which arrives as
 * <pre><code class="language-c">) is split into tokens, and every frontend
 * colours them from the theme (LatticeRenderStyle: GTK through Pango
 * markup, the terminal through its colour pairs, the browser through
 * classes).  This is a small table-driven lexer, not a parser: per
 * language, its comments, strings, keywords, types and constants, and a
 * few rules (an identifier before "(" is a function, a capitalised one a
 * type where that is the convention, a key before ":" in JSON and YAML).
 * Good enough to read code at a glance; never wrong in a way that hides
 * text: everything it does not recognise stays plain.
 *
 * The input is untrusted message text.  The lexer only looks at bytes, so
 * multi-byte UTF-8 passes through as identifier or plain bytes and every
 * span starts and ends on a character boundary (token edges are always
 * at ASCII bytes or the ends of the block); at most
 * LATTICE_CODE_HIGHLIGHT_MAX_BYTES are looked at.
 */

#include "lattice.h"
#include "render/lattice-code-highlight-private.h"

#include <string.h>

/* What a language looks like. */
typedef enum
{
	MODE_CODE,      /* the general lexer below */
	MODE_MARKUP,    /* HTML and XML: tags, attributes, comments */
	MODE_DIFF       /* a unified diff: lines by their first character */
} Mode;

typedef struct
{
	const gchar         *names;            /* aliases, space-separated */
	Mode                 mode;
	const gchar * const *line_comments;    /* NULL-terminated */
	const gchar         *block_open;       /* or NULL */
	const gchar         *block_close;
	const gchar         *quotes;           /* string delimiters */
	gboolean             triple_quotes;    /* Python's """ and ''' */
	gboolean             hash_preproc;     /* C's #include at a line's start */
	gboolean             capital_types;    /* Capitalised identifiers are types */
	gboolean             dollar_vars;      /* $var (shell, PHP, Perl) */
	gboolean             keys;             /* "key": / key: is a key (JSON, YAML, TOML) */
	gboolean             lisp;             /* (name ...): name is the function */
	gboolean             dash_words;       /* identifiers may hold '-' (Lisp, CSS) */
	gboolean             case_insensitive; /* SQL */
	const gchar         *keywords;         /* space-separated */
	const gchar         *types;
	const gchar         *constants;
} Language;

static const gchar * const slashes[] = { "//", NULL };
static const gchar * const hashes[] = { "#", NULL };
static const gchar * const dashes[] = { "--", NULL };
static const gchar * const semis[] = { ";", NULL };
static const gchar * const hash_semi[] = { "#", ";", NULL };
static const gchar * const none[] = { NULL };

static const Language languages[] = {
	{ "c h", MODE_CODE, slashes, "/*", "*/", "\"'", FALSE, TRUE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "auto break case const continue default do else enum extern for goto if inline register restrict return "
	  "sizeof static struct switch typedef union volatile while _Static_assert _Generic",
	  "void char short int long float double signed unsigned _Bool bool size_t ssize_t gsize gssize gint guint "
	  "gint64 guint64 gint32 guint32 gint16 guint16 gint8 guint8 gchar guchar gboolean gpointer gconstpointer "
	  "gdouble gfloat glong gulong int8_t int16_t int32_t int64_t uint8_t uint16_t uint32_t uint64_t FILE",
	  "NULL TRUE FALSE true false" },
	{ "cpp c++ cc cxx hpp", MODE_CODE, slashes, "/*", "*/", "\"'", FALSE, TRUE, TRUE, FALSE, FALSE, FALSE, FALSE,
	  FALSE,
	  "alignas alignof auto break case catch class concept const consteval constexpr const_cast continue "
	  "co_await co_return co_yield decltype default delete do dynamic_cast else enum explicit export extern final "
	  "for friend goto if inline mutable namespace new noexcept operator override private protected public "
	  "reinterpret_cast requires return sizeof static static_assert static_cast struct switch template this "
	  "throw try typedef typeid typename union using virtual volatile while",
	  "void char short int long float double signed unsigned bool size_t wchar_t char8_t char16_t char32_t "
	  "string vector map set unique_ptr shared_ptr",
	  "nullptr NULL true false" },
	{ "python py python3", MODE_CODE, hashes, NULL, NULL, "\"'", TRUE, FALSE, TRUE, FALSE, FALSE, FALSE, FALSE,
	  FALSE,
	  "and as assert async await break class continue def del elif else except finally for from global if "
	  "import in is lambda match case nonlocal not or pass raise return try while with yield",
	  "int float str bytes bool list dict set tuple object type complex frozenset bytearray",
	  "None True False self cls" },
	{ "bash sh shell zsh ksh console shellsession", MODE_CODE, hashes, NULL, NULL, "\"'`", FALSE, FALSE, FALSE,
	  TRUE, FALSE, FALSE, TRUE, FALSE,
	  "if then else elif fi case esac for while until do done in function select time return local export "
	  "readonly declare unset shift break continue exit source alias set trap eval exec",
	  "",
	  "true false" },
	{ "javascript js jsx mjs typescript ts tsx", MODE_CODE, slashes, "/*", "*/", "\"'`", FALSE, FALSE, TRUE, FALSE,
	  FALSE, FALSE, FALSE, FALSE,
	  "abstract as async await break case catch class const continue debugger default delete do else enum "
	  "export extends finally for from function get if implements import in instanceof interface let new of "
	  "package private protected public readonly return set static super switch this throw try type typeof var "
	  "void while with yield",
	  "string number boolean any unknown never object symbol bigint",
	  "null undefined true false NaN Infinity" },
	{ "rust rs", MODE_CODE, slashes, "/*", "*/", "\"", FALSE, FALSE, TRUE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "as async await break const continue crate dyn else enum extern fn for if impl in let loop match mod move "
	  "mut pub ref return self static struct super trait type unsafe use where while",
	  "i8 i16 i32 i64 i128 isize u8 u16 u32 u64 u128 usize f32 f64 bool char str String Vec Option Result Box",
	  "true false None Some Ok Err Self" },
	/* Tallow (deps/tallow; lattice's suet plugins): block comments only
	 * (`//` is not Tallow), "..." strings with ${} and '...' chars,
	 * Capitalised names are types; the words are tallowc's own
	 * (compiler/tallowc/ide.tlw: keyword_list, prim_list, builtin_fn_list) */
	{ "tallow tlw", MODE_CODE, none, "/*", "*/", "\"'", FALSE, FALSE, TRUE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "module import as extern fn type struct let var return if else match while for in break continue own "
	  "borrow move inline is pure async await iface impl unsafe test prop where otherwise uses requires ensures "
	  "decreases invariant panic exit assert fail block take replace",
	  "i8 i16 i32 i64 u8 u16 u32 u64 int f32 f64 str bool GError",
	  "true false none some ok err self" },
	{ "go golang", MODE_CODE, slashes, "/*", "*/", "\"'`", FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "break case chan const continue default defer else fallthrough for func go goto if import interface map "
	  "package range return select struct switch type var",
	  "bool byte complex64 complex128 error float32 float64 int int8 int16 int32 int64 rune string uint uint8 "
	  "uint16 uint32 uint64 uintptr any",
	  "true false nil iota" },
	{ "java kotlin kt scala csharp cs c# swift dart", MODE_CODE, slashes, "/*", "*/", "\"'", FALSE, FALSE, TRUE,
	  FALSE, FALSE, FALSE, FALSE, FALSE,
	  "abstract assert break case catch class const continue default do else enum extends final finally for "
	  "goto if implements import instanceof interface native new package private protected public return "
	  "static super switch synchronized this throw throws transient try void volatile while fun val var when "
	  "object override open data sealed suspend namespace using struct internal readonly async await func let "
	  "guard defer protocol extension init deinit in is as",
	  "int long short byte char boolean float double string bool var dynamic Int Long String Boolean Double",
	  "null true false nil" },
	{ "haskell hs", MODE_CODE, dashes, "{-", "-}", "\"'", FALSE, FALSE, TRUE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "case class data default deriving do else foreign if import in infix infixl infixr instance let module "
	  "newtype of then type where forall qualified as hiding",
	  "",
	  "True False Nothing Just Left Right" },
	{ "lisp elisp emacs-lisp el scheme scm clojure clj racket commonlisp", MODE_CODE, semis, NULL, NULL, "\"",
	  FALSE, FALSE, FALSE, FALSE, FALSE, TRUE, TRUE, FALSE,
	  "defun defmacro defvar defcustom defconst defgroup defface lambda let let* if when unless cond progn "
	  "setq setf and or not quote require provide define defn fn loop while dolist dotimes condition-case "
	  "save-excursion with-current-buffer interactive",
	  "",
	  "nil t #t #f true false" },
	{ "lua", MODE_CODE, dashes, "--[[", "]]", "\"'", FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "and break do else elseif end for function goto if in local not or repeat return then until while",
	  "",
	  "nil true false self" },
	{ "ruby rb", MODE_CODE, hashes, "=begin", "=end", "\"'`", FALSE, FALSE, TRUE, FALSE, FALSE, FALSE, FALSE,
	  FALSE,
	  "alias and begin break case class def defined? do else elsif end ensure for if in module next not or redo "
	  "rescue retry return self super then undef unless until when while yield require attr_accessor",
	  "",
	  "nil true false" },
	{ "php", MODE_CODE, slashes, "/*", "*/", "\"'", FALSE, FALSE, TRUE, TRUE, FALSE, FALSE, FALSE, FALSE,
	  "abstract as break case catch class const continue declare default do echo else elseif extends final "
	  "finally fn for foreach function global if implements include interface match namespace new private "
	  "protected public require return static switch throw trait try use var while yield",
	  "int float string bool array object mixed void",
	  "null true false" },
	{ "sql postgresql postgres mysql sqlite psql", MODE_CODE, dashes, "/*", "*/", "'\"", FALSE, FALSE, FALSE, FALSE,
	  FALSE, FALSE, FALSE, TRUE,
	  "select from where and or not insert into values update set delete create table drop alter add column "
	  "index primary key foreign references join left right inner outer full on group by order having limit "
	  "offset as distinct union all case when then else end exists in is like between returning with begin "
	  "commit rollback transaction view trigger function returns language if replace default constraint unique "
	  "check cascade grant revoke",
	  "int integer bigint smallint serial bigserial text varchar char boolean bool real double numeric decimal "
	  "date time timestamp timestamptz interval json jsonb uuid bytea blob",
	  "null true false" },
	{ "json jsonc json5", MODE_CODE, slashes, "/*", "*/", "\"", FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, FALSE,
	  FALSE, "", "", "null true false" },
	{ "yaml yml", MODE_CODE, hashes, NULL, NULL, "\"'", FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, TRUE, FALSE,
	  "", "", "null true false yes no on off ~" },
	{ "toml ini conf cfg desktop systemd", MODE_CODE, hash_semi, NULL, NULL, "\"'", TRUE, FALSE, FALSE, FALSE, TRUE,
	  FALSE, TRUE, FALSE, "", "", "true false" },
	{ "css scss less", MODE_CODE, slashes, "/*", "*/", "\"'", FALSE, FALSE, FALSE, FALSE, TRUE, FALSE, TRUE, FALSE,
	  "@media @import @font-face @keyframes @define-color !important",
	  "",
	  "inherit initial unset none auto transparent" },
	{ "makefile make mk", MODE_CODE, hashes, NULL, NULL, "\"'", FALSE, FALSE, FALSE, TRUE, FALSE, FALSE, TRUE,
	  FALSE,
	  "ifeq ifneq ifdef ifndef else endif include define endef export override .PHONY",
	  "", "" },
	{ "containerfile dockerfile docker", MODE_CODE, hashes, NULL, NULL, "\"'", FALSE, FALSE, FALSE, TRUE, FALSE,
	  FALSE, FALSE, TRUE,
	  "from run cmd label expose env add copy entrypoint volume user workdir arg onbuild stopsignal healthcheck "
	  "shell as",
	  "", "" },
	{ "html htm xml svg xhtml", MODE_MARKUP, none, "<!--", "-->", "\"'", FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  FALSE, FALSE, "", "", "" },
	{ "diff patch udiff", MODE_DIFF, none, NULL, NULL, "", FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE,
	  "", "", "" },
};

/* The language @name names (an alias, any case), or NULL. */
static const Language *
find_language(
	const gchar *name
){
	g_autofree gchar *lower = NULL;
	guint i;

	if (name == NULL || *name == '\0' || strlen(name) > 32)
		return NULL;
	lower = g_ascii_strdown(name, -1);
	for (i = 0; i < G_N_ELEMENTS(languages); i++)
	{
		g_auto(GStrv) aliases = g_strsplit(languages[i].names, " ", -1);

		if (g_strv_contains((const gchar * const *)aliases, lower))
			return &languages[i];
	}
	return NULL;
}

/*
 * lattice_code_language_known:
 *
 * Whether a code block in @language is highlighted.
 */
gboolean
lattice_code_language_known(
	const gchar *language
){
	return find_language(language) != NULL;
}

/* The CSS class of a token, for HTML ("hl-keyword"), or NULL for none. */
const gchar *
lattice_code_token_class(
	guint token
){
	switch (token)
	{
	case LATTICE_CODE_TOKEN_KEYWORD:  return "hl-keyword";
	case LATTICE_CODE_TOKEN_TYPE:     return "hl-type";
	case LATTICE_CODE_TOKEN_FUNCTION: return "hl-function";
	case LATTICE_CODE_TOKEN_STRING:   return "hl-string";
	case LATTICE_CODE_TOKEN_NUMBER:   return "hl-number";
	case LATTICE_CODE_TOKEN_CONSTANT: return "hl-constant";
	case LATTICE_CODE_TOKEN_COMMENT:  return "hl-comment";
	case LATTICE_CODE_TOKEN_PREPROC:  return "hl-preproc";
	default:                          return NULL;
	}
}

/* ── the lexer ───────────────────────────────────────────────────────── */

typedef struct
{
	const Language *lang;
	const gchar    *text;
	gsize           len;
	GArray         *spans;
} Lexer;

static void
emit(
	Lexer *lx,
	gsize  start,
	gsize  end,
	guint  token
){
	LatticeCodeSpan span;

	if (end <= start || token == LATTICE_CODE_TOKEN_NONE || lx->spans->len >= LATTICE_CODE_HIGHLIGHT_MAX_SPANS)
		return;
	span.start = start;
	span.end = end;
	span.token = token;
	g_array_append_val(lx->spans, span);
}

static gboolean
starts(
	Lexer       *lx,
	gsize        i,
	const gchar *with
){
	gsize n = strlen(with);

	return with != NULL && n > 0 && i + n <= lx->len && memcmp(lx->text + i, with, n) == 0;
}

/* Whether the word [start, end) is in @list (space-separated). */
static gboolean
in_list(
	const gchar *list,
	const gchar *word,
	gsize        n,
	gboolean     ci
){
	const gchar *p = list;

	while (p != NULL && *p != '\0')
	{
		const gchar *space = strchr(p, ' ');
		gsize len = (space != NULL) ? (gsize)(space - p) : strlen(p);

		if (len == n && (ci ? g_ascii_strncasecmp(p, word, n) == 0 : strncmp(p, word, n) == 0))
			return TRUE;
		p = (space != NULL) ? space + 1 : NULL;
	}
	return FALSE;
}

static gboolean
is_word_start(
	Lexer *lx,
	guchar c
){
	return g_ascii_isalpha(c) || c == '_' || c >= 0x80 || (lx->lang->lisp && strchr("*+!?<>=/:&%", c) != NULL);
}

static gboolean
is_word(
	Lexer *lx,
	guchar c
){
	return g_ascii_isalnum(c) || c == '_' || c >= 0x80 || (lx->lang->dash_words && c == '-') ||
	       (lx->lang->lisp && strchr("*+!?<>=/:&%.", c) != NULL);
}

/* The first character after @i that is not a space or tab, or 0. */
static gchar
next_visible(
	Lexer *lx,
	gsize  i
){
	while (i < lx->len && (lx->text[i] == ' ' || lx->text[i] == '\t'))
		i++;
	return i < lx->len ? lx->text[i] : '\0';
}

/* Whether @i is the first visible character of its line. */
static gboolean
line_start(
	Lexer *lx,
	gsize  i
){
	while (i > 0 && (lx->text[i - 1] == ' ' || lx->text[i - 1] == '\t'))
		i--;
	return i == 0 || lx->text[i - 1] == '\n';
}

/* A string from the quote at @i; returns where it ends. */
static gsize
lex_string(
	Lexer *lx,
	gsize  i
){
	gchar q = lx->text[i];
	gboolean triple = lx->lang->triple_quotes && i + 2 < lx->len && lx->text[i + 1] == q && lx->text[i + 2] == q;
	gsize j = i + (triple ? 3 : 1);

	while (j < lx->len)
	{
		if (lx->text[j] == '\\' && q != '`' && j + 1 < lx->len)
		{
			j += 2;
			continue;
		}
		if (triple && j + 2 < lx->len && lx->text[j] == q && lx->text[j + 1] == q && lx->text[j + 2] == q)
			return j + 3;
		if (!triple && lx->text[j] == q)
			return j + 1;
		/* a plain string ends at its line (an unclosed quote is not the
		 * rest of the block) */
		if (!triple && q != '`' && lx->text[j] == '\n')
			return j;
		j++;
	}
	return lx->len;
}

static void
lex_code(
	Lexer *lx
){
	const Language *lang = lx->lang;
	gsize i = 0;

	while (i < lx->len)
	{
		guchar c = (guchar)lx->text[i];
		guint k;
		gboolean done = FALSE;

		/* block comments */
		if (lang->block_open != NULL && starts(lx, i, lang->block_open))
		{
			gsize from = i + strlen(lang->block_open);
			const gchar *close = g_strstr_len(lx->text + from, (gssize)(lx->len - from), lang->block_close);
			gsize end = (close != NULL) ? (gsize)(close - lx->text) + strlen(lang->block_close) : lx->len;

			emit(lx, i, end, LATTICE_CODE_TOKEN_COMMENT);
			i = end;
			continue;
		}
		/* line comments (a shell "#" only after a space or a line's start) */
		for (k = 0; lang->line_comments[k] != NULL && !done; k++)
		{
			if (!starts(lx, i, lang->line_comments[k]))
				continue;
			if (lang->dollar_vars && c == '#' && i > 0 && !g_ascii_isspace(lx->text[i - 1]))
				continue;
			if (lang->hash_preproc && c == '#')
				continue;
			{
				const gchar *nl = memchr(lx->text + i, '\n', lx->len - i);
				gsize end = (nl != NULL) ? (gsize)(nl - lx->text) : lx->len;

				emit(lx, i, end, LATTICE_CODE_TOKEN_COMMENT);
				i = end;
				done = TRUE;
			}
		}
		if (done)
			continue;
		/* C preprocessor lines */
		if (lang->hash_preproc && c == '#' && line_start(lx, i))
		{
			const gchar *nl = memchr(lx->text + i, '\n', lx->len - i);
			gsize end = (nl != NULL) ? (gsize)(nl - lx->text) : lx->len;

			emit(lx, i, end, LATTICE_CODE_TOKEN_PREPROC);
			i = end;
			continue;
		}
		/* strings, and a string that is a key ("name": in JSON) */
		if (c != 0 && strchr(lang->quotes, c) != NULL)
		{
			gsize end = lex_string(lx, i);

			emit(lx, i, end, (lang->keys && next_visible(lx, end) == ':') ? LATTICE_CODE_TOKEN_KEYWORD
			                                                             : LATTICE_CODE_TOKEN_STRING);
			i = end;
			continue;
		}
		/* numbers */
		if (g_ascii_isdigit(c) && (i == 0 || !is_word(lx, (guchar)lx->text[i - 1])))
		{
			gsize end = i + 1;

			while (end < lx->len && (g_ascii_isalnum(lx->text[end]) || lx->text[end] == '_' ||
			                         (lx->text[end] == '.' && end + 1 < lx->len &&
			                          g_ascii_isdigit(lx->text[end + 1]))))
				end++;
			emit(lx, i, end, LATTICE_CODE_TOKEN_NUMBER);
			i = end;
			continue;
		}
		/* $variables */
		if (lang->dollar_vars && c == '$' && i + 1 < lx->len &&
		    (is_word_start(lx, (guchar)lx->text[i + 1]) || lx->text[i + 1] == '{' ||
		     g_ascii_isdigit(lx->text[i + 1]) || strchr("@#?*!$", lx->text[i + 1]) != NULL))
		{
			gsize end = i + 1;

			if (lx->text[end] == '{')
			{
				const gchar *close = memchr(lx->text + end, '}', lx->len - end);

				end = (close != NULL) ? (gsize)(close - lx->text) + 1 : lx->len;
			}
			else if (!is_word(lx, (guchar)lx->text[end]))
				end++;
			else
				while (end < lx->len && is_word(lx, (guchar)lx->text[end]))
					end++;
			emit(lx, i, end, LATTICE_CODE_TOKEN_CONSTANT);
			i = end;
			continue;
		}
		/* Python and Java decorators / annotations */
		if (c == '@' && i + 1 < lx->len && g_ascii_isalpha(lx->text[i + 1]) && !lang->keys)
		{
			gsize end = i + 1;

			while (end < lx->len && (is_word(lx, (guchar)lx->text[end]) || lx->text[end] == '.'))
				end++;
			/* CSS at-rules are keywords, the rest decorators */
			emit(lx, i, end, in_list(lang->keywords, lx->text + i, end - i, FALSE) ? LATTICE_CODE_TOKEN_KEYWORD
			                                                                         : LATTICE_CODE_TOKEN_PREPROC);
			i = end;
			continue;
		}
		/* words */
		if (is_word_start(lx, c))
		{
			gsize end = i + 1;
			const gchar *w = lx->text + i;
			gsize n;
			guint token = LATTICE_CODE_TOKEN_NONE;

			while (end < lx->len && is_word(lx, (guchar)lx->text[end]))
				end++;
			n = end - i;
			if (lang->lisp && i > 0 && lx->text[i - 1] == '(' &&
			    !in_list(lang->keywords, w, n, FALSE))
				token = LATTICE_CODE_TOKEN_FUNCTION;
			else if (in_list(lang->keywords, w, n, lang->case_insensitive))
				token = LATTICE_CODE_TOKEN_KEYWORD;
			else if (in_list(lang->types, w, n, lang->case_insensitive))
				token = LATTICE_CODE_TOKEN_TYPE;
			else if (in_list(lang->constants, w, n, lang->case_insensitive))
				token = LATTICE_CODE_TOKEN_CONSTANT;
			else if (lang->keys && next_visible(lx, end) == ':' && line_start(lx, i))
				token = LATTICE_CODE_TOKEN_KEYWORD;
			else if (lang->keys && next_visible(lx, end) == '=' && line_start(lx, i))
				token = LATTICE_CODE_TOKEN_KEYWORD;
			else if (!lang->lisp && !lang->keys && next_visible(lx, end) == '(')
				token = LATTICE_CODE_TOKEN_FUNCTION;
			else if (lang->capital_types && g_ascii_isupper(c) && n > 1)
				token = LATTICE_CODE_TOKEN_TYPE;
			emit(lx, i, end, token);
			i = end;
			continue;
		}
		/* anything else: skip one whole character */
		i += (c >= 0x80) ? (gsize)(g_utf8_next_char(lx->text + i) - (lx->text + i)) : 1;
		if (i > lx->len)
			i = lx->len;
	}
}

/* HTML and XML: comments, tag names, attribute names, values. */
static void
lex_markup(
	Lexer *lx
){
	gsize i = 0;

	while (i < lx->len)
	{
		if (starts(lx, i, "<!--"))
		{
			const gchar *close = g_strstr_len(lx->text + i, (gssize)(lx->len - i), "-->");
			gsize end = (close != NULL) ? (gsize)(close - lx->text) + 3 : lx->len;

			emit(lx, i, end, LATTICE_CODE_TOKEN_COMMENT);
			i = end;
			continue;
		}
		if (lx->text[i] == '<')
		{
			gsize j = i + 1;
			gsize name;

			if (j < lx->len && (lx->text[j] == '/' || lx->text[j] == '!' || lx->text[j] == '?'))
				j++;
			name = j;
			while (j < lx->len && (g_ascii_isalnum(lx->text[j]) || strchr("-_:.", lx->text[j]) != NULL))
				j++;
			emit(lx, name, j, LATTICE_CODE_TOKEN_KEYWORD);
			/* attributes until '>' */
			while (j < lx->len && lx->text[j] != '>')
			{
				if (lx->text[j] == '"' || lx->text[j] == '\'')
				{
					gchar q = lx->text[j];
					const gchar *close = memchr(lx->text + j + 1, q, lx->len - j - 1);
					gsize end = (close != NULL) ? (gsize)(close - lx->text) + 1 : lx->len;

					emit(lx, j, end, LATTICE_CODE_TOKEN_STRING);
					j = end;
				}
				else if (g_ascii_isalpha(lx->text[j]))
				{
					gsize end = j;

					while (end < lx->len && (g_ascii_isalnum(lx->text[end]) || strchr("-_:.", lx->text[end]) != NULL))
						end++;
					emit(lx, j, end, LATTICE_CODE_TOKEN_TYPE);
					j = end;
				}
				else
					j++;
			}
			i = (j < lx->len) ? j + 1 : lx->len;
			continue;
		}
		if (lx->text[i] == '&')
		{
			const gchar *semi = memchr(lx->text + i, ';', MIN(lx->len - i, (gsize)12));

			if (semi != NULL)
			{
				gsize end = (gsize)(semi - lx->text) + 1;

				emit(lx, i, end, LATTICE_CODE_TOKEN_CONSTANT);
				i = end;
				continue;
			}
		}
		i++;
	}
}

/* A unified diff, line by line. */
static void
lex_diff(
	Lexer *lx
){
	gsize i = 0;

	while (i < lx->len)
	{
		const gchar *nl = memchr(lx->text + i, '\n', lx->len - i);
		gsize end = (nl != NULL) ? (gsize)(nl - lx->text) : lx->len;
		guint token = LATTICE_CODE_TOKEN_NONE;

		if (starts(lx, i, "+++") || starts(lx, i, "---") || starts(lx, i, "diff ") || starts(lx, i, "index "))
			token = LATTICE_CODE_TOKEN_KEYWORD;
		else if (starts(lx, i, "@@"))
			token = LATTICE_CODE_TOKEN_PREPROC;
		else if (lx->text[i] == '+')
			token = LATTICE_CODE_TOKEN_STRING;
		else if (lx->text[i] == '-')
			token = LATTICE_CODE_TOKEN_CONSTANT;
		emit(lx, i, end, token);
		i = end + 1;
	}
}

/*
 * lattice_code_highlight:
 * @language: the block's language (`c`, `python`, `rust`, ...; aliases and
 *   any case), or NULL
 * @text: the code
 * @len: its length in bytes
 *
 * The tokens of @text, in order and never overlapping: [start, end) and a
 * LatticeCodeToken.  Plain text between tokens has no span.  NULL for a
 * language that is not known (the block stays plain); only the first
 * LATTICE_CODE_HIGHLIGHT_MAX_BYTES are looked at, and at most
 * LATTICE_CODE_HIGHLIGHT_MAX_SPANS tokens are returned.
 *
 * Returns: (transfer full) (nullable): a GArray of LatticeCodeSpan
 */
GArray *
lattice_code_highlight(
	const gchar *language,
	const gchar *text,
	gsize        len
){
	const Language *lang = find_language(language);
	Lexer lx;

	if (lang == NULL || text == NULL)
		return NULL;
	lx.lang = lang;
	lx.text = text;
	lx.len = MIN(len, (gsize)LATTICE_CODE_HIGHLIGHT_MAX_BYTES);
	/* never cut a character in two */
	while (lx.len > 0 && lx.len < len && ((guchar)text[lx.len] & 0xC0) == 0x80)
		lx.len--;
	lx.spans = g_array_new(FALSE, FALSE, sizeof(LatticeCodeSpan));
	switch (lang->mode)
	{
	case MODE_MARKUP:
		lex_markup(&lx);
		break;
	case MODE_DIFF:
		lex_diff(&lx);
		break;
	case MODE_CODE:
	default:
		lex_code(&lx);
		break;
	}
	return lx.spans;
}
