/* lattice-rich-text.c - rendered message text in every output vocabulary
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeRichText is one message body rendered three ways that cannot
 * drift apart:
 *
 *   - sanitized HTML (what a web view or an HTML export may show),
 *   - plain text plus styled spans (what the terminal frontend draws with
 *     attributes and colours),
 *   - Pango markup (what a GtkLabel parses).
 *
 * The plain text and the spans are built first, by the HTML sanitizer or
 * the plain-text linkifier, through LatticeRichBuilder.  The Pango markup
 * is then generated from the spans: every run is one escaped <span> with
 * attributes, optionally inside one <a>, so the markup is balanced by
 * construction and no sender-controlled byte reaches the markup parser
 * unescaped.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"

#include "render/lattice-code-highlight-private.h"

#include <string.h>

/* ── LatticeCodeToken ────────────────────────────────────────────────── */

static const GEnumValue token_values[] = {
	{ LATTICE_CODE_TOKEN_NONE, "LATTICE_CODE_TOKEN_NONE", "none" },
	{ LATTICE_CODE_TOKEN_KEYWORD, "LATTICE_CODE_TOKEN_KEYWORD", "keyword" },
	{ LATTICE_CODE_TOKEN_TYPE, "LATTICE_CODE_TOKEN_TYPE", "type" },
	{ LATTICE_CODE_TOKEN_FUNCTION, "LATTICE_CODE_TOKEN_FUNCTION", "function" },
	{ LATTICE_CODE_TOKEN_STRING, "LATTICE_CODE_TOKEN_STRING", "string" },
	{ LATTICE_CODE_TOKEN_NUMBER, "LATTICE_CODE_TOKEN_NUMBER", "number" },
	{ LATTICE_CODE_TOKEN_CONSTANT, "LATTICE_CODE_TOKEN_CONSTANT", "constant" },
	{ LATTICE_CODE_TOKEN_COMMENT, "LATTICE_CODE_TOKEN_COMMENT", "comment" },
	{ LATTICE_CODE_TOKEN_PREPROC, "LATTICE_CODE_TOKEN_PREPROC", "preproc" },
	{ LATTICE_CODE_TOKEN_COUNT, "LATTICE_CODE_TOKEN_COUNT", "count" },
	{ 0, NULL, NULL }
};

/**
 * lattice_code_token_get_type:
 *
 * Returns: the #GType of #LatticeCodeToken
 */
GType
lattice_code_token_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCodeToken"), token_values));
	return (GType)id;
}

/* ── LatticeTextStyle ────────────────────────────────────────────────── */

static const GFlagsValue style_values[] = {
	{ LATTICE_TEXT_STYLE_NONE, "LATTICE_TEXT_STYLE_NONE", "none" },
	{ LATTICE_TEXT_STYLE_BOLD, "LATTICE_TEXT_STYLE_BOLD", "bold" },
	{ LATTICE_TEXT_STYLE_ITALIC, "LATTICE_TEXT_STYLE_ITALIC", "italic" },
	{ LATTICE_TEXT_STYLE_UNDERLINE, "LATTICE_TEXT_STYLE_UNDERLINE", "underline" },
	{ LATTICE_TEXT_STYLE_STRIKETHROUGH, "LATTICE_TEXT_STYLE_STRIKETHROUGH", "strikethrough" },
	{ LATTICE_TEXT_STYLE_CODE, "LATTICE_TEXT_STYLE_CODE", "code" },
	{ LATTICE_TEXT_STYLE_LINK, "LATTICE_TEXT_STYLE_LINK", "link" },
	{ LATTICE_TEXT_STYLE_SPOILER, "LATTICE_TEXT_STYLE_SPOILER", "spoiler" },
	{ LATTICE_TEXT_STYLE_QUOTE, "LATTICE_TEXT_STYLE_QUOTE", "quote" },
	{ LATTICE_TEXT_STYLE_HEADING, "LATTICE_TEXT_STYLE_HEADING", "heading" },
	{ LATTICE_TEXT_STYLE_SUPERSCRIPT, "LATTICE_TEXT_STYLE_SUPERSCRIPT", "superscript" },
	{ LATTICE_TEXT_STYLE_SUBSCRIPT, "LATTICE_TEXT_STYLE_SUBSCRIPT", "subscript" },
	{ LATTICE_TEXT_STYLE_MATHS, "LATTICE_TEXT_STYLE_MATHS", "maths" },
	{ LATTICE_TEXT_STYLE_DIM, "LATTICE_TEXT_STYLE_DIM", "dim" },
	{ LATTICE_TEXT_STYLE_MENTION, "LATTICE_TEXT_STYLE_MENTION", "mention" },
	{ LATTICE_TEXT_STYLE_EMOTE, "LATTICE_TEXT_STYLE_EMOTE", "emote" },
	{ LATTICE_TEXT_STYLE_CODE_BLOCK, "LATTICE_TEXT_STYLE_CODE_BLOCK", "code-block" },
	{ LATTICE_TEXT_STYLE_TABLE, "LATTICE_TEXT_STYLE_TABLE", "table" },
	{ 0, NULL, NULL }
};

/**
 * lattice_text_style_get_type:
 *
 * Returns: the #GType of #LatticeTextStyle
 */
GType
lattice_text_style_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeTextStyle"),
		                                               style_values));
	return (GType)id;
}

/* ── LatticeTextSpan ─────────────────────────────────────────────────── */

/**
 * LatticeTextSpan:
 *
 * One styled run of a #LatticeRichText: the bytes @start to @end of
 * lattice_rich_text_get_text() share @style, colours and link.  Offsets
 * are byte offsets into UTF-8 and always fall on character boundaries.
 * Text outside every span is unstyled.
 */
struct _LatticeTextSpan
{
	GObject           parent_instance;

	guint             start;
	guint             end;
	LatticeTextStyle  style;
	gchar            *foreground;
	gchar            *background;
	gchar            *link;
	LatticeCodeToken  token;
	guint             heading_level;
};

G_DEFINE_FINAL_TYPE(LatticeTextSpan, lattice_text_span, G_TYPE_OBJECT)

enum
{
	SPAN_PROP_0,
	SPAN_PROP_START,
	SPAN_PROP_END,
	SPAN_PROP_STYLE,
	SPAN_PROP_FOREGROUND,
	SPAN_PROP_BACKGROUND,
	SPAN_PROP_LINK,
	SPAN_N_PROPS
};

static GParamSpec *span_props[SPAN_N_PROPS];

static void
lattice_text_span_finalize(
	GObject *object
){
	LatticeTextSpan *self;

	self = LATTICE_TEXT_SPAN(object);
	g_free(self->foreground);
	g_free(self->background);
	g_free(self->link);
	G_OBJECT_CLASS(lattice_text_span_parent_class)->finalize(object);
}

