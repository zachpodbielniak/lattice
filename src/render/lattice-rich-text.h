/* lattice-rich-text.h - rendered message text in every output vocabulary
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_RICH_TEXT_H
#define LATTICE_RICH_TEXT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_RICH_TEXT_MAX_TEXT:
 *
 * Upper bound, in bytes, of the plain text a #LatticeRichText carries.
 * Longer content is cut at a character boundary, an ellipsis is
 * appended and #LatticeRichText:truncated is set.
 */
#define LATTICE_RICH_TEXT_MAX_TEXT (256 * 1024)

/**
 * LATTICE_RICH_TEXT_MAX_INLINE_CODE:
 *
 * The most pieces of inline code
 * lattice_rich_text_get_block_inline_code() lists for one block.  The
 * ones after them are drawn as the markup has them: monospace.
 */
#define LATTICE_RICH_TEXT_MAX_INLINE_CODE (512)

/**
 * LatticeTextStyle:
 * @LATTICE_TEXT_STYLE_NONE: plain text
 * @LATTICE_TEXT_STYLE_BOLD: bold (`b`, `strong`)
 * @LATTICE_TEXT_STYLE_ITALIC: italic (`i`, `em`)
 * @LATTICE_TEXT_STYLE_UNDERLINE: underlined (`u`)
 * @LATTICE_TEXT_STYLE_STRIKETHROUGH: struck through (`s`, `del`)
 * @LATTICE_TEXT_STYLE_CODE: monospace (`code`, `pre`)
 * @LATTICE_TEXT_STYLE_LINK: part of a link; #LatticeTextSpan:link holds the target
 * @LATTICE_TEXT_STYLE_SPOILER: hidden until revealed (`data-mx-spoiler`)
 * @LATTICE_TEXT_STYLE_QUOTE: inside a block quote
 * @LATTICE_TEXT_STYLE_HEADING: a heading (`h1` to `h6`)
 * @LATTICE_TEXT_STYLE_SUPERSCRIPT: superscript (`sup`)
 * @LATTICE_TEXT_STYLE_SUBSCRIPT: subscript (`sub`)
 * @LATTICE_TEXT_STYLE_MATHS: a LaTeX fallback (`data-mx-maths`)
 * @LATTICE_TEXT_STYLE_DIM: secondary text the renderer added (list bullets,
 *   quote bars, the shown target of a link, image placeholders)
 * @LATTICE_TEXT_STYLE_MENTION: a link to a Matrix user or room (a pill)
 * @LATTICE_TEXT_STYLE_EMOTE: a custom emoji (`<img data-mx-emoticon>`):
 *   the text is its shortcode and #LatticeTextSpan:link its `mxc://`
 *   image; one run per emoji, never merged with its neighbours
 * @LATTICE_TEXT_STYLE_CODE_BLOCK: in a block of code (`pre`), always with
 *   %LATTICE_TEXT_STYLE_CODE
 * @LATTICE_TEXT_STYLE_TABLE: in the aligned grid of a table, always with
 *   %LATTICE_TEXT_STYLE_CODE.  Code with neither is inline code
 *
 * Style flags of a #LatticeTextSpan, combined bitwise.  Values are
 * append-only.
 */
typedef enum /*< flags >*/
{
	LATTICE_TEXT_STYLE_NONE          = 0,
	LATTICE_TEXT_STYLE_BOLD          = 1 << 0,
	LATTICE_TEXT_STYLE_ITALIC        = 1 << 1,
	LATTICE_TEXT_STYLE_UNDERLINE     = 1 << 2,
	LATTICE_TEXT_STYLE_STRIKETHROUGH = 1 << 3,
	LATTICE_TEXT_STYLE_CODE          = 1 << 4,
	LATTICE_TEXT_STYLE_LINK          = 1 << 5,
	LATTICE_TEXT_STYLE_SPOILER       = 1 << 6,
	LATTICE_TEXT_STYLE_QUOTE         = 1 << 7,
	LATTICE_TEXT_STYLE_HEADING       = 1 << 8,
	LATTICE_TEXT_STYLE_SUPERSCRIPT   = 1 << 9,
	LATTICE_TEXT_STYLE_SUBSCRIPT     = 1 << 10,
	LATTICE_TEXT_STYLE_MATHS         = 1 << 11,
	LATTICE_TEXT_STYLE_DIM           = 1 << 12,
	LATTICE_TEXT_STYLE_MENTION       = 1 << 13,
	LATTICE_TEXT_STYLE_EMOTE         = 1 << 14,
	LATTICE_TEXT_STYLE_CODE_BLOCK    = 1 << 15,
	LATTICE_TEXT_STYLE_TABLE         = 1 << 16
} LatticeTextStyle;

GType
lattice_text_style_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_TEXT_STYLE (lattice_text_style_get_type ())

