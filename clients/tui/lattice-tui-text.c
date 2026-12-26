/* lattice-tui-text.c - wide-character drawing and wrapping
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every string reaches the screen through here: UTF-8 is decoded, each
 * character measured with wcwidth() (East Asian wide characters and most
 * emoji take two columns, combining marks none), anything unprintable is
 * dropped (wcwidth() < 0: controls, which the library has already
 * stripped from untrusted text, never reach the terminal as escapes), and
 * the rest is written with waddnwstr() so ncursesw keeps its cells right.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* ui.tab_width: the columns a tab takes (lattice_tui_set_tab_width()). */
static gint tab_columns = 4;

/**
 * lattice_tui_set_tab_width:
 * @columns: ui.tab_width (1..16)
 *
 * A tab is drawn as this many spaces: code indented with tabs lines up
 * as it would at tab stops of @columns (the terminal's own are 8).
 */
void
lattice_tui_set_tab_width(
	gint columns
){
	tab_columns = CLAMP(columns, 1, 16);
}

/* The columns @c takes; -1 for something never to draw. */
static gint
char_width(
	gunichar c
){
	gint w;

	if (c == '\t')
		return tab_columns;
	w = wcwidth((wchar_t)c);
	return w;
}

/*
 * lattice_tui_text_width:
 *
 * Display columns of @text.
 */
gint
lattice_tui_text_width(
	const gchar *text
){
	const gchar *p;
	gint total;

	total = 0;
	if (text == NULL)
		return 0;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gint w = char_width(g_utf8_get_char(p));

		if (w > 0)
			total += w;
	}
	return total;
}

/**
 * lattice_tui_media_word:
 * @kind: the item's kind
 * @mimetype: (nullable): its `info.mimetype`
 *
 * The word a media marker starts with ("[image: ...]").  An image the
 * sender says is a GIF reads "GIF": the terminal shows its first frame
 * only (inline images are stills), and the word says there is more to it.
 *
 * Returns: (transfer none): "image", "GIF", "video", "file", "audio" or
 *   "sticker"
 */
const gchar *
lattice_tui_media_word(
	LatticeTimelineItemKind  kind,
	const gchar             *mimetype
){
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		return (mimetype != NULL && g_ascii_strcasecmp(mimetype, "image/gif") == 0) ? "GIF" : "image";
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		return "video";
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		return "file";
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		return "audio";
	default:
		return "sticker";
	}
}

TuiLine *
lattice_tui_line_new(
	gint indent
){
	TuiLine *line;

	line = g_new0(TuiLine, 1);
	line->indent = indent;
	line->segs = g_ptr_array_new_with_free_func(NULL);
	return line;
}

static void
seg_free(
	TuiSeg *seg
){
	g_free(seg->text);
	g_free(seg);
}

void
lattice_tui_line_free(
	gpointer data
){
	TuiLine *line;
	guint i;

	line = data;
	if (line == NULL)
		return;
	for (i = 0; i < line->segs->len; i++)
		seg_free(g_ptr_array_index(line->segs, i));
	g_ptr_array_unref(line->segs);
	if (line->right != NULL)
	{
		for (i = 0; i < line->right->len; i++)
			seg_free(g_ptr_array_index(line->right, i));
		g_ptr_array_unref(line->right);
	}
	g_free(line->image_hash);
	g_free(line->image_mxc);
	g_free(line);
}

/* Appends a segment (merged into the last one when the style matches). */
void
lattice_tui_line_add(
	TuiLine     *line,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	TuiSeg *seg;

	if (text == NULL || *text == '\0')
		return;
	if (line->segs->len > 0)
	{
		seg = g_ptr_array_index(line->segs, line->segs->len - 1);
		if (seg->attr == attr && seg->pair == pair)
		{
			gchar *joined = g_strconcat(seg->text, text, NULL);

			g_free(seg->text);
			seg->text = joined;
			return;
		}
	}
	seg = g_new0(TuiSeg, 1);
	seg->text = g_strdup(text);
	seg->attr = attr;
	seg->pair = pair;
	g_ptr_array_add(line->segs, seg);
}

/**
 * lattice_tui_line_add_right:
 * @line: a line
 * @text: what to draw
 * @attr: its attributes
 * @pair: its colour pair
 *
 * A segment of the line's right-aligned part (read receipts), drawn
 * against the pane's right edge after the line itself.
 */