static void
lattice_text_span_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeTextSpan *self;

	self = LATTICE_TEXT_SPAN(object);
	switch (prop_id)
	{
	case SPAN_PROP_START:
		g_value_set_uint(value, self->start);
		break;
	case SPAN_PROP_END:
		g_value_set_uint(value, self->end);
		break;
	case SPAN_PROP_STYLE:
		g_value_set_flags(value, self->style);
		break;
	case SPAN_PROP_FOREGROUND:
		g_value_set_string(value, self->foreground);
		break;
	case SPAN_PROP_BACKGROUND:
		g_value_set_string(value, self->background);
		break;
	case SPAN_PROP_LINK:
		g_value_set_string(value, self->link);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_text_span_class_init(
	LatticeTextSpanClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_text_span_finalize;
	object_class->get_property = lattice_text_span_get_property;

	/**
	 * LatticeTextSpan:start:
	 *
	 * Byte offset of the first byte of the run.
	 */
	span_props[SPAN_PROP_START] = g_param_spec_uint("start", NULL, NULL, 0, G_MAXUINT, 0,
	                                                G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeTextSpan:end:
	 *
	 * Byte offset just past the last byte of the run.
	 */
	span_props[SPAN_PROP_END] = g_param_spec_uint("end", NULL, NULL, 0, G_MAXUINT, 0,
	                                              G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeTextSpan:style:
	 *
	 * The run's #LatticeTextStyle flags.
	 */
	span_props[SPAN_PROP_STYLE] = g_param_spec_flags("style", NULL, NULL, LATTICE_TYPE_TEXT_STYLE,
	                                                 LATTICE_TEXT_STYLE_NONE,
	                                                 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeTextSpan:foreground:
	 *
	 * Text colour as `#rrggbb`, or %NULL.
	 */
	span_props[SPAN_PROP_FOREGROUND] = g_param_spec_string("foreground", NULL, NULL, NULL,
	                                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeTextSpan:background:
	 *
	 * Background colour as `#rrggbb`, or %NULL.
	 */
	span_props[SPAN_PROP_BACKGROUND] = g_param_spec_string("background", NULL, NULL, NULL,
	                                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeTextSpan:link:
	 *
	 * The link target of a %LATTICE_TEXT_STYLE_LINK run, or %NULL.
	 */
	span_props[SPAN_PROP_LINK] = g_param_spec_string("link", NULL, NULL, NULL,
	                                                 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, SPAN_N_PROPS, span_props);
}

static void
lattice_text_span_init(
	LatticeTextSpan *self
){
}

/**
 * lattice_text_span_new:
 * @start: first byte of the run
 * @end: byte just past the run
 * @style: style flags
 * @foreground: (nullable): text colour `#rrggbb`
 * @background: (nullable): background colour `#rrggbb`
 * @link: (nullable): link target
 *
 * Returns: (transfer full): a new span
 */
LatticeTextSpan *
lattice_text_span_new(
	guint             start,
	guint             end,
	LatticeTextStyle  style,
	const gchar      *foreground,
	const gchar      *background,
	const gchar      *link
){
	LatticeTextSpan *self;

	self = g_object_new(LATTICE_TYPE_TEXT_SPAN, NULL);
	self->start = start;
	self->end = MAX(start, end);
	self->style = style;
	self->foreground = g_strdup(foreground);
	self->background = g_strdup(background);
	self->link = g_strdup(link);
	return self;
}

/**
 * lattice_text_span_get_start:
 * @self: a #LatticeTextSpan
 *
 * Returns: the byte offset where the run starts
 */
guint
lattice_text_span_get_start(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), 0);
	return self->start;
}

/**
 * lattice_text_span_get_end:
 * @self: a #LatticeTextSpan
 *
 * Returns: the byte offset just past the run
 */
guint
lattice_text_span_get_end(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), 0);
	return self->end;
}

/**
 * lattice_text_span_get_style:
 * @self: a #LatticeTextSpan
 *
 * Returns: the style flags
 */
LatticeTextStyle
lattice_text_span_get_style(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), LATTICE_TEXT_STYLE_NONE);
	return self->style;
}

/**
 * lattice_text_span_get_foreground:
 * @self: a #LatticeTextSpan
 *
 * Returns: (transfer none) (nullable): the text colour as `#rrggbb`
 */
const gchar *
lattice_text_span_get_foreground(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), NULL);
	return self->foreground;
}

/**
 * lattice_text_span_get_background:
 * @self: a #LatticeTextSpan
 *
 * Returns: (transfer none) (nullable): the background colour as `#rrggbb`
 */
const gchar *
lattice_text_span_get_background(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), NULL);
	return self->background;
}

/**
 * lattice_text_span_get_link:
 * @self: a #LatticeTextSpan
 *
 * Returns: (transfer none) (nullable): the link target
 */
const gchar *
lattice_text_span_get_link(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), NULL);
	return self->link;
}

/**
 * lattice_text_span_get_token:
 * @self: a #LatticeTextSpan
 *
 * Returns: what this piece of a highlighted code block is, or
 *   %LATTICE_CODE_TOKEN_NONE (lattice_render_style_get_code_color() has
 *   its colour)
 */
LatticeCodeToken
lattice_text_span_get_token(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), LATTICE_CODE_TOKEN_NONE);
	return self->token;
}

/**
 * lattice_text_span_get_heading_level:
 * @self: a #LatticeTextSpan
 *
 * Returns: for a %LATTICE_TEXT_STYLE_HEADING span, its level, 1 (`h1`,
 *   the largest) to 6; 0 for any other span
 */
guint
lattice_text_span_get_heading_level(
	LatticeTextSpan *self
){
	g_return_val_if_fail(LATTICE_IS_TEXT_SPAN(self), 0);
	return self->heading_level;
}

/* ── LatticeRichText ─────────────────────────────────────────────────── */

/**
 * LatticeRichText:
 *
 * A message body rendered for display: sanitized HTML, plain text with
 * styled spans for terminals, and Pango markup for GTK labels.  Create one
 * with lattice_html_sanitize() for a `formatted_body` or with
 * lattice_rich_text_new_from_plain() for a plain `body`.  Immutable.
 */
struct _LatticeRichText
{
	GObject     parent_instance;

	gchar      *text;
	gchar      *html;
	gchar      *display_html;  /* html with the link-target notes, or NULL: the same */
	gchar      *markup;
	gchar      *object_markup;  /* custom emoji as U+FFFC, or NULL without any */
	GListStore *spans;
	guint64     steps;  /* lattice_rich_text_get_steps_internal() */
	gboolean    truncated;
	GPtrArray  *blocks;  /* Block: quotes and code set apart, or NULL without any */
};

G_DEFINE_FINAL_TYPE(LatticeRichText, lattice_rich_text, G_TYPE_OBJECT)

/* A run of lines drawn on its own (lattice_rich_text_get_n_blocks()). */
typedef struct
{
	gchar      *markup;
	guint       depth;     /* quotes it is in */
	gboolean    code;      /* a code block */
	gchar      *language;  /* the one it names, or NULL */
	GListStore *inline_code;  /* LatticeTextSpan over the markup's text, or NULL */
} Block;

static void
block_free(
	gpointer data
){
	Block *block = data;

	g_free(block->markup);
	g_free(block->language);
	g_clear_object(&block->inline_code);
	g_free(block);
}

/* The block @index of @self, or NULL past the end. */
static const Block *
get_block(
	LatticeRichText *self,
	guint            index
){
	if (self->blocks == NULL || index >= self->blocks->len)
		return NULL;
	return g_ptr_array_index(self->blocks, index);
}

enum
{
	RT_PROP_0,
	RT_PROP_TEXT,
	RT_PROP_HTML,
	RT_PROP_MARKUP,
	RT_PROP_TRUNCATED,
	RT_N_PROPS
};

static GParamSpec *rt_props[RT_N_PROPS];

static void
lattice_rich_text_finalize(
	GObject *object
){
	LatticeRichText *self;

	self = LATTICE_RICH_TEXT(object);
	g_free(self->text);
	g_free(self->html);
	g_free(self->display_html);
	g_free(self->markup);
	g_free(self->object_markup);
	g_clear_object(&self->spans);
	g_clear_pointer(&self->blocks, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_rich_text_parent_class)->finalize(object);
}

