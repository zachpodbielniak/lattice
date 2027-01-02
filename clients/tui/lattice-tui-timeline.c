/* lattice-tui-timeline.c - the timeline pane
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Lays LatticeTimelineItem rows out into styled lines, newest at the
 * bottom:
 *
 *   ───────────── Today ─────────────
 *   Bob Martin  15:30
 *         Morning! Here is the repro for the scroll jump:
 *   15:31 ▎ Alice Chen: Ah, that is the focus trap …
 *         a continuation, its time in the gutter
 *         👍 3  [🎉 2]
 *
 * Runs, dividers, the unread marker, reply previews, edits, reactions
 * and send states are the model's; the body is the item's LatticeRichText
 * (plain text plus style spans), so bold, italic, code, links (with their
 * target shown when it differs from the text) and mentions keep their
 * meaning.  Media are "[image: name 1.2 MB]" placeholders ("[GIF: ...]"
 * for a GIF, whose first frame is all a terminal shows), plus the
 * BlurHash drawn inline on kitty or sixel terminals.
 *
 * Only the rows needed for the screen are laid out, walking back from the
 * newest, so a long history costs nothing until scrolled to.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* Rows an inline image takes. */
#define IMAGE_ROWS (8)

/* ── styled text ─────────────────────────────────────────────────────── */

/*
 * code_pair:
 *
 * The pair of code in the look the user chose (ui.code_style).  A cell
 * has no border, so the theme's and Slack's pill and box are their background; Claude
 * Code's inline code is the text's colour on it, its blocks plain text.  A
 * table's grid is no code: it looks the same in all of them.
 */
static gshort
code_pair(
	LatticeTextStyle style,
	LatticeCodeStyle look
){
	gboolean block = (style & LATTICE_TEXT_STYLE_CODE_BLOCK) != 0;

	if ((style & LATTICE_TEXT_STYLE_CODE) == 0 || (style & LATTICE_TEXT_STYLE_TABLE) != 0)
		return PAIR_CODE;
	switch (look)
	{
	case LATTICE_CODE_STYLE_SLACK:
		return block ? PAIR_CODE_BOX : PAIR_CODE_PILL;
	case LATTICE_CODE_STYLE_CLAUDE_CODE:
		return block ? PAIR_VIEW : PAIR_CODE_BOX;
	case LATTICE_CODE_STYLE_THEME:
		return block ? PAIR_CODE_BOX : PAIR_CODE;
	case LATTICE_CODE_STYLE_PLAIN:
	default:
		return PAIR_CODE;
	}
}

static void
style_to_curses(
	LatticeTextStyle  style,
	LatticeCodeStyle  look,
	attr_t           *attr,
	gshort           *pair
){
	if ((style & (LATTICE_TEXT_STYLE_BOLD | LATTICE_TEXT_STYLE_HEADING)) != 0)
		*attr |= A_BOLD;
	if ((style & LATTICE_TEXT_STYLE_ITALIC) != 0)
		*attr |= A_ITALIC;
	if ((style & LATTICE_TEXT_STYLE_UNDERLINE) != 0)
		*attr |= A_UNDERLINE;
	if ((style & (LATTICE_TEXT_STYLE_STRIKETHROUGH | LATTICE_TEXT_STYLE_DIM | LATTICE_TEXT_STYLE_QUOTE)) != 0)
		*attr |= A_DIM;
	if ((style & (LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_MATHS)) != 0)
		*pair = code_pair(style, look);
	if ((style & LATTICE_TEXT_STYLE_LINK) != 0)
	{
		*attr |= A_UNDERLINE;
		*pair = PAIR_LINK;
	}
	if ((style & LATTICE_TEXT_STYLE_MENTION) != 0)
	{
		*attr |= A_BOLD;
		*pair = PAIR_MENTION;
	}
	if ((style & LATTICE_TEXT_STYLE_SPOILER) != 0)
		*attr |= A_REVERSE;
	/* a custom emoji: its :shortcode:, set apart (no image in a text cell) */
	if ((style & LATTICE_TEXT_STYLE_EMOTE) != 0)
	{
		*attr |= A_BOLD;
		*pair = PAIR_MENTION;
	}
}

/*
 * token_to_curses:
 *
 * A highlighted code block's token in the theme's pairs (the same roles
 * the theme gives them in GTK: lattice_theme_get_code_color()): keywords
 * and preprocessor lines the accent, types the warning colour, functions
 * the link colour, strings the success colour, numbers and constants the
 * error colour, comments dim and italic.
 */
static void
token_to_curses(
	LatticeCodeToken  token,
	attr_t           *attr,
	gshort           *pair
){
	switch (token)
	{
	case LATTICE_CODE_TOKEN_KEYWORD:
	case LATTICE_CODE_TOKEN_PREPROC:
		*pair = PAIR_ACCENT;
		break;
	case LATTICE_CODE_TOKEN_TYPE:
		*pair = PAIR_WARNING;
		break;
	case LATTICE_CODE_TOKEN_FUNCTION:
		*pair = PAIR_LINK;
		break;
	case LATTICE_CODE_TOKEN_STRING:
		*pair = PAIR_SUCCESS;
		break;
	case LATTICE_CODE_TOKEN_NUMBER:
	case LATTICE_CODE_TOKEN_CONSTANT:
		*pair = PAIR_ERROR;
		break;
	case LATTICE_CODE_TOKEN_COMMENT:
		*attr |= A_DIM | A_ITALIC;
		break;
	case LATTICE_CODE_TOKEN_NONE:
	case LATTICE_CODE_TOKEN_COUNT:
	default:
		break;
	}
}

static void
add_seg(
	GPtrArray   *segs,
	const gchar *text,
	gsize        len,
	attr_t       attr,
	gshort       pair
){
	TuiSeg *seg;

	if (len == 0)
		return;
	seg = g_new0(TuiSeg, 1);
	seg->text = g_strndup(text, len);
	seg->attr = attr;
	seg->pair = pair;
	g_ptr_array_add(segs, seg);
}

