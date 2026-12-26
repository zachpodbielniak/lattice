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

/*
 * lattice_lrg_auto_load:
 *
 * Whether media.auto_download_max_mb lets a picture of @size bytes (0 when
 * its sender did not say) load by itself; 0 there means none does.
 */
gboolean
lattice_lrg_auto_load(
	LatticeConfig *config,
	guint64        size
){
	gint64 max = lattice_config_get_int(config, "media.auto_download_max_mb");

	return max > 0 && size <= (guint64)max * 1024 * 1024;
}

/*
 * lattice_lrg_copied_text:
 *
 * The bytes @from to @to of @text, as marking them copies them.  What a
 * spoiler still covers becomes one ellipsis: nobody saw it.  @rich is NULL
 * for a text without spans.
 */
gchar *
lattice_lrg_copied_text(
	LatticeRichText *rich,
	const gchar     *text,
	gsize            from,
	gsize            to,
	gboolean         reveal
){
	GListModel *spans = rich != NULL ? lattice_rich_text_get_spans(rich) : NULL;
	GString *out = g_string_new(NULL);
	gsize length = strlen(text);
	guint i;

	to = MIN(to, length);
	from = MIN(from, to);
	for (i = 0; !reveal && spans != NULL && i < g_list_model_get_n_items(spans) && from < to; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);
		gsize start = lattice_text_span_get_start(span);
		gsize end = lattice_text_span_get_end(span);

		if ((lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_SPOILER) == 0 || end <= from || start >= to)
			continue;
		if (start > from)
			g_string_append_len(out, text + from, (gssize)(start - from));
		if (out->len < 3 || !g_str_has_suffix(out->str, "\xe2\x80\xa6"))
			g_string_append(out, "\xe2\x80\xa6");
		from = MIN(end, to);
	}
	g_string_append_len(out, text + from, (gssize)(to - from));
	return g_string_free(out, FALSE);
}

/* What is wrong with who sent it, in two words, or NULL; the library's judgement. */
const gchar *
lattice_lrg_row_doubt(
	LatticeTimelineItem *item
){
	/* clear text where the room is encrypted: anybody on the way could have
	 * written it */
	if (lattice_timeline_item_get_cleartext_warning(item))
		return "Not encrypted";
	if (!lattice_timeline_item_get_encrypted(item))
		return NULL;
	switch (lattice_timeline_item_get_verification(item))
	{
	case LATTICE_VERIFICATION_UNVERIFIED:
		return "Unverified session";
	case LATTICE_VERIFICATION_UNKNOWN_DEVICE:
		return "Unknown session";
	case LATTICE_VERIFICATION_UNTRUSTED_FORWARDED:
		return "Sender not confirmed";
	default:
		return NULL;
	}
}

/* Why a message of the user's is not sent: an earlier run's waits for them,
 * and may be there already; else the library's reason. */
const gchar *
lattice_lrg_row_unsent(
	LatticeTimelineItem *item
){
	const gchar *why = lattice_timeline_item_get_send_error(item);

	switch (lattice_timeline_item_get_held(item))
	{
	case LATTICE_HELD_STATE_MAYBE_SENT:
		return "May have been sent already, before lattice closed";
	case LATTICE_HELD_STATE_UNSENT:
		return "Not sent before lattice closed";
	case LATTICE_HELD_STATE_NONE:
	default:
		return why != NULL && *why != '\0' ? why : "Not sent";
	}
}

/*
 * lattice_lrg_emote_allowed:
 * @seen: the addresses of the custom emoji of one message so far
 *
 * Whether @mxc is shown as a picture in that message: the first
 * LATTICE_LRG_MESSAGE_EMOTES different ones are, and the rest keep their
 * :shortcode:.  A message may name hundreds, each a request to the homeserver
 * and a place among the textures.
 */
gboolean
lattice_lrg_emote_allowed(
	GHashTable  *seen,
	const gchar *mxc
){
	if (mxc == NULL)
		return FALSE;
	if (g_hash_table_contains(seen, mxc))
		return TRUE;
	if (g_hash_table_size(seen) >= LATTICE_LRG_MESSAGE_EMOTES)
		return FALSE;
	g_hash_table_add(seen, g_strdup(mxc));
	return TRUE;
}

/*
 * lattice_lrg_seen_by:
 *
 * "Seen by Alice, Bob and 4 more".  @names are the first of @total people,
 * ended with NULL.
 */
gchar *
lattice_lrg_seen_by(
	const gchar * const *names,
	guint                total
){
	GString *text = g_string_new("Seen by ");
	guint given = g_strv_length((gchar **)names);
	guint shown = MIN(given, total > 3 ? 3 : total);
	guint i;

	for (i = 0; i < shown; i++)
	{
		if (i > 0)
			g_string_append(text, i == shown - 1 && total == shown ? " and " : ", ");
		g_string_append(text, names[i]);
	}
	if (total > shown)
		g_string_append_printf(text, " and %u more", total - shown);
	return g_string_free(text, FALSE);
}

/* How wide the messages are in a list of @width: ui.chat_width, or all of it for 0. */
gfloat
lattice_lrg_chat_column(
	gfloat width,
	gint64 wanted
){
	return wanted <= 0 ? width : MIN(width, (gfloat)MAX(wanted, 360));
}