static void
lattice_rich_text_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeRichText *self;

	self = LATTICE_RICH_TEXT(object);
	switch (prop_id)
	{
	case RT_PROP_TEXT:
		g_value_set_string(value, self->text);
		break;
	case RT_PROP_HTML:
		g_value_set_string(value, self->html);
		break;
	case RT_PROP_MARKUP:
		g_value_set_string(value, self->markup);
		break;
	case RT_PROP_TRUNCATED:
		g_value_set_boolean(value, self->truncated);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_rich_text_class_init(
	LatticeRichTextClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_rich_text_finalize;
	object_class->get_property = lattice_rich_text_get_property;

	/**
	 * LatticeRichText:text:
	 *
	 * The plain text, with list bullets, quote bars and link targets as
	 * they are displayed.  Span offsets index into it.
	 */
	rt_props[RT_PROP_TEXT] = g_param_spec_string("text", NULL, NULL, "",
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRichText:html:
	 *
	 * The sanitized HTML: only allowlisted tags and attributes, every text
	 * and attribute value escaped.
	 */
	rt_props[RT_PROP_HTML] = g_param_spec_string("html", NULL, NULL, "",
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRichText:markup:
	 *
	 * Balanced Pango markup of #LatticeRichText:text with its spans.
	 */
	rt_props[RT_PROP_MARKUP] = g_param_spec_string("markup", NULL, NULL, "",
	                                               G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRichText:truncated:
	 *
	 * Whether the input was cut at a size limit.
	 */
	rt_props[RT_PROP_TRUNCATED] = g_param_spec_boolean("truncated", NULL, NULL, FALSE,
	                                                   G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, RT_N_PROPS, rt_props);
}

static void
lattice_rich_text_init(
	LatticeRichText *self
){
	self->spans = g_list_store_new(LATTICE_TYPE_TEXT_SPAN);
}

/**
 * lattice_rich_text_get_text:
 * @self: a #LatticeRichText
 *
 * Returns: (transfer none): the plain text the spans index into
 */
const gchar *
lattice_rich_text_get_text(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return self->text;
}

/**
 * lattice_rich_text_get_html:
 * @self: a #LatticeRichText
 *
 * Returns: (transfer none): the sanitized HTML
 */
const gchar *
lattice_rich_text_get_html(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return self->html;
}

/**
 * lattice_rich_text_get_display_html:
 * @self: a #LatticeRichText
 *
 * The sanitized HTML for showing: lattice_rich_text_get_html() with the
 * anti-phishing note after every link whose text is not its target
 * ("https://paypal.com (https://evil.example/login)"), as plain text
 * after the closed link.  Draw this; reuse lattice_rich_text_get_html()
 * (a forward, a copy, an edit) so the note is never sent on.
 *
 * |[<!-- language="C" -->
 * gtk_label_set_text(label, lattice_rich_text_get_display_html(rich));
 * ]|
 *
 * Returns: (transfer none): the HTML to display
 */
const gchar *
lattice_rich_text_get_display_html(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return self->display_html != NULL ? self->display_html : self->html;
}

/* The sanitizer's display HTML (takes @display; NULL: the same as html). */
void
lattice_rich_text_set_display_html_internal(
	LatticeRichText *self,
	gchar           *display
){
	g_free(self->display_html);
	self->display_html = display;
}

/**
 * lattice_rich_text_get_markup:
 * @self: a #LatticeRichText
 *
 * Returns: (transfer none): Pango markup for a label
 */
const gchar *
lattice_rich_text_get_markup(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return self->markup;
}

/**
 * lattice_rich_text_get_object_markup:
 * @self: a #LatticeRichText
 *
 * The Pango markup of lattice_rich_text_get_markup() with every custom
 * emoji (each %LATTICE_TEXT_STYLE_EMOTE run, in order) replaced by one
 * %LATTICE_RICH_TEXT_OBJECT character, for a frontend that draws the
 * emoji's image in its place (a label with a shape attribute there).
 *
 * Returns: (transfer none) (nullable): the markup, or %NULL when the
 *   text has no custom emoji
 */
const gchar *
lattice_rich_text_get_object_markup(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return self->object_markup;
}

/**
 * lattice_rich_text_get_spans:
 * @self: a #LatticeRichText
 *
 * The styled runs in text order, non-overlapping.
 *
 * Returns: (transfer none): a #GListModel of #LatticeTextSpan
 */
GListModel *
lattice_rich_text_get_spans(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	return G_LIST_MODEL(self->spans);
}

/**
 * lattice_rich_text_get_n_blocks:
 * @self: a #LatticeRichText
 *
 * A text with a quote in it comes in blocks as well: runs of lines at
 * one quote depth, in order, so a frontend that wraps lines itself (a
 * #GtkLabel) can draw a quote's bar beside every line it wraps onto,
 * which the "▎ " at each line's start in lattice_rich_text_get_markup()
 * cannot do.  Blank lines between blocks of different depths are left
 * out (a frontend spaces the blocks).
 *
 * With a #LatticeCodeStyle that draws around code (`ui.code_style`,
 * anything but %LATTICE_CODE_STYLE_PLAIN) a text with code comes in
 * blocks too: each code block is one
 * (lattice_rich_text_get_block_is_code()), and the inline code in the
 * others is listed (lattice_rich_text_get_block_inline_code()).
 *
 * Returns: the number of blocks, 0 for a text with nothing to set apart
 *   (draw lattice_rich_text_get_markup() as it is)
 */
guint
lattice_rich_text_get_n_blocks(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), 0);
	return (self->blocks != NULL) ? self->blocks->len : 0;
}

/**
 * lattice_rich_text_get_block_markup:
 * @self: a #LatticeRichText
 * @index: a block, below lattice_rich_text_get_n_blocks()
 *
 * The block's Pango markup, without its quote bars ("▎ "): list
 * indentation (but for a code block's, whose lines are the code alone)
 * and every style stay.
 *
 * Returns: (transfer none) (nullable): the markup, or %NULL past the end
 */
const gchar *
lattice_rich_text_get_block_markup(
	LatticeRichText *self,
	guint            index
){
	const Block *block;

	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	block = get_block(self, index);
	return (block != NULL) ? block->markup : NULL;
}

/**
 * lattice_rich_text_get_block_quote_depth:
 * @self: a #LatticeRichText
 * @index: a block, below lattice_rich_text_get_n_blocks()
 *
 * Returns: how many quotes the block is in: 0 for text, 1 for a quote,
 *   2 for a quote in a quote
 */
guint
lattice_rich_text_get_block_quote_depth(
	LatticeRichText *self,
	guint            index
){
	const Block *block;

	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), 0);
	block = get_block(self, index);
	return (block != NULL) ? block->depth : 0;
}

/**
 * lattice_rich_text_get_block_is_code:
 * @self: a #LatticeRichText
 * @index: a block, below lattice_rich_text_get_n_blocks()
 *
 * Returns: %TRUE for a code block (never with %LATTICE_CODE_STYLE_PLAIN)
 */
gboolean
lattice_rich_text_get_block_is_code(
	LatticeRichText *self,
	guint            index
){
	const Block *block;

	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), FALSE);
	block = get_block(self, index);
	return block != NULL && block->code;
}

/**
 * lattice_rich_text_get_block_language:
 * @self: a #LatticeRichText
 * @index: a block, below lattice_rich_text_get_n_blocks()
 *
 * The language a code block names ("bash"), whether it is one lattice
 * highlights or not: the sender's word, at most 32 of the ASCII letters,
 * digits and `_+#.-`.
 *
 * Returns: (transfer none) (nullable): the language, or %NULL
 */
const gchar *
lattice_rich_text_get_block_language(
	LatticeRichText *self,
	guint            index
){
	const Block *block;

	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	block = get_block(self, index);
	return (block != NULL) ? block->language : NULL;
}

/**
 * lattice_rich_text_get_block_inline_code:
 * @self: a #LatticeRichText
 * @index: a block, below lattice_rich_text_get_n_blocks()
 *
 * The inline code in a block, for a frontend that draws a pill around it
 * or colours it.  The offsets are bytes of the text
 * lattice_rich_text_get_block_markup() shows once it is parsed, in order,
 * never overlapping; a span that is part of a link has
 * %LATTICE_TEXT_STYLE_LINK, one the sender coloured its foreground: both
 * keep their colour.  Code hidden in a spoiler is not listed (colouring
 * it would show it), nor anything past
 * %LATTICE_RICH_TEXT_MAX_INLINE_CODE.
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeTextSpan,
 *   or %NULL without any (always with %LATTICE_CODE_STYLE_PLAIN)
 */
GListModel *
lattice_rich_text_get_block_inline_code(
	LatticeRichText *self,
	guint            index
){
	const Block *block;

	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), NULL);
	block = get_block(self, index);
	return (block != NULL && block->inline_code != NULL) ? G_LIST_MODEL(block->inline_code) : NULL;
}

/**
 * lattice_rich_text_get_truncated:
 * @self: a #LatticeRichText
 *
 * Returns: %TRUE if the content was cut at a size limit
 */
gboolean
lattice_rich_text_get_truncated(
	LatticeRichText *self
){
	g_return_val_if_fail(LATTICE_IS_RICH_TEXT(self), FALSE);
	return self->truncated;
}

/* ── the builder ─────────────────────────────────────────────────────── */