static void
add_text(
	GPtrArray   *segs,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	add_seg(segs, text, strlen(text), attr, pair);
}

/* A spoiler is drawn as a blank bar of its width, never its text. */
static void
add_spoiler(
	GPtrArray   *segs,
	const gchar *text,
	gsize        len,
	attr_t       attr,
	gshort       pair
){
	g_autofree gchar *copy = g_strndup(text, len);
	g_autofree gchar *blank = g_strnfill((gsize)MAX(1, lattice_tui_text_width(copy)), ' ');

	add_seg(segs, blank, strlen(blank), attr, pair);
}

/*
 * rich_segs:
 *
 * The item's plain text cut at its span boundaries (byte offsets on
 * character boundaries, ordered, never overlapping) into styled segments.
 * Claude Code's look indents every line of a code block.
 */
static void
rich_segs(
	GPtrArray       *segs,
	LatticeRichText *rich,
	attr_t           base_attr,
	gshort           base_pair
){
	LatticeCodeStyle look = lattice_render_style_get_code_style(lattice_render_style_get_default());
	const gchar *text;
	GListModel *spans;
	gsize len;
	guint pos;
	guint i;
	gboolean code_line = FALSE;   /* the line being written has code of a block */

	text = lattice_rich_text_get_text(rich);
	len = strlen(text);
	spans = lattice_rich_text_get_spans(rich);
	pos = 0;
	for (i = 0; i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);
		guint start = MIN(lattice_text_span_get_start(span), (guint)len);
		guint end = MIN(lattice_text_span_get_end(span), (guint)len);
		attr_t attr = base_attr;
		gshort pair = base_pair;

		if (start < pos || end <= start)
			continue;
		add_seg(segs, text + pos, start - pos, base_attr, base_pair);
		style_to_curses(lattice_text_span_get_style(span), look, &attr, &pair);
		if (memchr(text + pos, '\n', start - pos) != NULL)
			code_line = FALSE;
		if (look == LATTICE_CODE_STYLE_CLAUDE_CODE && !code_line &&
		    (lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_CODE_BLOCK) != 0)
		{
			add_text(segs, "  ", A_NORMAL, PAIR_VIEW);
			code_line = TRUE;
		}
		token_to_curses(lattice_text_span_get_token(span), &attr, &pair);
		/* a terminal has one text size: h1 and h2 are also underlined */
		if (lattice_text_span_get_heading_level(span) >= 1 && lattice_text_span_get_heading_level(span) <= 2)
			attr |= A_UNDERLINE;
		if ((lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_SPOILER) != 0)
			add_spoiler(segs, text + start, end - start, attr, pair);
		else
			add_seg(segs, text + start, end - start, attr, pair);
		pos = end;
	}
	add_seg(segs, text + pos, len - pos, base_attr, base_pair);
}

static void
segs_free(
	GPtrArray *segs
){
	guint i;

	for (i = 0; i < segs->len; i++)
	{
		TuiSeg *seg = g_ptr_array_index(segs, i);

		g_free(seg->text);
		g_free(seg);
	}
	g_ptr_array_unref(segs);
}

typedef GPtrArray TuiSegArray;
G_DEFINE_AUTOPTR_CLEANUP_FUNC(TuiSegArray, segs_free)

/* ── one item ────────────────────────────────────────────────────────── */

static gint
gutter_width(
	LatticeTuiBackend *self
){
	return (self->time_format == LATTICE_TIME_FORMAT_12H) ? 9 : 6;
}

static gshort
sender_pair(
	LatticeTimelineItem *item
){
	return (gshort)(PAIR_HUE_0 + (gint)lattice_text_sender_hue(lattice_timeline_item_get_sender_id(item)));
}

/* "──── label ────" across the pane. */
static TuiLine *
divider_line(
	const gchar *label,
	gint         width,
	gshort       pair,
	attr_t       attr
){
	TuiLine *line;
	gint side;
	gint i;
	g_autoptr(GString) rule = g_string_new(NULL);
	g_autofree gchar *middle = g_strdup_printf(" %s ", label);

	side = MAX(2, (width - lattice_tui_text_width(middle)) / 2 - 1);
	for (i = 0; i < side; i++)
		g_string_append(rule, "\xe2\x94\x80");
	line = lattice_tui_line_new(0);
	line->center = TRUE;
	lattice_tui_line_add(line, rule->str, A_NORMAL, PAIR_DIM);
	lattice_tui_line_add(line, middle, attr, pair);
	lattice_tui_line_add(line, rule->str, A_NORMAL, PAIR_DIM);
	return line;
}