/**
 * LatticeCodeToken:
 * @LATTICE_CODE_TOKEN_NONE: plain text, or no code
 * @LATTICE_CODE_TOKEN_KEYWORD: a keyword (also a key in JSON/YAML, a tag name in HTML)
 * @LATTICE_CODE_TOKEN_TYPE: a type name
 * @LATTICE_CODE_TOKEN_FUNCTION: a function (a name before "(")
 * @LATTICE_CODE_TOKEN_STRING: a string literal (added lines in a diff)
 * @LATTICE_CODE_TOKEN_NUMBER: a number
 * @LATTICE_CODE_TOKEN_CONSTANT: a constant, a $variable (removed lines in a diff)
 * @LATTICE_CODE_TOKEN_COMMENT: a comment
 * @LATTICE_CODE_TOKEN_PREPROC: a preprocessor line, a decorator, a diff hunk header
 * @LATTICE_CODE_TOKEN_COUNT: the number of kinds (not a kind)
 *
 * What a piece of a highlighted code block is (a fenced block that names
 * its language).  Append-only.
 */
typedef enum
{
	LATTICE_CODE_TOKEN_NONE,
	LATTICE_CODE_TOKEN_KEYWORD,
	LATTICE_CODE_TOKEN_TYPE,
	LATTICE_CODE_TOKEN_FUNCTION,
	LATTICE_CODE_TOKEN_STRING,
	LATTICE_CODE_TOKEN_NUMBER,
	LATTICE_CODE_TOKEN_CONSTANT,
	LATTICE_CODE_TOKEN_COMMENT,
	LATTICE_CODE_TOKEN_PREPROC,
	LATTICE_CODE_TOKEN_COUNT
} LatticeCodeToken;

GType
lattice_code_token_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CODE_TOKEN (lattice_code_token_get_type ())

/* ── LatticeTextSpan ─────────────────────────────────────────────────── */

#define LATTICE_TYPE_TEXT_SPAN (lattice_text_span_get_type ())

G_DECLARE_FINAL_TYPE(LatticeTextSpan, lattice_text_span, LATTICE, TEXT_SPAN, GObject)

LatticeTextSpan *
lattice_text_span_new(
	guint             start,
	guint             end,
	LatticeTextStyle  style,
	const gchar      *foreground,
	const gchar      *background,
	const gchar      *link
);

guint
lattice_text_span_get_start(
	LatticeTextSpan *self
);

guint
lattice_text_span_get_end(
	LatticeTextSpan *self
);

LatticeTextStyle
lattice_text_span_get_style(
	LatticeTextSpan *self
);

const gchar *
lattice_text_span_get_foreground(
	LatticeTextSpan *self
);

const gchar *
lattice_text_span_get_background(
	LatticeTextSpan *self
);

const gchar *
lattice_text_span_get_link(
	LatticeTextSpan *self
);

LatticeCodeToken
lattice_text_span_get_token(
	LatticeTextSpan *self
);

guint
lattice_text_span_get_heading_level(
	LatticeTextSpan *self
);

/* ── LatticeRichText ─────────────────────────────────────────────────── */

#define LATTICE_TYPE_RICH_TEXT (lattice_rich_text_get_type ())

G_DECLARE_FINAL_TYPE(LatticeRichText, lattice_rich_text, LATTICE, RICH_TEXT, GObject)

LatticeRichText *
lattice_rich_text_new_from_plain(
	const gchar *text,
	gssize       length,
	const gchar *monospace_family
);

const gchar *
lattice_rich_text_get_text(
	LatticeRichText *self
);

const gchar *
lattice_rich_text_get_html(
	LatticeRichText *self
);

const gchar *
lattice_rich_text_get_display_html(
	LatticeRichText *self
);

const gchar *
lattice_rich_text_get_markup(
	LatticeRichText *self
);

/**
 * LATTICE_RICH_TEXT_PILL_COLOR:
 *
 * The tint behind a mention (user or room pill) in Pango markup, drawn
 * at 22% alpha so it reads on light and dark palettes alike; the
 * terminal uses its mention colour pair.
 */
#define LATTICE_RICH_TEXT_PILL_COLOR "#3584e4"

/**
 * LATTICE_RICH_TEXT_OBJECT:
 *
 * U+FFFC OBJECT REPLACEMENT CHARACTER (UTF-8), which stands for a custom
 * emoji in lattice_rich_text_get_object_markup().
 */
#define LATTICE_RICH_TEXT_OBJECT "\xef\xbf\xbc"

const gchar *
lattice_rich_text_get_object_markup(
	LatticeRichText *self
);

GListModel *
lattice_rich_text_get_spans(
	LatticeRichText *self
);

guint
lattice_rich_text_get_n_blocks(
	LatticeRichText *self
);

const gchar *
lattice_rich_text_get_block_markup(
	LatticeRichText *self,
	guint            index
);

guint
lattice_rich_text_get_block_quote_depth(
	LatticeRichText *self,
	guint            index
);

gboolean
lattice_rich_text_get_block_is_code(
	LatticeRichText *self,
	guint            index
);

const gchar *
lattice_rich_text_get_block_language(
	LatticeRichText *self,
	guint            index
);

GListModel *
lattice_rich_text_get_block_inline_code(
	LatticeRichText *self,
	guint            index
);

gboolean
lattice_rich_text_get_truncated(
	LatticeRichText *self
);

G_END_DECLS

#endif /* LATTICE_RICH_TEXT_H */