typedef struct
{
	gsize  start;
	gsize  end;
	guint  style;
	gchar *fg;
	gchar *bg;
	gchar *link;
	guint  token;   /* LatticeCodeToken, in a highlighted code block */
	guint  heading; /* 1..6 on a HEADING run, else 0 */
} Run;

/* A code block that names its language: [start, end) of the text. */
typedef struct
{
	gsize  start;
	gsize  end;
	gchar *language;
} CodeRegion;

struct _LatticeRichBuilder
{
	GString  *text;
	GArray   *runs;
	GArray   *code;      /* CodeRegion: to highlight */
	GArray   *pre;       /* CodeRegion: the code blocks, language or none */
	gchar    *prefix;
	guint     pending;   /* requested line breaks not yet written */
	gsize     max_text;
	gboolean  full;
	GArray   *prefixes;  /* PrefixMark: where a line's prefix was written */
	guint     heading;   /* the level HEADING runs get (lattice_rich_builder_set_heading()) */
	guint64   steps;     /* runs, tokens and lines looked at while finishing */
};

/* A line prefix in the text: [start, start + len). */
typedef struct
{
	gsize start;
	gsize len;
} PrefixMark;

static void
run_clear(
	gpointer data
){
	Run *run;

	run = data;
	g_free(run->fg);
	g_free(run->bg);
	g_free(run->link);
}

static void
code_region_clear(
	gpointer data
){
	g_free(((CodeRegion *)data)->language);
}

/*
 * lattice_rich_builder_mark_code:
 *
 * The text from @start to @end (builder offsets, lattice_rich_builder_get_length())
 * is a code block in @language: lattice_rich_builder_finish() splits its
 * runs by token (lattice_code_highlight()).  An unknown language is
 * ignored.
 */
void
lattice_rich_builder_mark_code(
	LatticeRichBuilder *builder,
	gsize               start,
	gsize               end,
	const gchar        *language
){
	CodeRegion region;

	if (end <= start || !lattice_code_language_known(language) || builder->code->len >= 64)
		return;
	region.start = start;
	region.end = end;
	region.language = g_strdup(language);
	g_array_append_val(builder->code, region);
}

/* At most so many code blocks are set apart in one message (each is
 * widgets of its own); the code after them stays in the text's flow. */
#define MAX_CODE_BLOCKS (64)

void
lattice_rich_builder_mark_pre(
	LatticeRichBuilder *builder,
	gsize               start,
	gsize               end,
	const gchar        *language
){
	CodeRegion region;

	if (end <= start || builder->pre->len >= MAX_CODE_BLOCKS)
		return;
	region.start = start;
	region.end = end;
	region.language = g_strdup(language);
	g_array_append_val(builder->pre, region);
}

/* Adds the piece [@from, @to) of @run, inside a token or not, to @out. */
static void
add_piece(
	GArray    *out,
	const Run *run,
	gsize      from,
	gsize      to,
	guint      token
){
	Run piece = *run;

	piece.start = from;
	piece.end = to;
	piece.token = token;
	piece.fg = g_strdup(run->fg);
	piece.bg = g_strdup(run->bg);
	piece.link = g_strdup(run->link);
	g_array_append_val(out, piece);
}

/*
 * apply_tokens:
 *
 * Splits the CODE runs at the edges of @tokens (LatticeCodeSpan, in
 * order, never overlapping) and gives each piece inside a token its kind.
 * The runs are in order and do not overlap either, so both lists are
 * walked side by side once: a block of single digits is tens of
 * thousands of tokens, and the text comes from a stranger.
 */
static void
apply_tokens(
	LatticeRichBuilder *builder,
	GArray             *tokens
){
	GArray *out;
	guint t = 0;
	guint i;

	if (tokens->len == 0)
		return;
	out = g_array_sized_new(FALSE, TRUE, sizeof(Run), builder->runs->len + tokens->len);
	g_array_set_clear_func(out, run_clear);
	for (i = 0; i < builder->runs->len; i++)
	{
		const Run *run = &g_array_index(builder->runs, Run, i);
		gsize pos = run->start;

		builder->steps++;
		while (t < tokens->len && g_array_index(tokens, LatticeCodeSpan, t).end <= pos)
		{
			builder->steps++;
			t++;
		}
		while (t < tokens->len && (run->style & LATTICE_TEXT_STYLE_CODE) != 0)
		{
			const LatticeCodeSpan *token = &g_array_index(tokens, LatticeCodeSpan, t);
			gsize to = MIN(token->end, run->end);

			builder->steps++;
			if (token->start >= run->end)
				break;
			if (token->start > pos)
			{
				add_piece(out, run, pos, token->start, run->token);
				pos = token->start;
			}
			add_piece(out, run, pos, to, token->token);
			pos = to;
			/* a token that goes on belongs to the next run too */
			if (token->end > run->end)
				break;
			t++;
		}
		if (pos < run->end)
			add_piece(out, run, pos, run->end, run->token);
	}
	g_array_unref(builder->runs);
	builder->runs = out;
}

/*
 * apply_code:
 *
 * Every marked code block, tokenised: its runs are split at the token
 * edges and each piece inside a token takes the token's kind, which the
 * markup colours from LatticeRenderStyle and the spans carry.  Blocks
 * that follow each other (all but code inside code) are one pass over
 * the runs.
 */
static void
apply_code(
	LatticeRichBuilder *builder
){
	g_autoptr(GArray) tokens = g_array_new(FALSE, FALSE, sizeof(LatticeCodeSpan));
	gsize done = 0;
	guint r;

	for (r = 0; r < builder->code->len; r++)
	{
		const CodeRegion *region = &g_array_index(builder->code, CodeRegion, r);
		g_autoptr(GArray) spans = NULL;
		gsize end = MIN(region->end, builder->text->len);
		guint s;

		if (region->start >= end)
			continue;
		spans = lattice_code_highlight(region->language, builder->text->str + region->start, end - region->start);
		if (spans == NULL)
			continue;
		if (region->start < done)
		{
			apply_tokens(builder, tokens);
			g_array_set_size(tokens, 0);
		}
		for (s = 0; s < spans->len; s++)
		{
			LatticeCodeSpan span = g_array_index(spans, LatticeCodeSpan, s);

			span.start += region->start;
			span.end += region->start;
			g_array_append_val(tokens, span);
		}
		done = MAX(done, end);
	}
	apply_tokens(builder, tokens);
}

/*
 * lattice_rich_builder_new:
 *
 * A builder whose text stops growing at @max_text bytes.
 */
LatticeRichBuilder *
lattice_rich_builder_new(
	gsize max_text
){
	LatticeRichBuilder *b;

	b = g_new0(LatticeRichBuilder, 1);
	b->text = g_string_new(NULL);
	b->runs = g_array_new(FALSE, TRUE, sizeof(Run));
	g_array_set_clear_func(b->runs, run_clear);
	b->code = g_array_new(FALSE, TRUE, sizeof(CodeRegion));
	g_array_set_clear_func(b->code, code_region_clear);
	b->pre = g_array_new(FALSE, TRUE, sizeof(CodeRegion));
	g_array_set_clear_func(b->pre, code_region_clear);
	b->prefixes = g_array_new(FALSE, TRUE, sizeof(PrefixMark));
	b->max_text = (max_text > 0) ? max_text : LATTICE_RICH_TEXT_MAX_TEXT;
	return b;
}

void
lattice_rich_builder_free(
	LatticeRichBuilder *builder
){
	if (builder == NULL)
		return;
	g_string_free(builder->text, TRUE);
	g_array_unref(builder->runs);
	g_array_unref(builder->code);
	g_array_unref(builder->pre);
	g_array_unref(builder->prefixes);
	g_free(builder->prefix);
	g_free(builder);
}

/*
 * is_stripped_char:
 *
 * Characters that never reach any output: C0 controls other than newline
 * and tab, DEL, C1 controls, and the bidi embedding/override/isolate
 * controls a sender could use to make text read differently from what it
 * is (a link text displayed backwards, a file name with a fake
 * extension).
 */