/* The body of a message as styled segments (emote prefix, media placeholder…). */
static TuiSegArray *
body_segs(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item
){
	GPtrArray *segs;
	LatticeTimelineItemKind kind;
	attr_t base_attr;
	gshort base_pair;
	const gchar *body;

	segs = g_ptr_array_new();
	kind = lattice_timeline_item_get_kind(item);
	body = lattice_timeline_item_get_body(item);
	base_attr = A_NORMAL;
	base_pair = PAIR_VIEW;

	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		/* a voice message: "[voice 0:12]" and its waveform; Enter plays it */
		if (lattice_timeline_item_get_is_voice(item))
		{
			g_autofree gchar *text = lattice_tui_voice_line(item);

			add_seg(segs, text, strlen(text), A_NORMAL, PAIR_ACCENT);
			return segs;
		}
		/* fall through */
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	{
		const gchar *what;
		const gchar *name;
		g_autofree gchar *size = NULL;
		g_autofree gchar *text = NULL;

		/* "GIF" for a GIF: the terminal draws its first frame only */
		what = lattice_tui_media_word(kind, lattice_timeline_item_get_media_mimetype(item));
		size = lattice_timeline_item_get_media_size(item) > 0
		       ? lattice_text_format_size(lattice_timeline_item_get_media_size(item)) : NULL;
		/* the file's name in the marker; a caption (spec v1.10) after it */
		name = (kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) ? body : lattice_timeline_item_get_media_filename(item);
		text = g_strdup_printf("[%s: %s%s%s]", what, name != NULL ? name : "", size != NULL ? " " : "",
		                       size != NULL ? size : "");
		add_seg(segs, text, strlen(text), A_NORMAL, PAIR_ACCENT);
		if (lattice_timeline_item_get_caption(item) != NULL)
		{
			add_text(segs, " ", A_NORMAL, PAIR_VIEW);
			add_text(segs, lattice_timeline_item_get_caption(item), A_NORMAL, PAIR_VIEW);
		}
		return segs;
	}
	case LATTICE_TIMELINE_ITEM_KIND_REDACTED:
		add_text(segs, "(message deleted)", A_ITALIC, PAIR_DIM);
		return segs;
	case LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE:
	{
		const gchar *detail = lattice_timeline_item_get_verification_detail(item);

		add_text(segs, "\xe2\x9c\x97 unable to decrypt this message", A_ITALIC, PAIR_ERROR);
		if (detail != NULL)
		{
			add_text(segs, ": ", A_NORMAL, PAIR_DIM);
			add_text(segs, detail, A_NORMAL, PAIR_DIM);
		}
		return segs;
	}
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
	{
		g_autofree gchar *prefix = g_strdup_printf("* %s ", lattice_timeline_item_get_sender_name(item));

		base_attr = A_ITALIC;
		add_seg(segs, prefix, strlen(prefix), A_ITALIC, sender_pair(item));
		break;
	}
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		base_pair = PAIR_DIM;
		break;
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		/* the question / description / game, bold, after a marker (lattice-tui-poll.c) */
		add_text(segs, lattice_tui_poll_prefix(item), A_BOLD, PAIR_ACCENT);
		base_attr = A_BOLD;
		break;
	default:
		break;
	}
	rich_segs(segs, lattice_timeline_item_get_rich_text(item), base_attr, base_pair);
	return segs;
}

/* " (edited)", " …" while sending, " ⚠" from an unverified device. */
static void
append_meta(
	GPtrArray           *segs,
	LatticeTimelineItem *item
){
	LatticeVerification trust;

	if (lattice_timeline_item_get_edited(item))
		add_text(segs, " (edited)", A_NORMAL, PAIR_DIM);
	/* the badges: \xe2\x9c\x93 verified, \xe2\x9a\xa0 not confirmed (\xe2\x9c\x97 is undecryptable, in the body) */
	trust = lattice_timeline_item_get_verification(item);
	/* only a sent event has a trust verdict: never "✓" on a failed echo */
	if (lattice_timeline_item_get_encrypted(item) &&
	    lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT)
	{
		if (trust == LATTICE_VERIFICATION_VERIFIED)
			add_text(segs, " \xe2\x9c\x93", A_NORMAL, PAIR_SUCCESS);
		else if (trust == LATTICE_VERIFICATION_UNVERIFIED)
			add_text(segs, " \xe2\x9a\xa0 unverified session", A_NORMAL, PAIR_WARNING);
		else if (trust == LATTICE_VERIFICATION_UNKNOWN_DEVICE)
			add_text(segs, " \xe2\x9a\xa0 unknown session", A_NORMAL, PAIR_WARNING);
		else if (trust == LATTICE_VERIFICATION_UNTRUSTED_FORWARDED)
			add_text(segs, " \xe2\x9a\xa0 sender not confirmed", A_NORMAL, PAIR_WARNING);
	}
	/* the room is encrypted, this message was not */
	if (lattice_timeline_item_get_cleartext_warning(item))
		add_text(segs, " \xe2\x9a\xa0 not encrypted", A_BOLD, PAIR_WARNING);
	if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENDING)
		add_text(segs, " \xe2\x80\xa6sending", A_NORMAL, PAIR_DIM);
}

/*
 * url_preview_lines:
 *
 * Under a message with a link preview: "▎ site", "▎ title" in bold and
 * "▎ description", each one cut line of plain text (the library cleaned
 * them; the drawing strips controls again).
 */
static void
url_preview_lines(
	LatticeTimelineItem *item,
	gint                 width,
	gint                 gutter,
	GPtrArray           *out
){
	LatticeUrlPreview *preview = lattice_timeline_item_get_url_preview(item);
	const gchar *texts[3];
	const gint attrs[3] = { A_NORMAL, A_BOLD, A_NORMAL };
	const gint pairs[3] = { PAIR_DIM, PAIR_VIEW, PAIR_VIEW };
	guint i;

	if (preview == NULL)
		return;
	texts[0] = lattice_url_preview_get_site_name(preview) != NULL ? lattice_url_preview_get_site_name(preview)
	                                                              : lattice_url_preview_get_url(preview);
	texts[1] = lattice_url_preview_get_title(preview);
	texts[2] = lattice_url_preview_get_description(preview);
	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		TuiLine *line;
		g_autofree gchar *cut = NULL;

		if (texts[i] == NULL)
			continue;
		line = lattice_tui_line_new(gutter);
		cut = lattice_tui_ellipsize(texts[i], MAX(8, width - gutter - 2));
		lattice_tui_line_add(line, "\xe2\x96\x8e ", A_BOLD, PAIR_ACCENT);
		lattice_tui_line_add(line, cut, attrs[i], pairs[i]);
		g_ptr_array_add(out, line);
	}
}

/*
 * video_line:
 *
 * Under a message that links a video (media.video.sites): "▶ YouTube
 * video, open-video plays it in your player".  The terminal draws no
 * video; the external player does.
 */
