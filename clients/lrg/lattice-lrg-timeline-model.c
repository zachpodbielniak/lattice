/* lattice-lrg-timeline-model.c - what a timeline row shows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice-lrg-models.h"

#include <string.h>

/* The shape of an item's row. */
LatticeLrgRowKind
lattice_lrg_row_kind(
	LatticeTimelineItem *item
){
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
	case LATTICE_TIMELINE_ITEM_KIND_CALL:
		return LATTICE_LRG_ROW_NOTE;
	case LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER:
	case LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER:
		return LATTICE_LRG_ROW_DIVIDER;
	case LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING:
		return LATTICE_LRG_ROW_WARNING;
	default:
		return LATTICE_LRG_ROW_MESSAGE;
	}
}

/*
 * The icon beside a sender's name in an encrypted room, NULL for none.  It
 * never claims more than the library verified: only VERIFIED is a tick,
 * and anything unknown is as bad as unverified.
 */
const gchar *
lattice_lrg_row_shield(
	LatticeTimelineItem *item,
	gboolean            *bad
){
	*bad = FALSE;
	if (!lattice_timeline_item_get_encrypted(item))
		return NULL;
	switch (lattice_timeline_item_get_verification(item))
	{
	case LATTICE_VERIFICATION_VERIFIED:
		return "check";
	case LATTICE_VERIFICATION_NONE:
		return NULL;
	default:
		*bad = TRUE;
		return "warning";
	}
}

/*
 * A row whose content is a thing rather than text: its title, an icon and
 * a line of detail.  NULL for text, and for pictures, which are drawn.
 */
gchar *
lattice_lrg_row_card(
	LatticeTimelineItem  *item,
	const gchar         **icon,
	gchar               **detail
){
	const gchar *name = lattice_timeline_item_get_media_filename(item);
	const gchar *what = NULL;

	*icon = "file";
	*detail = NULL;
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		what = "File";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		*icon = "play";
		what = lattice_timeline_item_get_is_voice(item) ? "Voice message" : "Audio";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		*icon = "play";
		what = "Video";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
		*icon = "check";
		*detail = g_strdup("Poll");
		return g_strdup(lattice_timeline_item_get_body(item));
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		*icon = "home";
		*detail = g_strdup("Location");
		return g_strdup(lattice_timeline_item_get_body(item));
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		*icon = "star";
		*detail = g_strdup("Game");
		return g_strdup(lattice_timeline_item_get_body(item));
	default:
		return NULL;
	}
	if (lattice_timeline_item_get_media_size(item) > 0)
	{
		g_autofree gchar *size = lattice_text_format_size((guint64)lattice_timeline_item_get_media_size(item));

		*detail = g_strdup_printf("%s \xc2\xb7 %s", what, size);
	}
	else
		*detail = g_strdup(what);
	return g_strdup(name != NULL && *name != '\0' ? name : what);
}

/* A picture's size on screen: never larger than it is, or than the room. */
void
lattice_lrg_fit_size(
	guint    width,
	guint    height,
	gdouble  max_width,
	gdouble  max_height,
	gdouble *out_width,
	gdouble *out_height
){
	gdouble scale;

	/* the sender says nothing about the size, or something absurd */
	if (width == 0 || height == 0 || width > 100000 || height > 100000)
	{
		width = 320;
		height = 240;
	}
	scale = MIN(1.0, MIN(max_width / width, max_height / height));
	*out_width = MAX(24.0, width * scale);
	*out_height = MAX(24.0, height * scale);
}

/* One or two letters for an avatar without a picture. */
gchar *
lattice_lrg_initials(
	const gchar *name
){
	GString *out = g_string_new(NULL);
	const gchar *p;
	gboolean word = TRUE;
	guint n = 0;

	for (p = name != NULL ? name : ""; *p != '\0' && n < 2; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_isalnum(c))
		{
			if (word)
			{
				g_string_append_unichar(out, g_unichar_toupper(c));
				n++;
			}
			word = FALSE;
		}
		else if (g_unichar_isspace(c) || c == '-' || c == '_' || c == '.')
			word = TRUE;
	}
	if (n == 0)
		g_string_append_c(out, '#');
	return g_string_free(out, FALSE);
}

/*
 * lattice_lrg_span_run:
 *
 * The library gives a mention or a link of several words as one span a
 * word.  Drawn that way the line under it and the tint behind it break at
 * every space, so spans that say the same with nothing but spaces between
 * them are taken together.  Returns where the one at @index ends, and moves
 * @index to the last of them.
 */
guint
lattice_lrg_span_run(
	GListModel  *spans,
	const gchar *text,
	guint       *index
){
	g_autoptr(LatticeTextSpan) first = g_list_model_get_item(spans, *index);
	guint end = lattice_text_span_get_end(first);

	while (*index + 1 < g_list_model_get_n_items(spans))
	{
		g_autoptr(LatticeTextSpan) next = g_list_model_get_item(spans, *index + 1);
		guint start = lattice_text_span_get_start(next);
		guint i;

		if (start < end || lattice_text_span_get_style(next) != lattice_text_span_get_style(first) ||
		    lattice_text_span_get_token(next) != lattice_text_span_get_token(first) ||
		    lattice_text_span_get_heading_level(next) != lattice_text_span_get_heading_level(first) ||
		    g_strcmp0(lattice_text_span_get_link(next), lattice_text_span_get_link(first)) != 0 ||
		    g_strcmp0(lattice_text_span_get_foreground(next), lattice_text_span_get_foreground(first)) != 0 ||
		    g_strcmp0(lattice_text_span_get_background(next), lattice_text_span_get_background(first)) != 0)
			break;
		for (i = end; i < start && text[i] == ' '; i++)
			;
		if (i < start)
			break;
		end = lattice_text_span_get_end(next);
		(*index)++;
	}
	return end;
}