static gboolean
is_stripped_char(
	gunichar c
){
	if (c == '\n' || c == '\t')
		return FALSE;
	if (c < 0x20 || c == 0x7f)
		return TRUE;
	if (c >= 0x80 && c <= 0x9f)
		return TRUE;
	if (c >= 0x202a && c <= 0x202e)
		return TRUE;
	if (c >= 0x2066 && c <= 0x2069)
		return TRUE;
	return FALSE;
}

gchar *
lattice_rich_strip_controls(
	const gchar *text,
	gssize       len
){
	GString *out;
	const gchar *p;
	const gchar *end;

	if (text == NULL)
		return g_strdup("");
	if (len < 0)
		len = (gssize)strlen(text);
	out = g_string_sized_new((gsize)len);
	end = text + len;
	for (p = text; p < end; p = g_utf8_next_char(p))
	{
		gunichar c;

		c = g_utf8_get_char(p);
		if (is_stripped_char(c))
			continue;
		g_string_append_len(out, p, g_utf8_next_char(p) - p);
	}
	return g_string_free(out, FALSE);
}

/*
 * add_run:
 *
 * Records [start, end) with the given attributes, merging with the
 * previous run when it is contiguous and identical.  Unstyled text with no
 * colour and no link gets no run at all.
 */
static void
add_run(
	LatticeRichBuilder *b,
	gsize               start,
	gsize               end,
	guint               style,
	const gchar        *fg,
	const gchar        *bg,
	const gchar        *link
){
	Run run;
	guint heading;

	if (end <= start)
		return;
	if (style == 0 && fg == NULL && bg == NULL && link == NULL)
		return;
	heading = (style & LATTICE_TEXT_STYLE_HEADING) != 0 ? CLAMP(b->heading, 1, 6) : 0;
	/* each custom emoji is its own run: a frontend replaces it by one image */
	if (b->runs->len > 0 && (style & LATTICE_TEXT_STYLE_EMOTE) == 0)
	{
		Run *last;

		last = &g_array_index(b->runs, Run, b->runs->len - 1);
		if (last->end == start && last->style == style && last->heading == heading && g_strcmp0(last->fg, fg) == 0 &&
		    g_strcmp0(last->bg, bg) == 0 && g_strcmp0(last->link, link) == 0)
		{
			last->end = end;
			return;
		}
	}
	run.start = start;
	run.end = end;
	run.style = style;
	run.token = 0;
	run.heading = heading;
	run.fg = g_strdup(fg);
	run.bg = g_strdup(bg);
	run.link = g_strdup(link);
	g_array_append_val(b->runs, run);
}

/*
 * raw_append:
 *
 * Appends already-clean UTF-8, honouring the size cap: past the cap the
 * builder is full and the text is cut at the last whole character that
 * fits.  Returns FALSE once full.
 */
static gboolean
raw_append(
	LatticeRichBuilder *b,
	const gchar        *text,
	gsize               len,
	guint               style,
	const gchar        *fg,
	const gchar        *bg,
	const gchar        *link
){
	gsize start;
	gsize room;

	if (b->full)
		return FALSE;
	start = b->text->len;
	room = (b->max_text > start) ? b->max_text - start : 0;
	if (len > room)
	{
		const gchar *cut;

		/* back up to a character boundary inside the room */
		cut = text + room;
		while (cut > text && ((guchar)*cut & 0xc0) == 0x80)
			cut--;
		len = (gsize)(cut - text);
		b->full = TRUE;
	}
	g_string_append_len(b->text, text, (gssize)len);
	add_run(b, start, b->text->len, style, fg, bg, link);
	return !b->full;
}

static gboolean
ends_with_newline(
	LatticeRichBuilder *b
){
	return b->text->len == 0 || b->text->str[b->text->len - 1] == '\n';
}

/*
 * flush_breaks:
 *
 * Writes the pending breaks, but never at the start of the text: a
 * message never opens with a blank line.  Counts the newlines already at
 * the end so two requests do not stack up into three blank lines.
 */
static void
flush_breaks(
	LatticeRichBuilder *b
){
	guint have;
	gsize i;

	if (b->pending == 0)
		return;
	if (b->text->len == 0)
	{
		b->pending = 0;
		return;
	}
	have = 0;
	for (i = b->text->len; i > 0 && b->text->str[i - 1] == '\n' && have < 2; i--)
		have++;
	while (have < b->pending)
	{
		raw_append(b, "\n", 1, 0, NULL, NULL, NULL);
		have++;
	}
	b->pending = 0;
}

static void
write_prefix(
	LatticeRichBuilder *b
){
	if (b->prefix != NULL && *b->prefix != '\0')
	{
		PrefixMark mark;

		mark.start = b->text->len;
		raw_append(b, b->prefix, strlen(b->prefix), LATTICE_TEXT_STYLE_DIM, NULL, NULL, NULL);
		mark.len = b->text->len - mark.start;
		if (mark.len > 0)
			g_array_append_val(b->prefixes, mark);
	}
}

void
lattice_rich_builder_append(
	LatticeRichBuilder *builder,
	const gchar        *text,
	gssize              len,
	guint               style,
	const gchar        *fg,
	const gchar        *bg,
	const gchar        *link
){
	g_autofree gchar *clean = NULL;
	const gchar *p;
	const gchar *line;

	if (text == NULL || builder->full)
		return;
	clean = lattice_rich_strip_controls(text, len);
	if (*clean == '\0')
		return;
	flush_breaks(builder);

	/*
	 * Line by line, so the prefix (quote bars, list indentation) is
	 * written at the start of every line, including the lines of a
	 * preformatted block.
	 */
	line = clean;
	while (*line != '\0' && !builder->full)
	{
		gsize n;

		p = strchr(line, '\n');
		n = (p != NULL) ? (gsize)(p - line) : strlen(line);
		if (n > 0)
		{
			if (ends_with_newline(builder))
				write_prefix(builder);
			raw_append(builder, line, n, style, fg, bg, link);
		}
		if (p == NULL)
			break;
		raw_append(builder, "\n", 1, 0, NULL, NULL, NULL);
		line = p + 1;
	}
}

void
lattice_rich_builder_request_break(
	LatticeRichBuilder *builder,
	guint               lines
){
	if (lines > 2)
		lines = 2;
	if (lines > builder->pending)
		builder->pending = lines;
}

void
lattice_rich_builder_newline(
	LatticeRichBuilder *builder
){
	flush_breaks(builder);
	raw_append(builder, "\n", 1, 0, NULL, NULL, NULL);
}

void
lattice_rich_builder_set_prefix(
	LatticeRichBuilder *builder,
	const gchar        *prefix
){
	g_free(builder->prefix);
	builder->prefix = g_strdup(prefix);
}

gboolean
lattice_rich_builder_at_line_start(
	LatticeRichBuilder *builder
){
	return builder->pending > 0 || ends_with_newline(builder);
}

gboolean
lattice_rich_builder_is_full(
	LatticeRichBuilder *builder
){
	return builder->full;
}

gsize
lattice_rich_builder_get_length(
	LatticeRichBuilder *builder
){
	return builder->text->len;
}

/* The regions of @regions past @length go, one across it ends there. */
static void
truncate_regions(
	GArray *regions,
	gsize   length
){
	guint i;

	for (i = regions->len; i > 0; i--)
	{
		CodeRegion *region = &g_array_index(regions, CodeRegion, i - 1);

		if (region->start >= length)
			g_array_remove_index(regions, i - 1);
		else if (region->end > length)
			region->end = length;
	}
}

/*
 * lattice_rich_builder_truncate:
 *
 * Takes the text back to @length bytes (a character boundary the caller
 * had from lattice_rich_builder_get_length()): runs and code regions past
 * it go, one across it ends there.  The sanitizer rewrites a table it
 * collected this way.
 */
void
lattice_rich_builder_truncate(
	LatticeRichBuilder *builder,
	gsize               length
){
	guint i;

	if (length >= builder->text->len)
		return;
	g_string_truncate(builder->text, length);
	for (i = builder->runs->len; i > 0; i--)
	{
		Run *run = &g_array_index(builder->runs, Run, i - 1);

		if (run->start >= length)
			g_array_remove_index(builder->runs, i - 1);
		else if (run->end > length)
			run->end = length;
	}
	truncate_regions(builder->code, length);
	truncate_regions(builder->pre, length);
	while (builder->prefixes->len > 0 &&
	       g_array_index(builder->prefixes, PrefixMark, builder->prefixes->len - 1).start >= length)
		g_array_set_size(builder->prefixes, builder->prefixes->len - 1);
	builder->full = FALSE;
}