static void
video_line(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item,
	gint                 width,
	gint                 gutter,
	GPtrArray           *out
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_auto(GStrv) sites = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *site = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *cut = NULL;
	TuiLine *line;

	if (!lattice_config_get_boolean(config, "media.video.embeds"))
		return;
	sites = lattice_config_get_string_list(config, "media.video.sites");
	url = lattice_video_link_find(lattice_timeline_item_get_body(item), (const gchar * const *)sites);
	if (url == NULL)
		return;
	site = lattice_video_link_site_name(url);
	text = g_strdup_printf("%s video \xc2\xb7 M-x open-video plays it in your video player, C-x C-s saves it", site);
	cut = lattice_tui_ellipsize(text, MAX(8, width - gutter - 2));
	line = lattice_tui_line_new(gutter);
	lattice_tui_line_add(line, "\xe2\x96\xb6 ", A_BOLD, PAIR_ACCENT);
	lattice_tui_line_add(line, cut, A_NORMAL, PAIR_DIM);
	g_ptr_array_add(out, line);
}

/*
 * layout_item:
 *
 * The lines of one row, appended to @out.  @after_divider drops the
 * blank line a run start normally gets.
 */
static void
layout_item(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item,
	gboolean             after_divider,
	gint                 width,
	GPtrArray           *out
){
	LatticeTimelineItemKind kind;
	g_autoptr(TuiSegArray) segs = NULL;
	g_autofree gchar *at = NULL;
	gint gutter;
	guint first_body;
	GListModel *reactions;

	kind = lattice_timeline_item_get_kind(item);
	if (kind == LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER)
	{
		g_ptr_array_add(out, lattice_tui_line_new(0));
		g_ptr_array_add(out, divider_line(lattice_timeline_item_get_body(item), width, PAIR_DIM, A_BOLD));
		return;
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER)
	{
		g_ptr_array_add(out, divider_line("New messages", width, PAIR_ACCENT, A_BOLD));
		return;
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING)
	{
		TuiLine *line;

		/* liblattice's identity-reset notice, set off from the chat */
		g_ptr_array_add(out, lattice_tui_line_new(0));
		line = lattice_tui_line_new(2);
		lattice_tui_line_add(line, "\xe2\x9a\xa0 Encryption identity changed", A_BOLD, PAIR_WARNING);
		g_ptr_array_add(out, line);
		{
			g_autoptr(TuiSegArray) body = g_ptr_array_new();

			add_text(body, lattice_timeline_item_get_body(item), A_NORMAL, PAIR_WARNING);
			lattice_tui_wrap(out, body, width, 2, 2);
		}
		/* where it is answered: verify them, or accept the new identity */
		line = lattice_tui_line_new(2);
		lattice_tui_line_add(line, "M-x review-identities verifies them or accepts it", A_NORMAL, PAIR_DIM);
		g_ptr_array_add(out, line);
		return;
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_STATE || kind == LATTICE_TIMELINE_ITEM_KIND_CALL)
	{
		TuiLine *line = lattice_tui_line_new(0);

		line->center = TRUE;
		lattice_tui_line_add(line, lattice_timeline_item_get_body(item), A_NORMAL, PAIR_DIM);
		g_ptr_array_add(out, line);
		return;
	}

	gutter = gutter_width(self);
	at = lattice_text_time_label(lattice_timeline_item_get_timestamp(item), self->time_format);

	/* the run header: name and time */
	if (lattice_timeline_item_get_run_start(item))
	{
		TuiLine *header;

		if (!after_divider)
			g_ptr_array_add(out, lattice_tui_line_new(0));
		header = lattice_tui_line_new(0);
		lattice_tui_line_add(header, lattice_timeline_item_get_sender_name(item), A_BOLD,
		                     lattice_timeline_item_get_is_own(item) ? PAIR_ACCENT : sender_pair(item));
		lattice_tui_line_add(header, "  ", A_NORMAL, PAIR_VIEW);
		lattice_tui_line_add(header, at, A_NORMAL, PAIR_DIM);
		g_ptr_array_add(out, header);
	}

	/* the quoted reply */
	first_body = out->len;
	if (lattice_timeline_item_get_reply_to(item) != NULL)
	{
		TuiLine *quote = lattice_tui_line_new(gutter);
		const gchar *preview = lattice_timeline_item_get_reply_preview(item);
		g_autofree gchar *cut = lattice_tui_ellipsize(preview != NULL ? preview : "an earlier message",
		                                              width - gutter - 2);

		lattice_tui_line_add(quote, "\xe2\x96\x8e ", A_BOLD, PAIR_ACCENT);
		lattice_tui_line_add(quote, cut, A_DIM, PAIR_DIM);
		g_ptr_array_add(out, quote);
	}

	/* the body, wrapped past the gutter */
	segs = body_segs(self, item);
	append_meta(segs, item);
	lattice_tui_wrap(out, segs, width, gutter, gutter);
	/* a poll's answers, a location's coordinates and link */
	lattice_tui_poll_lines(self, item, width, gutter, out);
	/* a link preview (security.url_previews; never in encrypted rooms) */
	url_preview_lines(item, width, gutter, out);
	video_line(self, item, width, gutter, out);

	/* a continuation puts its time in the gutter of its first line */
	if (!lattice_timeline_item_get_run_start(item) && first_body < out->len)
	{
		TuiLine *first = g_ptr_array_index(out, first_body);
		TuiLine *stamped = lattice_tui_line_new(0);
		guint i;

		lattice_tui_line_add(stamped, at, A_NORMAL, PAIR_DIM);
		lattice_tui_line_add(stamped, " ", A_NORMAL, PAIR_VIEW);
		/* pad to the gutter, then the line's own segments */
		while (lattice_tui_line_width(stamped) < gutter)
			lattice_tui_line_add(stamped, " ", A_NORMAL, PAIR_VIEW);
		for (i = 0; i < first->segs->len; i++)
		{
			TuiSeg *seg = g_ptr_array_index(first->segs, i);

			lattice_tui_line_add(stamped, seg->text, seg->attr, seg->pair);
		}
		lattice_tui_line_free(first);
		out->pdata[first_body] = stamped;
	}

	/* an inline image on graphics terminals: rows reserved under the caption;
	 * the BlurHash first, the real thumbnail once liblattice fetched it */
	if (self->gfx != TUI_GFX_NONE &&
	    (lattice_timeline_item_get_media_blurhash(item) != NULL || lattice_timeline_item_get_media_mxc(item) != NULL) &&
	    (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) &&
	    !lattice_app_get_media_shown(self->app, self->room_id, item))
	{
		TuiLine *hidden = lattice_tui_line_new(gutter);

		lattice_tui_line_add(hidden, "picture hidden in this room (M-x toggle-room-media)", A_NORMAL, PAIR_DIM);
		g_ptr_array_add(out, hidden);
	}
	else if (self->gfx != TUI_GFX_NONE &&
	    (lattice_timeline_item_get_media_blurhash(item) != NULL || lattice_timeline_item_get_media_mxc(item) != NULL) &&
	    (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER))
	{
		TuiLine *slot = lattice_tui_line_new(gutter);
		gint i;

		slot->image_hash = g_strdup(lattice_timeline_item_get_media_blurhash(item) != NULL
		                            ? lattice_timeline_item_get_media_blurhash(item) : "");
		slot->image_mxc = g_strdup(lattice_timeline_item_get_media_mxc(item));
		slot->image_w = lattice_timeline_item_get_media_width(item);
		slot->image_h = lattice_timeline_item_get_media_height(item);
		slot->image_rows = IMAGE_ROWS;
		g_ptr_array_add(out, slot);
		for (i = 1; i < IMAGE_ROWS; i++)
			g_ptr_array_add(out, lattice_tui_line_new(gutter));
	}

	/* failed: say so, and how to retry */
	if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED)
	{
		TuiLine *failed = lattice_tui_line_new(gutter);
		const gchar *reason = lattice_timeline_item_get_send_error(item);

		/* written in an earlier run, and what the retry may do */
		if (lattice_timeline_item_get_held(item) == LATTICE_HELD_STATE_MAYBE_SENT)
			reason = "may have been sent already";
		else if (lattice_timeline_item_get_held(item) == LATTICE_HELD_STATE_UNSENT)
			reason = "not sent before lattice closed";
		/* the library's reason (plain text, no secrets), else a generic line */
		lattice_tui_line_add(failed, "\xe2\x9c\x97 ", A_BOLD, PAIR_ERROR);
		lattice_tui_line_add(failed, reason != NULL ? reason : "not sent", A_BOLD, PAIR_ERROR);
		lattice_tui_line_add(failed, self->vi ? "  R retry \xc2\xb7 X discard" : "  Alt+R retry \xc2\xb7 Alt+d discard",
		                     A_NORMAL, PAIR_DIM);
		g_ptr_array_add(out, failed);
	}

	/* reactions: the own ones bracketed and highlighted */
	reactions = lattice_timeline_item_get_reactions(item);
	if (g_list_model_get_n_items(reactions) > 0)
	{
		TuiLine *line = lattice_tui_line_new(gutter);
		guint i;

		for (i = 0; i < g_list_model_get_n_items(reactions); i++)
		{
			g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);
			gboolean mine = lattice_reaction_get_mine(r);
			g_autofree gchar *name = self->controller != NULL
				? lattice_chat_controller_name_reaction(self->controller, r)
				: g_strdup(lattice_reaction_get_key(r));
			g_autofree gchar *chip = g_strdup_printf("%s%s %u%s", mine ? "[" : "", name,
			                                         lattice_reaction_get_count(r), mine ? "]" : "");

			if (i > 0)
				lattice_tui_line_add(line, "  ", A_NORMAL, PAIR_VIEW);
			lattice_tui_line_add(line, chip, mine ? A_BOLD : A_NORMAL, mine ? PAIR_ACCENT : PAIR_DIM);
		}
		g_ptr_array_add(out, line);
	}

	/* a thread under its root: "↳ 3 replies · Bob: …  (2 new)"; T lists threads */
	if (self->thread_root == NULL && lattice_timeline_item_get_thread(item) != NULL &&
	    lattice_thread_get_reply_count(lattice_timeline_item_get_thread(item)) > 0)
	{
		LatticeThread *thread = lattice_timeline_item_get_thread(item);
		g_autofree gchar *summary = lattice_thread_describe(thread);
		g_autofree gchar *text = g_strdup_printf("\xe2\x86\xb3 %s", summary);
		TuiLine *line = lattice_tui_line_new(gutter);

		lattice_tui_line_add(line, text, A_NORMAL, PAIR_LINK);
		if (lattice_thread_get_unread_count(thread) > 0)
		{
			g_autofree gchar *n = g_strdup_printf("  %u new", lattice_thread_get_unread_count(thread));

			lattice_tui_line_add(line, n, A_BOLD,
			                     lattice_thread_get_highlight_count(thread) > 0 ? PAIR_BADGE_HIGHLIGHT : PAIR_BADGE);
		}
		g_ptr_array_add(out, line);
	}
}