void
lattice_tui_line_add_right(
	TuiLine     *line,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	TuiSeg *seg;

	if (text == NULL || *text == '\0')
		return;
	if (line->right == NULL)
		line->right = g_ptr_array_new();
	seg = g_new0(TuiSeg, 1);
	seg->text = g_strdup(text);
	seg->attr = attr;
	seg->pair = pair;
	g_ptr_array_add(line->right, seg);
}

gint
lattice_tui_line_width(
	TuiLine *line
){
	gint total;
	guint i;

	total = 0;
	for (i = 0; i < line->segs->len; i++)
		total += lattice_tui_text_width(((TuiSeg *)g_ptr_array_index(line->segs, i))->text);
	return total;
}

/*
 * lattice_tui_draw_text:
 *
 * Draws @text at (@y, @x), at most @max_cols columns, in @attr and
 * @pair.  A wide character that would not fit is not split.
 */
void
lattice_tui_draw_text(
	gint         y,
	gint         x,
	gint         max_cols,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	wchar_t buf[256];
	const gchar *p;
	gint used;
	gint n;

	if (text == NULL || max_cols <= 0)
		return;
	if (move(y, x) == ERR)
		return;
	attr_set(attr, pair, NULL);
	used = 0;
	n = 0;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		gint w = char_width(c);

		if (w < 0)
			continue;
		if (used + w > max_cols)
			break;
		/* a tab is w spaces (lattice_tui_set_tab_width()); anything
		 * else is itself */
		{
			gint k;
			gint count = (c == '\t') ? w : 1;

			for (k = 0; k < count; k++)
			{
				buf[n++] = (c == '\t') ? L' ' : (wchar_t)c;
				if (n == G_N_ELEMENTS(buf))
				{
					addnwstr(buf, n);
					n = 0;
				}
			}
		}
		used += w;
	}
	if (n > 0)
		addnwstr(buf, n);
	attr_set(A_NORMAL, 0, NULL);
}

/*
 * lattice_tui_draw_line:
 *
 * A laid-out line inside a pane at (@y, @x) of @width columns.
 */
void
lattice_tui_draw_line(
	TuiLine *line,
	gint     y,
	gint     x,
	gint     width
){
	gint col;
	guint i;

	col = line->indent;
	if (line->center)
		col = MAX(0, (width - lattice_tui_line_width(line)) / 2);
	for (i = 0; i < line->segs->len && col < width; i++)
	{
		TuiSeg *seg = g_ptr_array_index(line->segs, i);

		lattice_tui_draw_text(y, x + col, width - col, seg->text, seg->attr, seg->pair);
		col += lattice_tui_text_width(seg->text);
	}
	/* the right-aligned part, when it fits beside the line */
	if (line->right != NULL)
	{
		gint right = 0;

		for (i = 0; i < line->right->len; i++)
			right += lattice_tui_text_width(((TuiSeg *)g_ptr_array_index(line->right, i))->text);
		if (right > width || col > width - right)
			return;
		col = width - right;
		for (i = 0; i < line->right->len; i++)
		{
			TuiSeg *seg = g_ptr_array_index(line->right, i);

			lattice_tui_draw_text(y, x + col, width - col, seg->text, seg->attr, seg->pair);
			col += lattice_tui_text_width(seg->text);
		}
	}
}

void
lattice_tui_fill(
	gint   y,
	gint   x,
	gint   h,
	gint   w,
	gshort pair
){
	gint row;

	if (w <= 0)
		return;
	attr_set(A_NORMAL, pair, NULL);
	for (row = y; row < y + h; row++)
		mvhline(row, x, ' ', w);
	attr_set(A_NORMAL, 0, NULL);
}

/*
 * lattice_tui_ellipsize:
 *
 * @text cut to @max_cols columns, ending in "…" when cut.
 */
gchar *
lattice_tui_ellipsize(
	const gchar *text,
	gint         max_cols
){
	GString *out;
	const gchar *p;
	gint used;

	if (text == NULL)
		return g_strdup("");
	if (lattice_tui_text_width(text) <= max_cols)
		return g_strdup(text);
	out = g_string_new(NULL);
	used = 0;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		gint w = char_width(c);

		if (w < 0 || c == '\n')
			continue;
		if (used + w > max_cols - 1)
			break;
		g_string_append_unichar(out, c);
		used += w;
	}
	if (max_cols > 0)
		g_string_append(out, "\xe2\x80\xa6");
	return g_string_free(out, FALSE);
}

/* One character of a paragraph being wrapped. */
typedef struct
{
	gunichar c;
	gint     w;
	attr_t   attr;
	gshort   pair;
} Cell;

#define QUOTE_BAR_CHAR  ((gunichar)0x258E)   /* "▎", the sanitizer's quote bar */