/*
 * lattice_rich_builder_set_heading:
 *
 * The level (1..6) of the heading being written: runs appended with
 * %LATTICE_TEXT_STYLE_HEADING carry it (an out-of-range level is
 * clamped).  Other runs ignore it.
 */
void
lattice_rich_builder_set_heading(
	LatticeRichBuilder *builder,
	guint               level
){
	builder->heading = level;
}

const gchar *
lattice_rich_builder_peek_text(
	LatticeRichBuilder *builder
){
	return builder->text->str;
}

/*
 * append_markup_attrs:
 *
 * The Pango attributes of one run.  Returns FALSE if the run needs no
 * <span> at all.
 */
static gboolean
append_markup_attrs(
	GString     *out,
	const Run   *run,
	const gchar *mono
){
	gsize before;
	g_autofree gchar *family = NULL;

	before = out->len;
	if (run->style & (LATTICE_TEXT_STYLE_BOLD | LATTICE_TEXT_STYLE_HEADING | LATTICE_TEXT_STYLE_MENTION))
		g_string_append(out, " weight=\"bold\"");
	/* one size per level, h1 the largest; h5 and h6 are body-sized and
	 * smaller (bold tells them from text) */
	if (run->style & LATTICE_TEXT_STYLE_HEADING)
	{
		static const gchar *const sizes[] = { "150%", "150%", "130%", "115%", "105%", "100%", "90%" };

		g_string_append_printf(out, " size=\"%s\"", sizes[MIN(run->heading, 6u)]);
	}
	if (run->style & LATTICE_TEXT_STYLE_ITALIC)
		g_string_append(out, " style=\"italic\"");
	if (run->style & LATTICE_TEXT_STYLE_UNDERLINE)
		g_string_append(out, " underline=\"single\"");
	if (run->style & LATTICE_TEXT_STYLE_STRIKETHROUGH)
		g_string_append(out, " strikethrough=\"true\"");
	if (run->style & (LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_MATHS))
	{
		/* ui.monospace_font is a Pango description ("JetBrains Mono 10"):
		 * as font_family it named no family and fell back */
		if (mono != NULL && *mono != '\0')
		{
			family = g_markup_escape_text(mono, -1);
			g_string_append_printf(out, " font=\"%s\"", family);
		}
		else
			g_string_append(out, " font_family=\"monospace\"");
	}
	if (run->style & LATTICE_TEXT_STYLE_SUPERSCRIPT)
		g_string_append(out, " rise=\"4000\" size=\"smaller\"");
	else if (run->style & LATTICE_TEXT_STYLE_SUBSCRIPT)
		g_string_append(out, " rise=\"-3000\" size=\"smaller\"");
	if (run->style & LATTICE_TEXT_STYLE_SPOILER)
	{
		/* Unreadable until a frontend reveals it: same ink as paper. */
		g_string_append(out, " foreground=\"#808080\" background=\"#808080\"");
	}
	else
	{
		/* Colours were validated as #rrggbb by whoever made the run; a
		 * code token takes the render style's colour (the theme's), but
		 * Slack's blocks are one neutral colour */
		LatticeRenderStyle *look = lattice_render_style_get_default();
		guint token = (lattice_render_style_get_code_style(look) != LATTICE_CODE_STYLE_SLACK)
		              ? run->token : LATTICE_CODE_TOKEN_NONE;
		const gchar *token_fg = (run->fg == NULL && token != LATTICE_CODE_TOKEN_NONE)
		                        ? lattice_render_style_get_code_color(look, token) : NULL;

		if (run->fg != NULL)
			g_string_append_printf(out, " foreground=\"%s\"", run->fg);
		else if (token_fg != NULL)
			g_string_append_printf(out, " foreground=\"%s\"", token_fg);
		if (token == LATTICE_CODE_TOKEN_COMMENT && (run->style & LATTICE_TEXT_STYLE_ITALIC) == 0)
			g_string_append(out, " style=\"italic\"");
		if (run->bg != NULL)
			g_string_append_printf(out, " background=\"%s\"", run->bg);
		/* a mention is a pill: a tinted background readable on any palette */
		else if (run->style & LATTICE_TEXT_STYLE_MENTION)
			g_string_append(out, " background=\"" LATTICE_RICH_TEXT_PILL_COLOR "\" bgalpha=\"22%\"");
	}
	if (run->style & LATTICE_TEXT_STYLE_DIM)
		g_string_append(out, " alpha=\"60%\"");
	return out->len > before;
}

static void
append_escaped(
	GString     *out,
	const gchar *text,
	gsize        len
){
	g_autofree gchar *esc = NULL;

	esc = g_markup_escape_text(text, (gssize)len);
	g_string_append(out, esc);
}

/* Whether a run is inline code: not of a code block or a table's grid. */
static gboolean
is_inline_code(
	const Run *run
){
	return (run->style & LATTICE_TEXT_STYLE_CODE) != 0 &&
	       (run->style & (LATTICE_TEXT_STYLE_CODE_BLOCK | LATTICE_TEXT_STYLE_TABLE)) == 0;
}

/*
 * note_inline_code:
 *
 * Lists the inline code @run, shown at [@start, @end) of the markup's
 * text, in @found.  Runs that touch are one piece of code (`<code>a<b>b
 * </b></code>`), which is part of a link when any of it is.  A spoiler is
 * left out: a colour put on it would show what it hides.
 */
static void
note_inline_code(
	GListStore *found,
	const Run  *run,
	guint       start,
	guint       end
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(found));
	g_autoptr(LatticeTextSpan) span = NULL;

	if (!is_inline_code(run) || (run->style & LATTICE_TEXT_STYLE_SPOILER) != 0)
		return;
	if (n > 0)
	{
		g_autoptr(LatticeTextSpan) last = g_list_model_get_item(G_LIST_MODEL(found), n - 1);

		if (last->end == start)
		{
			last->end = end;
			last->style |= run->style;
			if (last->foreground == NULL)
				last->foreground = g_strdup(run->fg);
			return;
		}
	}
	if (n >= LATTICE_RICH_TEXT_MAX_INLINE_CODE)
		return;
	span = lattice_text_span_new(start, end, (LatticeTextStyle)run->style, run->fg, run->bg, NULL);
	g_list_store_append(found, span);
}

/*
 * build_markup:
 *
 * Pango markup from the text and its runs.  Each run is wrapped in at most
 * one <a> and one <span>, opened and closed around that run alone, so the
 * result is balanced whatever the runs are.  The inline code is listed in
 * @inline_code (note_inline_code()) unless that is NULL.
 */
static gchar *
build_markup(
	const gchar *text,
	gsize        len,
	GArray      *runs,
	const gchar *mono,
	gboolean     objects,
	GListStore  *inline_code
){
	GString *out;
	gsize pos;
	gsize padding = 0;   /* bytes the pills so far added to the text */
	guint i;

	out = g_string_sized_new(len + len / 4 + 16);
	pos = 0;
	for (i = 0; i < runs->len; i++)
	{
		const Run *run;
		GString *attrs;
		gboolean has_attrs;
		gsize before = padding;

		run = &g_array_index(runs, Run, i);
		if (run->start > pos)
			append_escaped(out, text + pos, run->start - pos);
		/* with @objects, a custom emoji is one U+FFFC an image takes the place of */
		if (objects && (run->style & LATTICE_TEXT_STYLE_EMOTE) != 0)
		{
			g_string_append(out, LATTICE_RICH_TEXT_OBJECT);
			pos = run->end;
			continue;
		}
		/* an emoji's mxc:// image is not a link: the shortcode stays plain */
		if (run->link != NULL && (run->style & LATTICE_TEXT_STYLE_EMOTE) == 0)
		{
			g_autofree gchar *href = g_markup_escape_text(run->link, -1);

			g_string_append_printf(out, "<a href=\"%s\">", href);
		}
		attrs = g_string_new(NULL);
		has_attrs = append_markup_attrs(attrs, run, mono);
		if (has_attrs)
			g_string_append_printf(out, "<span%s>", attrs->str);
		/* pills get a thin space of padding on each side, inside the tint */
		if (run->style & LATTICE_TEXT_STYLE_MENTION)
			g_string_append(out, "\xe2\x80\x89");
		append_escaped(out, text + run->start, run->end - run->start);
		if (run->style & LATTICE_TEXT_STYLE_MENTION)
		{
			g_string_append(out, "\xe2\x80\x89");
			padding += 2 * strlen("\xe2\x80\x89");
		}
		/* a mention in code: its padding is part of it */
		if (inline_code != NULL)
			note_inline_code(inline_code, run, (guint)(run->start + before), (guint)(run->end + padding));
		if (has_attrs)
			g_string_append(out, "</span>");
		if (run->link != NULL && (run->style & LATTICE_TEXT_STYLE_EMOTE) == 0)
			g_string_append(out, "</a>");
		g_string_free(attrs, TRUE);
		pos = run->end;
	}
	if (pos < len)
		append_escaped(out, text + pos, len - pos);
	return g_string_free(out, FALSE);
}