/* ── read receipts ───────────────────────────────────────────────────── */

/* Columns kept free on the right of a message's lines for its readers:
 * TUI_RECEIPT_READERS initials ("AB ") and a "+NN". */
#define TUI_RECEIPT_READERS (3)
#define TUI_RECEIPT_COLS    (TUI_RECEIPT_READERS * 3 + 4)

/* A reader's initials: the first letters of the first two words of the
 * name (one when it is one word), upper-cased. */
static gchar *
initials(
	const gchar *name
){
	GString *out = g_string_new(NULL);
	const gchar *p = name;
	gboolean at_word = TRUE;

	if (*p == '@')
		p++;
	for (; *p != '\0' && g_utf8_strlen(out->str, -1) < 2; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isalnum(c))
		{
			if (at_word)
				g_string_append_unichar(out, g_unichar_toupper(c));
			at_word = FALSE;
		}
		else
			at_word = TRUE;
		if (c == ':')
			break;
	}
	if (out->len == 0)
		g_string_append(out, "?");
	return g_string_free(out, FALSE);
}

/*
 * add_receipts:
 *
 * ui.show_read_receipts: the people whose newest read receipt is @item
 * (=read-by=; the model moves each down to the newest event they read)
 * against the right edge of the item's last line, as initials in their
 * name colours, at most TUI_RECEIPT_READERS, then "+N".  The item's text
 * was wrapped TUI_RECEIPT_COLS narrower, so they always fit.
 */