/*
 * hang_end:
 *
 * The end of the quote bars at the start of a hard line (cells from
 * @start of "▎" and spaces, holding at least one bar: a quote, perhaps in
 * a list), which its wrapped lines repeat.  @start when there are none.
 */
static guint
hang_end(
	GArray *cells,
	guint   start,
	gint   *width
){
	guint i;
	guint end = start;
	gint w = 0;
	gint w_end = 0;

	for (i = start; i < cells->len; i++)
	{
		Cell *cell = &g_array_index(cells, Cell, i);

		if (cell->c != ' ' && cell->c != QUOTE_BAR_CHAR)
			break;
		w += cell->w;
		/* through the space after the last bar */
		if (cell->c == QUOTE_BAR_CHAR)
		{
			end = i + 1;
			if (i + 1 < cells->len && g_array_index(cells, Cell, i + 1).c == ' ')
			{
				end = i + 2;
				w += 1;
				i++;
			}
			w_end = w;
		}
	}
	*width = w_end;
	return end;
}

/* Emits cells [hang_from, hang_to) and then [from, to) as one line. */
static void
emit(
	GPtrArray *out,
	GArray    *cells,
	guint      hang_from,
	guint      hang_to,
	guint      from,
	guint      to,
	gint       indent
){
	TuiLine *line;
	GString *run;
	attr_t attr;
	gshort pair;
	guint i;

	line = lattice_tui_line_new(indent);
	run = g_string_new(NULL);
	attr = 0;
	pair = 0;
	for (i = (hang_to > hang_from) ? hang_from : from; i < to; i++)
	{
		Cell *cell;

		/* the hang, then the line itself */
		if (hang_to > hang_from && i == hang_to)
		{
			hang_from = hang_to = 0;
			i = from;
			if (i >= to)
				break;
		}
		cell = &g_array_index(cells, Cell, i);

		if (run->len > 0 && (cell->attr != attr || cell->pair != pair))
		{
			lattice_tui_line_add(line, run->str, attr, pair);
			g_string_truncate(run, 0);
		}
		attr = cell->attr;
		pair = cell->pair;
		g_string_append_unichar(run, cell->c);
	}
	if (run->len > 0)
		lattice_tui_line_add(line, run->str, attr, pair);
	g_string_free(run, TRUE);
	g_ptr_array_add(out, line);
}

/*
 * lattice_tui_wrap:
 *
 * Word-wraps styled segments into lines of @width columns: the first
 * line starts at @first_indent, the rest at @indent.  Breaks go after
 * spaces (which are then dropped at the start of the next line); a word
 * longer than a line is broken where it must be; "\n" always breaks.
 * A line that starts with quote bars ("▎ ") keeps them on each line it
 * wraps onto, so a long quoted line reads as quoted all the way down.
 */
void
lattice_tui_wrap(
	GPtrArray  *out,
	GPtrArray  *segs,
	gint        width,
	gint        first_indent,
	gint        indent
){
	g_autoptr(GArray) cells = NULL;
	guint i;
	guint start;
	guint last_space;
	gboolean have_space;
	gint col;
	gint avail;
	gboolean first;
	guint hang_from = 0;   /* the hard line's quote bars, repeated on its wrapped lines */
	guint hang_to = 0;
	gint hang_w = 0;
	gboolean wrapped = FALSE; /* the line being read continues a hard line */

	cells = g_array_new(FALSE, FALSE, sizeof(Cell));
	for (i = 0; i < segs->len; i++)
	{
		TuiSeg *seg = g_ptr_array_index(segs, i);
		const gchar *p;

		for (p = seg->text; *p != '\0'; p = g_utf8_next_char(p))
		{
			Cell cell;

			cell.c = g_utf8_get_char(p);
			cell.w = (cell.c == '\n') ? 0 : char_width(cell.c);
			cell.attr = seg->attr;
			cell.pair = seg->pair;
			if (cell.w < 0)
				continue;
			g_array_append_val(cells, cell);
		}
	}

	first = TRUE;
	start = 0;
	col = 0;
	have_space = FALSE;
	last_space = 0;
	avail = MAX(4, width - first_indent);
	hang_from = 0;
	hang_to = hang_end(cells, 0, &hang_w);
	for (i = 0; i < cells->len; i++)
	{
		Cell *cell = &g_array_index(cells, Cell, i);

		if (cell->c == '\n')
		{
			emit(out, cells, wrapped ? hang_from : 0, wrapped ? hang_to : 0, start, i, first ? first_indent : indent);
			first = FALSE;
			avail = MAX(4, width - indent);
			start = i + 1;
			col = 0;
			have_space = FALSE;
			/* a new hard line: its own bars */
			wrapped = FALSE;
			hang_from = start;
			hang_to = hang_end(cells, start, &hang_w);
			continue;
		}
		if (col + cell->w > avail)
		{
			guint end;

			/* break after the last space, or right here */
			end = (have_space && last_space > start) ? last_space : i;
			emit(out, cells, wrapped ? hang_from : 0, wrapped ? hang_to : 0, start, end, first ? first_indent : indent);
			first = FALSE;
			/* the next line continues this one: under the same bars */
			wrapped = hang_to > hang_from;
			avail = MAX(4, width - indent - (wrapped ? hang_w : 0));
			start = end;
			while (start < cells->len && g_array_index(cells, Cell, start).c == ' ')
				start++;
			col = 0;
			for (end = start; end < i; end++)
				col += g_array_index(cells, Cell, end).w;
			have_space = FALSE;
			if (start > i)
				continue;
		}
		if (cell->c == ' ')
		{
			have_space = TRUE;
			last_space = i;
		}
		col += cell->w;
	}
	if (start < cells->len || first)
		emit(out, cells, wrapped ? hang_from : 0, wrapped ? hang_to : 0, start, cells->len,
		     first ? first_indent : indent);
}