/* ── blocks: quotes and code ─────────────────────────────────────────── */

typedef struct
{
	gsize start;     /* the line, [start, end), without its "\n" */
	gsize end;
	gint  depth;     /* quote bars in its prefix; -1: a blank line left out */
	guint code;      /* 1 + the code block it is a line of (builder->pre), 0: none */
	gsize cut_from;  /* its prefix, whose bars are cut (all of it before code) */
	gsize cut_to;
} QuoteLine;

/*
 * block_markup:
 *
 * The markup of the text's lines [@first, @last] with the quote bars in
 * their prefixes cut out (before a line of code the list's indentation
 * too: it is no part of the code): the text and the runs are copied
 * through a map of old offsets to new ones.  The blocks are made in
 * order: @run_from is the first run the next one can touch, so all of
 * them together look at each run about once.
 */
static gchar *
block_markup(
	LatticeRichBuilder *b,
	GArray             *lines,
	guint               first,
	guint               last,
	guint              *run_from,
	const gchar        *mono,
	GListStore         *inline_code
){
	gsize from = g_array_index(lines, QuoteLine, first).start;
	gsize to = g_array_index(lines, QuoteLine, last).end;
	g_autofree gsize *map = g_new0(gsize, to - from + 1);
	g_autoptr(GArray) runs = g_array_new(FALSE, TRUE, sizeof(Run));
	GString *text = g_string_sized_new(to - from);
	gchar *markup;
	guint l = first;
	gsize i;
	guint r;

	/* the kept bytes, and each old offset's new one */
	for (i = from; i < to; i++)
	{
		const QuoteLine *line;
		gboolean cut = FALSE;

		while (l < last && i >= g_array_index(lines, QuoteLine, l).end + 1)
			l++;
		line = &g_array_index(lines, QuoteLine, l);
		map[i - from] = text->len;
		if (line->code > 0 && i >= line->cut_from && i < line->cut_to)
			continue;
		if (i >= line->cut_from && i < line->cut_to &&
		    i + strlen(LATTICE_RICH_QUOTE_BAR) <= line->cut_to &&
		    strncmp(b->text->str + i, LATTICE_RICH_QUOTE_BAR, strlen(LATTICE_RICH_QUOTE_BAR)) == 0)
		{
			gsize k;

			for (k = 1; k < strlen(LATTICE_RICH_QUOTE_BAR); k++)
				map[i - from + k] = text->len;
			i += strlen(LATTICE_RICH_QUOTE_BAR) - 1;
			cut = TRUE;
		}
		if (!cut)
			g_string_append_c(text, b->text->str[i]);
	}
	map[to - from] = text->len;

	/* the runs over the block, moved */
	while (*run_from < b->runs->len && g_array_index(b->runs, Run, *run_from).end <= from)
	{
		b->steps++;
		(*run_from)++;
	}
	for (r = *run_from; r < b->runs->len; r++)
	{
		const Run *run = &g_array_index(b->runs, Run, r);
		Run moved;

		b->steps++;
		if (run->start >= to)
			break;
		moved = *run;
		moved.start = map[MAX(run->start, from) - from];
		moved.end = map[MIN(run->end, to) - from];
		if (moved.end <= moved.start)
			continue;
		/* borrowed strings: the array has no clear function */
		g_array_append_val(runs, moved);
	}
	markup = build_markup(text->str, text->len, runs, mono, FALSE, inline_code);
	g_string_free(text, TRUE);
	return markup;
}

/*
 * compute_blocks:
 *
 * The text's lines with their quote depths (the bars in the prefix the
 * builder wrote at their start) and the code block they are in, grouped
 * into blocks of one depth and one code block.  A blank line goes with
 * its neighbours when they are in one block, and is left out between two.
 * Nothing when no line is quoted and no code is drawn apart from the text
 * (lattice_render_style_get_code_style()).
 */
static void
compute_blocks(
	LatticeRichBuilder *b,
	LatticeRichText    *self,
	const gchar        *mono
){
	g_autoptr(GArray) lines = g_array_new(FALSE, TRUE, sizeof(QuoteLine));
	const gchar *text = b->text->str;
	gsize len = b->text->len;
	gsize pos = 0;
	guint mark = 0;
	gboolean any = FALSE;
	gboolean code = lattice_render_style_get_code_style(lattice_render_style_get_default()) !=
	                LATTICE_CODE_STYLE_PLAIN;
	guint run = 0;
	guint pre = 0;
	guint i;

	for (i = 0; code && !any && i < b->runs->len; i++)
	{
		const Run *r = &g_array_index(b->runs, Run, i);

		b->steps++;
		any = is_inline_code(r) || (r->style & LATTICE_TEXT_STYLE_CODE_BLOCK) != 0;
	}

	while (pos <= len)
	{
		const gchar *nl = memchr(text + pos, '\n', len - pos);
		QuoteLine line;

		memset(&line, 0, sizeof line);
		line.start = pos;
		line.end = (nl != NULL) ? (gsize)(nl - text) : len;
		line.cut_from = line.cut_to = pos;
		while (mark < b->prefixes->len && g_array_index(b->prefixes, PrefixMark, mark).start < pos)
			mark++;
		if (mark < b->prefixes->len && g_array_index(b->prefixes, PrefixMark, mark).start == pos)
		{
			const PrefixMark *m = &g_array_index(b->prefixes, PrefixMark, mark);
			const gchar *p = text + m->start;
			const gchar *stop = text + MIN(m->start + m->len, len);

			line.cut_to = MIN(m->start + m->len, len);
			while ((p = g_strstr_len(p, stop - p, LATTICE_RICH_QUOTE_BAR)) != NULL)
			{
				line.depth++;
				p += strlen(LATTICE_RICH_QUOTE_BAR);
			}
		}
		if (line.depth > 0)
			any = TRUE;
		/* the code block whose text this line is; a line that began before
		 * the block did (the "• " of a list item) is not one of it */
		while (code && pre < b->pre->len && g_array_index(b->pre, CodeRegion, pre).end <= pos)
			pre++;
		if (code && pre < b->pre->len && g_array_index(b->pre, CodeRegion, pre).start <= pos)
			line.code = pre + 1;
		/* blank: decided below */
		if (line.end == line.start)
			line.depth = -2;
		g_array_append_val(lines, line);
		if (nl == NULL)
			break;
		pos = line.end + 1;
	}
	if (!any)
		return;

	/* blank lines: their neighbours' block when they agree, else left
	 * out; the ones that follow each other are decided together */
	{
		gint before = -1;
		guint before_code = 0;

		i = 0;
		while (i < lines->len)
		{
			gint depth = g_array_index(lines, QuoteLine, i).depth;
			gint after;
			guint after_code;
			guint k;

			b->steps++;
			if (depth != -2)
			{
				before = depth;
				before_code = g_array_index(lines, QuoteLine, i).code;
				i++;
				continue;
			}
			for (k = i; k < lines->len && g_array_index(lines, QuoteLine, k).depth == -2; k++)
				b->steps++;
			after = (k < lines->len) ? g_array_index(lines, QuoteLine, k).depth : -1;
			after_code = (k < lines->len) ? g_array_index(lines, QuoteLine, k).code : 0;
			for (; i < k; i++)
			{
				QuoteLine *blank = &g_array_index(lines, QuoteLine, i);

				blank->depth = (before >= 0 && before == after && before_code == after_code) ? before : -1;
				blank->code = before_code;
			}
		}
	}

	self->blocks = g_ptr_array_new_with_free_func(block_free);
	i = 0;
	while (i < lines->len)
	{
		guint first = i;
		Block *block;
		gint d = g_array_index(lines, QuoteLine, i).depth;
		guint in = g_array_index(lines, QuoteLine, i).code;

		if (d < 0)
		{
			i++;
			continue;
		}
		while (i + 1 < lines->len && g_array_index(lines, QuoteLine, i + 1).depth == d &&
		       g_array_index(lines, QuoteLine, i + 1).code == in)
			i++;
		block = g_new0(Block, 1);
		block->depth = (guint)d;
		block->code = in > 0;
		if (in > 0)
			block->language = g_strdup(g_array_index(b->pre, CodeRegion, in - 1).language);
		else if (code)
			block->inline_code = g_list_store_new(LATTICE_TYPE_TEXT_SPAN);
		block->markup = block_markup(b, lines, first, i, &run, mono, block->inline_code);
		if (block->inline_code != NULL && g_list_model_get_n_items(G_LIST_MODEL(block->inline_code)) == 0)
			g_clear_object(&block->inline_code);
		g_ptr_array_add(self->blocks, block);
		i++;
	}
}