static void
add_receipts(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item,
	TuiLine             *line
){
	const gchar * const *ids = lattice_timeline_item_get_read_by(item);
	GListModel *members;
	guint total;
	guint i;

	if (ids == NULL || ids[0] == NULL)
		return;
	members = lattice_app_get_members(self->app, self->room_id);
	total = g_strv_length((gchar **)ids);
	for (i = 0; i < total && i < TUI_RECEIPT_READERS; i++)
	{
		const gchar *name = ids[i];
		g_autofree gchar *chip = NULL;
		g_autofree gchar *letters = NULL;
		guint m;

		for (m = 0; members != NULL && m < g_list_model_get_n_items(members); m++)
		{
			g_autoptr(LatticeMember) member = g_list_model_get_item(members, m);

			if (g_strcmp0(lattice_member_get_user_id(member), ids[i]) == 0)
				name = lattice_member_get_display_name(member);
		}
		letters = initials(name);
		chip = g_strdup_printf(" %s", letters);
		lattice_tui_line_add_right(line, chip, A_BOLD,
		                           (gshort)(PAIR_HUE_0 + (gint)lattice_text_sender_hue(ids[i])));
	}
	if (total > TUI_RECEIPT_READERS)
	{
		g_autofree gchar *more = g_strdup_printf(" +%u", MIN(total - TUI_RECEIPT_READERS, 99u));

		lattice_tui_line_add_right(line, more, A_NORMAL, PAIR_DIM);
	}
}

/* ── the pane ────────────────────────────────────────────────────────── */

/*
 * lattice_tui_timeline_draw:
 *
 * Header (room name, topic, encryption), then the transcript filling
 * @height - 1 rows, bottom-aligned, @self->scroll lines above the end.
 */