/* @text wrapped at @w columns (TuiLine; free with g_ptr_array_unref()). */
static GPtrArray *
wrap_plain(
	const gchar *text,
	gint         w,
	attr_t       attr,
	gshort       pair
){
	GPtrArray *lines = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	g_autoptr(GPtrArray) segs = g_ptr_array_new();
	TuiSeg seg;

	seg.text = (gchar *)text;
	seg.attr = attr;
	seg.pair = pair;
	g_ptr_array_add(segs, &seg);
	lattice_tui_wrap(lines, segs, MAX(w, 8), 0, 0);
	return lines;
}

/*
 * lattice_tui_count_rows:
 *
 * How many rows @text takes wrapped at @w columns.
 */
gint
lattice_tui_count_rows(
	const gchar *text,
	gint         w
){
	g_autoptr(GPtrArray) lines = wrap_plain(text, w, A_NORMAL, 0);

	return (gint)lines->len;
}

/*
 * lattice_tui_draw_rows:
 *
 * Draws @text wrapped at @w columns from row @y, @max rows at most.
 * Returns the row after the last one drawn.
 */
gint
lattice_tui_draw_rows(
	gint         y,
	gint         x,
	gint         w,
	gint         max,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	g_autoptr(GPtrArray) lines = wrap_plain(text, w, attr, pair);
	guint i;

	for (i = 0; i < lines->len && (gint)i < max; i++)
		lattice_tui_draw_line(g_ptr_array_index(lines, i), y + (gint)i, x, w);
	return y + (gint)i;
}

/* ── pasted text ─────────────────────────────────────────────────────── */

/*
 * lattice_tui_paste_add:
 *
 * One character of a bracketed paste, appended to @text as text: a line's
 * end (CR, LF or both, as terminals send them) is "\n", a tab stays, and
 * every other control character (C0, DEL, C1) is dropped, so nothing in a
 * paste is ever a key.  Returns FALSE when @text is full: the paste is
 * cut there.
 */
gboolean
lattice_tui_paste_add(
	GString  *text,
	gboolean *after_cr,
	gunichar  c
){
	gboolean second = *after_cr && c == '\n';

	*after_cr = (c == '\r');
	/* the LF of a CR LF: the line has ended already */
	if (second)
		return TRUE;
	if (c == '\r')
		c = '\n';
	if ((c != '\n' && c != '\t' && g_unichar_iscntrl(c)) || !g_unichar_validate(c) || c == 0)
		return TRUE;
	if (text->len + 6 > TUI_PASTE_MAX)
		return FALSE;
	g_string_append_unichar(text, c);
	return TRUE;
}

/*
 * lattice_tui_paste_line:
 *
 * @text for a field of one line: without the line breaks at its end, and
 * with a space for each one (and each tab) inside.  Free it.
 */
gchar *
lattice_tui_paste_line(
	const gchar *text
){
	gchar *line = g_strdup(text);
	gsize len = strlen(line);
	gchar *p;

	while (len > 0 && line[len - 1] == '\n')
		line[--len] = '\0';
	for (p = line; *p != '\0'; p++)
		if (*p == '\n' || *p == '\t')
			*p = ' ';
	return line;
}