guint64
lattice_rich_text_get_steps_internal(
	LatticeRichText *self
){
	return self->steps;
}

/*
 * lattice_rich_builder_finish:
 *
 * Trailing breaks are dropped (they were never flushed); a truncated text
 * ends in an ellipsis.  Takes ownership of @html.
 */
LatticeRichText *
lattice_rich_builder_finish(
	LatticeRichBuilder *builder,
	gchar              *html,
	const gchar        *monospace_family,
	gboolean            truncated
){
	LatticeRichText *self;
	guint i;

	self = g_object_new(LATTICE_TYPE_RICH_TEXT, NULL);
	if (builder->full)
		truncated = TRUE;

	/* trailing newlines left by block ends are not content */
	while (builder->text->len > 0 && builder->text->str[builder->text->len - 1] == '\n')
		g_string_truncate(builder->text, builder->text->len - 1);
	for (i = builder->runs->len; i > 0; i--)
	{
		Run *run;

		run = &g_array_index(builder->runs, Run, i - 1);
		if (run->start >= builder->text->len)
		{
			g_array_remove_index(builder->runs, i - 1);
			continue;
		}
		if (run->end > builder->text->len)
			run->end = builder->text->len;
	}
	if (truncated)
		g_string_append(builder->text, "\xe2\x80\xa6");
	/* code blocks that name their language: tokens */
	apply_code(builder);
	/* a quote, or code drawn apart: the text in blocks too */
	compute_blocks(builder, self, monospace_family);

	self->markup = build_markup(builder->text->str, builder->text->len, builder->runs, monospace_family, FALSE,
	                            NULL);
	for (i = 0; i < builder->runs->len; i++)
	{
		if ((g_array_index(builder->runs, Run, i).style & LATTICE_TEXT_STYLE_EMOTE) != 0)
		{
			self->object_markup = build_markup(builder->text->str, builder->text->len, builder->runs,
			                                   monospace_family, TRUE, NULL);
			break;
		}
	}
	for (i = 0; i < builder->runs->len; i++)
	{
		const Run *run;
		LatticeTextSpan *span;

		run = &g_array_index(builder->runs, Run, i);
		span = lattice_text_span_new((guint)run->start, (guint)run->end, (LatticeTextStyle)run->style,
		                             run->fg, run->bg, run->link);
		span->token = (LatticeCodeToken)run->token;
		span->heading_level = run->heading;
		g_list_store_append(self->spans, span);
		g_object_unref(span);
	}
	self->text = g_string_free(builder->text, FALSE);
	builder->text = NULL;
	self->html = (html != NULL) ? html : g_strdup("");
	self->truncated = truncated;
	self->steps = builder->steps;
	g_array_unref(builder->runs);
	g_array_unref(builder->code);
	g_array_unref(builder->pre);
	g_array_unref(builder->prefixes);
	g_free(builder->prefix);
	g_free(builder);
	return self;
}

/* ── plain bodies ────────────────────────────────────────────────────── */

/*
 * html_escape_append:
 *
 * HTML text escaping (also safe inside double-quoted attribute values).
 */
static void
html_escape_append(
	GString     *out,
	const gchar *text,
	gsize        len
){
	gsize i;

	for (i = 0; i < len; i++)
	{
		switch (text[i])
		{
		case '&':
			g_string_append(out, "&amp;");
			break;
		case '<':
			g_string_append(out, "&lt;");
			break;
		case '>':
			g_string_append(out, "&gt;");
			break;
		case '"':
			g_string_append(out, "&quot;");
			break;
		case '\'':
			g_string_append(out, "&#39;");
			break;
		case '\n':
			g_string_append(out, "<br>");
			break;
		default:
			g_string_append_c(out, text[i]);
		}
	}
}

/**
 * lattice_rich_text_new_from_plain:
 * @text: a plain `body`; untrusted, any bytes
 * @length: length of @text in bytes, or -1 if NUL-terminated
 * @monospace_family: (nullable): font family for code in the Pango
 *   markup (`ui.monospace_font`); %NULL or empty for "monospace"
 *
 * Renders a plain message body: invalid UTF-8 is repaired, control and
 * bidi override characters are dropped, and `http(s)://` URLs become
 * links (see lattice_text_find_links(); `mxc://` is never linked).  The
 * HTML carries `<br>` for newlines.
 *
 * Returns: (transfer full): the rendered text
 */
LatticeRichText *
lattice_rich_text_new_from_plain(
	const gchar *text,
	gssize       length,
	const gchar *monospace_family
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *clean = NULL;
	g_autoptr(GListModel) links = NULL;
	LatticeRichBuilder *b;
	GString *html;
	gsize pos;
	gsize len;
	guint i;
	guint n;
	gboolean cut;

	cut = FALSE;
	if (text == NULL)
	{
		text = "";
		length = 0;
	}
	if (length < 0)
		length = (gssize)strlen(text);
	if ((gsize)length > LATTICE_RICH_TEXT_MAX_TEXT * 2)
	{
		length = LATTICE_RICH_TEXT_MAX_TEXT * 2;
		cut = TRUE;
	}
	valid = g_utf8_make_valid(text, length);
	clean = lattice_rich_strip_controls(valid, -1);
	len = strlen(clean);

	b = lattice_rich_builder_new(LATTICE_RICH_TEXT_MAX_TEXT);
	html = g_string_sized_new(len + 16);
	links = lattice_text_find_links(clean);
	n = g_list_model_get_n_items(links);
	pos = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(links, i);
		g_autofree gchar *href = NULL;
		gsize s;
		gsize e;

		s = lattice_text_span_get_start(span);
		e = lattice_text_span_get_end(span);
		if (s < pos || e > len)
			continue;
		lattice_rich_builder_append(b, clean + pos, (gssize)(s - pos), 0, NULL, NULL, NULL);
		html_escape_append(html, clean + pos, s - pos);
		lattice_rich_builder_append(b, clean + s, (gssize)(e - s), LATTICE_TEXT_STYLE_LINK, NULL, NULL,
		                            lattice_text_span_get_link(span));
		g_string_append(html, "<a href=\"");
		html_escape_append(html, lattice_text_span_get_link(span), strlen(lattice_text_span_get_link(span)));
		g_string_append(html, "\">");
		html_escape_append(html, clean + s, e - s);
		g_string_append(html, "</a>");
		pos = e;
	}
	lattice_rich_builder_append(b, clean + pos, (gssize)(len - pos), 0, NULL, NULL, NULL);
	html_escape_append(html, clean + pos, len - pos);
	return lattice_rich_builder_finish(b, g_string_free(html, FALSE), monospace_family, cut);
}