void
lattice_tui_timeline_draw(
	LatticeTuiBackend *self,
	gint               top,
	gint               x,
	gint               width,
	gint               height
){
	g_autoptr(GPtrArray) lines = NULL;
	GListModel *list;
	LatticeRoomListItem *room;
	gint body_h;
	gint n;
	gint i;
	gint first;
	gint y;
	gint pad;
	gint jump_lines = -1;        /* the found message's lines, once laid out */
	gint header_rows;            /* the header, and the pinned line under it */
	gint jump_from_bottom = 0;   /* its first line, counted from the bottom */
	gboolean jump_mark = FALSE;
	gboolean anchored = self->anchor_id == NULL;
	gint cursor_lines = -1;      /* the selected message's lines (lattice-tui-cursor.c) */
	gint cursor_from_bottom = 0;
	g_autoptr(GPtrArray) shown = g_ptr_array_new_with_free_func(g_free);  /* "key", for j / k's start */
	g_autoptr(GArray) shown_at = g_array_new(FALSE, FALSE, sizeof(gint));   /* from bottom, lines: pairs */

	lattice_tui_fill(top, x, height, width, PAIR_VIEW);
	lattice_tui_fill(top, x, 1, width, PAIR_HEADER);
	if (self->timeline == NULL)
	{
		lattice_tui_draw_text(top + height / 2 - 1, x + MAX(0, (width - 18) / 2), width, "Welcome to lattice",
		                      A_BOLD, PAIR_ACCENT);
		lattice_tui_draw_text(top + height / 2 + 1, x + MAX(0, (width - 33) / 2), width,
		                      "Pick a room, or run lattice --demo", A_NORMAL, PAIR_DIM);
		return;
	}

	/* header */
	room = lattice_room_list_model_lookup(self->rooms, self->room_id);
	if (room != NULL)
	{
		const gchar *topic = lattice_room_list_item_get_topic(room);
		gint used;
		LatticeTrustLevel trust = lattice_room_flags_get_trust(lattice_room_list_item_get_flags(room));
		const gchar *shield;
		gshort shield_pair;
		gint right;

		/* the room's shield, from liblattice */
		shield = (trust == LATTICE_TRUST_LEVEL_VERIFIED) ? "\xe2\x9c\x93 encrypted, verified "
		         : (trust == LATTICE_TRUST_LEVEL_UNVERIFIED) ? "\xe2\x9a\xa0 encrypted, unverified sessions "
		         : (trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED) ? "\xe2\x9c\x97 identity changed " : NULL;
		shield_pair = (trust == LATTICE_TRUST_LEVEL_VERIFIED) ? PAIR_SUCCESS
		              : (trust == LATTICE_TRUST_LEVEL_UNVERIFIED) ? PAIR_WARNING : PAIR_ERROR;
		right = (shield != NULL) ? lattice_tui_text_width(shield) : 0;

		lattice_tui_draw_text(top, x + 1, width - 2 - right, lattice_room_list_item_get_name(room), A_BOLD, PAIR_HEADER);
		used = 1 + lattice_tui_text_width(lattice_room_list_item_get_name(room));
		/* a direct chat: the other person's presence and status first */
		g_autofree gchar *presence_line = lattice_presence_describe(lattice_room_list_item_get_presence(room),
		                                                            lattice_room_list_item_get_status_message(room));

		if (presence_line != NULL)
			topic = presence_line;
		/* a thread view says so instead of the topic */
		if (self->thread_root != NULL)
			topic = self->vi ? "thread \xe2\x80\x94 Esc back to the room, T all threads"
			                 : "thread \xe2\x80\x94 Esc back to the room, Alt+T all threads";
		if (topic != NULL && used + 4 < width - right)
		{
			g_autofree gchar *cut = lattice_tui_ellipsize(topic, width - used - 4 - right);

			lattice_tui_draw_text(top, x + used + 1, 2, "\xe2\x80\x94", A_NORMAL, PAIR_HEADER);
			lattice_tui_draw_text(top, x + used + 3, width - used - 4 - right, cut, A_DIM, PAIR_HEADER);
		}
		if (shield != NULL)
			lattice_tui_draw_text(top, x + width - right, right, shield, A_NORMAL, shield_pair);
	}

	/* the pinned messages, a line under the header: the newest pin */
	header_rows = 1;
	if (self->pinned != NULL && g_list_model_get_n_items(lattice_pinned_messages_get_items(self->pinned)) > 0 &&
	    height > 6)
	{
		GListModel *pins = lattice_pinned_messages_get_items(self->pinned);
		g_autoptr(LatticeTimelineItem) newest = g_list_model_get_item(pins, 0);
		g_autofree gchar *line = lattice_pinned_messages_describe(newest);
		g_autofree gchar *head = g_list_model_get_n_items(pins) > 1
		                         ? g_strdup_printf("\xf0\x9f\x93\x8c Pinned 1/%u \xc2\xb7 ", g_list_model_get_n_items(pins))
		                         : g_strdup("\xf0\x9f\x93\x8c Pinned \xc2\xb7 ");
		const gchar *hint = " M-x pinned-messages";
		gint head_w = lattice_tui_text_width(head);
		gint hint_w = width > 60 ? lattice_tui_text_width(hint) : 0;
		g_autofree gchar *cut = lattice_tui_ellipsize(line, MAX(4, width - 2 - head_w - hint_w));

		lattice_tui_fill(top + 1, x, 1, width, PAIR_HEADER);
		lattice_tui_draw_text(top + 1, x + 1, head_w, head, A_BOLD, PAIR_HEADER);
		lattice_tui_draw_text(top + 1, x + 1 + head_w, width - 2 - head_w - hint_w, cut, A_NORMAL, PAIR_HEADER);
		if (hint_w > 0)
			lattice_tui_draw_text(top + 1, x + width - hint_w - 1, hint_w, hint, A_DIM, PAIR_HEADER);
		header_rows = 2;
	}

	/* lay out from the newest row back until the screen and the scroll are covered */
	body_h = height - header_rows;
	lines = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	list = G_LIST_MODEL(self->timeline);
	n = (gint)g_list_model_get_n_items(list);
	self->at_top = TRUE;
	for (i = n - 1; i >= 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)i);
		g_autoptr(GPtrArray) chunk = g_ptr_array_new();
		gboolean after_divider = FALSE;
		guint j;

		if (i > 0)
		{
			g_autoptr(LatticeTimelineItem) prev = g_list_model_get_item(list, (guint)(i - 1));

			after_divider = lattice_timeline_item_is_virtual(prev);
		}
		else
			after_divider = TRUE;
		/* messages leave room on the right for their readers
		 * (add_receipts()); dividers keep the whole width */
		if (self->show_receipts && !lattice_timeline_item_is_virtual(item) && width - 2 > TUI_RECEIPT_COLS + 20)
		{
			layout_item(self, item, after_divider, width - 2 - TUI_RECEIPT_COLS, chunk);
			if (chunk->len > 0)
				add_receipts(self, item, g_ptr_array_index(chunk, chunk->len - 1));
		}
		else
			layout_item(self, item, after_divider, width - 2, chunk);
		/* prepend the chunk, keeping its order */
		for (j = chunk->len; j > 0; j--)
			g_ptr_array_insert(lines, 0, g_ptr_array_index(chunk, j - 1));
		/* a search result to show: lay out back to it, then scroll so
		 * it is the top of the pane, marked (once) */
		if (self->jump_event_id != NULL && jump_lines < 0 &&
		    g_strcmp0(lattice_timeline_item_get_event_id(item), self->jump_event_id) == 0)
		{
			jump_lines = (gint)chunk->len;
			jump_from_bottom = (gint)lines->len;
		}
		/* the selection, and every message a selection can start from */
		if (lattice_timeline_cursor_accepts(item) && chunk->len > 0)
		{
			gint at[2] = { (gint)lines->len, (gint)chunk->len };

			if (self->cursor_id != NULL && cursor_lines < 0 &&
			    g_strcmp0(lattice_timeline_cursor_key(item), self->cursor_id) == 0)
			{
				cursor_lines = (gint)chunk->len;
				cursor_from_bottom = (gint)lines->len;
			}
			g_ptr_array_add(shown, g_strdup(lattice_timeline_cursor_key(item)));
			g_array_append_vals(shown_at, at, 2);
			/* scrolled up: what came or grew below the message at the bottom
			 * of the pane does not move what is being read */
			if (!anchored && g_strcmp0(lattice_timeline_cursor_key(item), self->anchor_id) == 0)
			{
				anchored = TRUE;
				if (self->scroll > 0)
					self->scroll = MAX(1, self->scroll + (gint)lines->len - self->anchor_lines);
			}
		}
		if ((gint)lines->len >= body_h + self->scroll + 1 && (anchored || self->scroll == 0) &&
		    (self->jump_event_id == NULL || self->jump_scrolled || jump_lines >= 0) &&
		    (self->cursor_id == NULL || !self->cursor_reveal || cursor_lines >= 0))
		{
			self->at_top = FALSE;
			break;
		}
	}
	if (jump_lines >= 0 && !self->jump_scrolled)
	{
		self->scroll = MAX(0, jump_from_bottom - body_h);
		self->jump_scrolled = TRUE;
		lattice_follow_user_scrolled(self->follow, 100000.0 - MAX(1, self->rows - 4) - self->scroll,
		                             (gdouble)MAX(1, self->rows - 4), 100000.0);
	}
	jump_mark = jump_lines >= 0;

	/* the selection just moved: scrolled the least that shows it whole
	 * (its top, if it is taller than the pane) */
	if (self->cursor_reveal)
	{
		self->cursor_reveal = FALSE;
		if (cursor_lines >= 0)
		{
			gint len = (gint)lines->len;
			gint top_i = len - cursor_from_bottom;
			gint bottom_i = top_i + cursor_lines - 1;
			gint first_now = len - body_h - self->scroll;
			gint scroll = self->scroll;

			if (top_i < first_now || cursor_lines > body_h)
				scroll = len - body_h - top_i;
			else if (bottom_i >= first_now + body_h)
				scroll = len - bottom_i - 1;
			scroll = MAX(0, scroll);
			if (scroll != self->scroll)
			{
				self->scroll = scroll;
				lattice_follow_user_scrolled(self->follow, 100000.0 - MAX(1, self->rows - 4) - self->scroll,
				                             (gdouble)MAX(1, self->rows - 4), 100000.0);
			}
		}
	}

	/* clamp scrolling at the top of the history */
	if (self->scroll > MAX(0, (gint)lines->len - body_h))
		self->scroll = MAX(0, (gint)lines->len - body_h);
	first = (gint)lines->len - body_h - self->scroll;
	pad = 0;
	if (first < 0)
	{
		pad = -first;   /* a short history sits at the bottom, like a chat */
		first = 0;
	}

	/* where j / k start with nothing selected: the lowest message on screen;
	 * and the anchor, the message the pane's last line belongs to */
	{
		guint m;

		g_clear_pointer(&self->anchor_id, g_free);
		for (m = 0; m < shown->len && self->anchor_id == NULL; m++)
		{
			if (g_array_index(shown_at, gint, m * 2) <= self->scroll)
				continue;
			self->anchor_id = g_strdup(g_ptr_array_index(shown, m));
			self->anchor_lines = g_array_index(shown_at, gint, m * 2);
		}
		g_clear_pointer(&self->cursor_start, g_free);
		for (m = 0; m < shown->len && self->cursor_start == NULL; m++)
		{
			gint from_bottom = g_array_index(shown_at, gint, m * 2);
			gint top_i = (gint)lines->len - from_bottom;

			if (top_i >= first && top_i < first + body_h - pad)
				self->cursor_start = g_strdup(g_ptr_array_index(shown, m));
		}
	}

	y = top + header_rows + pad;
	for (i = first; i < (gint)lines->len && y < top + height; i++, y++)
	{
		TuiLine *line = g_ptr_array_index(lines, i);

		lattice_tui_draw_line(line, y, x + 1, width - 2);
		/* the search result: a bar in the margin */
		if (jump_mark && i >= (gint)lines->len - jump_from_bottom &&
		    i < (gint)lines->len - jump_from_bottom + jump_lines)
			lattice_tui_draw_text(y, x, 1, "\xe2\x96\x8c", A_BOLD, PAIR_ACCENT);
		/* the selection: a heavy bar beside its lines */
		if (cursor_lines >= 0 && i >= (gint)lines->len - cursor_from_bottom &&
		    i < (gint)lines->len - cursor_from_bottom + cursor_lines)
			lattice_tui_draw_text(y, x, 1, "\xe2\x94\x83", A_BOLD, PAIR_ACCENT);
		if (line->image_hash != NULL && y + line->image_rows <= top + height)
		{
			TuiImage *image = g_new0(TuiImage, 1);

			image->y = y;
			image->x = x + 1 + line->indent;
			image->cols = MIN(32, width - 2 - line->indent);
			image->rows = line->image_rows;
			image->hash = g_strdup(line->image_hash);
			image->mxc = g_strdup(line->image_mxc);
			image->media_w = line->image_w;
			image->media_h = line->image_h;
			g_ptr_array_add(self->images, image);
		}
	}

	/* scrolled away: say how far the newest is */
	if (self->scroll > 0)
	{
		g_autofree gchar *hint = NULL;
		guint unseen = lattice_follow_get_unseen(self->follow);

		hint = unseen > 0 ? g_strdup_printf(" \xe2\x86\x93 %u new (End) ", unseen)
		                  : g_strdup(" \xe2\x86\x93 more below (End) ");
		lattice_tui_draw_text(top + height - 1, x + width - lattice_tui_text_width(hint) - 1,
		                      lattice_tui_text_width(hint), hint, A_REVERSE | A_BOLD, PAIR_ACCENT);
	}
}

/*
 * lattice_tui_timeline_scroll:
 *
 * PgUp/PgDn and the wheel: @lines up (positive) or down.  Reaching the
 * bottom re-arms following (LatticeFollow, in rows).
 */
void
lattice_tui_timeline_scroll(
	LatticeTuiBackend *self,
	gint               lines
){
	gdouble page;

	if (self->timeline == NULL)
		return;
	/* the user scrolls: a search result's mark goes */
	g_clear_pointer(&self->jump_event_id, g_free);
	self->jump_scrolled = FALSE;
	/* scrolled to the very top: ask for older history (back-pagination) */
	if (lines > 0 && self->at_top)
	{
		lines = 0;
		if (self->room_id != NULL && lattice_app_can_load_older(self->app, self->room_id))
		{
			lattice_app_load_older(self->app, self->room_id);
			lattice_tui_set_status(self, "loading older messages\xe2\x80\xa6");
		}
	}
	self->scroll = MAX(0, self->scroll + lines);
	/* the follower in rows: value is the top line, upper the whole length */
	page = (gdouble)MAX(1, self->rows - 4);
	lattice_follow_user_scrolled(self->follow, 100000.0 - page - self->scroll, page, 100000.0);
	/* scrolled back down to the newest message: it is seen now */
	if (lines < 0 && self->scroll == 0)
		lattice_tui_mark_seen(self);
	lattice_tui_queue_redraw(self);
}

void
lattice_tui_timeline_bottom(
	LatticeTuiBackend *self
){
	if (self->follow != NULL)
		lattice_follow_jump_to_bottom(self->follow);
	g_clear_pointer(&self->jump_event_id, g_free);
	self->jump_scrolled = FALSE;
	self->scroll = 0;
	lattice_tui_mark_seen(self);
	lattice_tui_queue_redraw(self);
}
