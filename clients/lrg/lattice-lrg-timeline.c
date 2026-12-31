/* lattice-lrg-timeline.c - the messages of the open room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A flow list over the library's timeline model, one view a row.  A row
 * lays its parts out once, for its width, and draws them from then on:
 *
 *   [avatar]  Name  12:30  shield
 *             ( > what it replies to          )
 *             ( the text, or a card, or a     )
 *             ( picture                       )
 *             ( link preview                  )
 *             reactions   thread   who read it
 *
 * One's own messages are bubbles of the accent colour on the right.
 *
 * The text comes from LatticeRichText's spans, which the library made from
 * sanitized HTML.  It reaches the screen through LrgTextLayout, by byte
 * ranges; libregnum's own markup and Markdown parsers never see it.
 */

#include "lattice-lrg-private.h"

#ifdef LATTICE_HAVE_GST
#include "../lattice-voice-client.h"
#endif

#include <math.h>
#include <raylib.h>
#include <string.h>

#define AVATAR       (36.0f)
#define SIDE_PADDING (18.0f)
#define GUTTER       (AVATAR + 12.0f)
#define PAD_X        (13.0f)
#define PAD_Y        (8.0f)
/* ui.compact: the column of times */
#define COMPACT_TIME (58.0f)
#define IMAGE_WIDTH  (440.0)
#define IMAGE_HEIGHT (340.0)

enum
{
	HIT_REACTION,
	HIT_THREAD,
	HIT_REPLY,
	HIT_RETRY,
	HIT_DISCARD,
	HIT_PREVIEW,
	HIT_CARD,
	HIT_IMAGE,
	HIT_VIEW,
	HIT_PLAY,
	HIT_SOUND,
	HIT_WAVE,
	HIT_TOOL,
	HIT_AVATAR,
	HIT_VERIFY,
	HIT_UNDERSTAND
};

#define TOOL_SIZE (28.0f)

/* The side a picture in a message is asked for at */
#define IMAGE_SIDE (900)

/* The same for a moving one, whose every frame is kept */
#define ANIMATION_SIDE (480)

/* A line of reactions: how many, and how wide together. */
typedef struct
{
	guint  n;
	gfloat width;
} FootLine;

typedef struct
{
	LatticeTimelineItem *item;
	LatticeLrgRowKind    kind;
	LrgTextLayout       *text;        /* NULL without any */
	gfloat               laid_width;  /* what the numbers below are for */
	gfloat               left;        /* ui.chat_width: the column of messages, in the middle of the list */
	gfloat               column;
	gboolean             compact;     /* ui.compact: lines, no bubbles */
	gfloat               pad_x;
	gfloat               pad_y;
	GArray              *foot;        /* FootLine: the lines of reactions */
	guint                foot_more;   /* kinds of reactions there is no place for */
	GPtrArray           *readers;     /* Reader: the first ones who read up to here */
	guint                n_readers;
	gchar               *seen_by;
	gfloat               bubble_x;
	gfloat               bubble_y;
	gfloat               bubble_w;
	gfloat               bubble_h;
	gfloat               text_w;
	gfloat               text_h;
	gfloat               arriving;    /* seconds in which it still flies in */
	gdouble              full_w;      /* the picture's size where there is room for it */
	gdouble              full_h;
	gdouble              image_w;     /* and in this width */
	gdouble              image_h;
	gboolean             has_image;
	gfloat               panel_h;     /* a poll, a place, a game or a video, 0 without */
	gfloat               link_h;      /* the video a link in the text leads to, 0 without */
	gboolean             own;
	gboolean             head;        /* first of a run: avatar and name */
	gboolean             reveal;      /* spoilers opened */
	gboolean             playing;     /* a moving picture started with a click */
	gchar               *card;
	gchar               *card_detail;
	const gchar         *card_icon;
	gsize                anchor;      /* selection */
	gsize                cursor;
	gboolean             selecting;
	gchar               *pressed_link;
	LrgSpring            hover;
	LrgSpring            flash;       /* a message jumped to */
} Row;

/* Somebody who has read up to a message. */
typedef struct
{
	gchar *id;
	gchar *name;
	gchar *mxc;
} Reader;

static void
reader_free(
	gpointer data
){
	Reader *r = data;

	g_free(r->id);
	g_free(r->name);
	g_free(r->mxc);
	g_free(r);
}

static void
row_free(
	gpointer data
){
	Row *row = data;

	g_clear_object(&row->item);
	g_clear_object(&row->text);
	g_free(row->card);
	g_free(row->card_detail);
	g_free(row->pressed_link);
	g_clear_pointer(&row->readers, g_ptr_array_unref);
	g_clear_pointer(&row->foot, g_array_unref);
	g_free(row->seen_by);
	g_free(row);
}

/* ── the text ─────────────────────────────────────────────────────────── */

static gboolean
parse_hex(
	const gchar *text,
	GrlColor    *out
){
	return text != NULL && text[0] == '#' && lrg_color_parse(text, out);
}

/*
 * text_from:
 *
 * The library's rich text as a layout: its spans become spans, with
 * colours moved until they read on @ground, and @before in front of it.
 */
static LrgTextLayout *
text_from(
	LatticeLrgBackend *self,
	LatticeRichText   *rich,
	const gchar       *plain,
	LatticeLrgRgb      ground,
	gboolean           own,
	const gchar       *before
){
	const LatticeLrgPalette *p = &self->palette;
	LatticeTheme *theme = lattice_app_get_theme(self->app);
	g_autofree gchar *whole = g_strconcat(before, rich != NULL ? lattice_rich_text_get_text(rich) : plain, NULL);
	LrgTextLayout *layout = lrg_text_layout_new(whole);
	guint shift = (guint)strlen(before);
	GListModel *spans = rich != NULL ? lattice_rich_text_get_spans(rich) : NULL;
	g_autoptr(GHashTable) emotes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint i;

	lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL,
	                          self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(layout, self->text_size);
	lrg_text_layout_set_tab_width(layout, (guint)lattice_config_get_int(self->config, "ui.tab_width"));
	for (i = 0; spans != NULL && i < g_list_model_get_n_items(spans); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);
		LatticeTextStyle style = lattice_text_span_get_style(span);
		LrgTextLayoutStyle out = LRG_TEXT_LAYOUT_STYLE_NONE;
		LatticeCodeToken token = lattice_text_span_get_token(span);
		LatticeLrgRgb rgb = p->text;
		GrlColor color;
		GrlColor back;
		gboolean has_color = FALSE;
		gboolean has_back = FALSE;
		gfloat scale = 1.0f;
		guint end;

		/* a custom emoji: a picture in place of its :shortcode:, which stays
		 * until it came; the sanitizer let only mxc:// through */
		if (style & LATTICE_TEXT_STYLE_EMOTE)
		{
			GrlTexture *texture = lattice_lrg_emote_allowed(emotes, lattice_text_span_get_link(span))
			                      ? lattice_lrg_media_get(self, lattice_text_span_get_link(span), LATTICE_LRG_EMOTE_PIXELS) : NULL;
			gfloat w = LATTICE_LRG_EMOTE_SIZE;

			if (texture == NULL)
				continue;
			w *= CLAMP((gfloat)grl_texture_get_width(texture) / (gfloat)MAX(1, grl_texture_get_height(texture)), 0.25f, 4.0f);
			lrg_text_layout_add_object(layout, shift + lattice_text_span_get_start(span), shift + lattice_text_span_get_end(span), w,
			                           LATTICE_LRG_EMOTE_SIZE, texture);
			continue;
		}
		end = lattice_lrg_span_run(spans, lattice_rich_text_get_text(rich), &i);

		if (style & LATTICE_TEXT_STYLE_BOLD)
			out |= LRG_TEXT_LAYOUT_STYLE_BOLD;
		if (style & LATTICE_TEXT_STYLE_ITALIC)
			out |= LRG_TEXT_LAYOUT_STYLE_ITALIC;
		if (style & LATTICE_TEXT_STYLE_UNDERLINE)
			out |= LRG_TEXT_LAYOUT_STYLE_UNDERLINE;
		if (style & LATTICE_TEXT_STYLE_STRIKETHROUGH)
			out |= LRG_TEXT_LAYOUT_STYLE_STRIKE;
		if (style & LATTICE_TEXT_STYLE_SPOILER)
			out |= LRG_TEXT_LAYOUT_STYLE_CONCEAL;
		if (style & (LATTICE_TEXT_STYLE_CODE | LATTICE_TEXT_STYLE_MATHS))
		{
			out |= LRG_TEXT_LAYOUT_STYLE_MONO;
			back = lattice_lrg_color(lattice_lrg_mix(ground, p->text, 0.10), 1.0);
			has_back = TRUE;
			scale *= 0.94f;
		}
		if (style & LATTICE_TEXT_STYLE_HEADING)
		{
			guint level = CLAMP(lattice_text_span_get_heading_level(span), 1, 6);

			out |= LRG_TEXT_LAYOUT_STYLE_BOLD;
			scale *= 1.6f - 0.1f * (gfloat)level;
		}
		if (style & (LATTICE_TEXT_STYLE_SUPERSCRIPT | LATTICE_TEXT_STYLE_SUBSCRIPT))
			scale *= 0.75f;
		if (style & (LATTICE_TEXT_STYLE_DIM | LATTICE_TEXT_STYLE_QUOTE))
		{
			rgb = lattice_lrg_mix(own ? p->on_accent : p->bubble_text, ground, 0.25);
			has_color = TRUE;
		}
		if (style & LATTICE_TEXT_STYLE_LINK)
		{
			out |= LRG_TEXT_LAYOUT_STYLE_UNDERLINE;
			rgb = own ? p->on_accent : p->link;
			has_color = TRUE;
		}
		if (style & LATTICE_TEXT_STYLE_MENTION)
		{
			out |= LRG_TEXT_LAYOUT_STYLE_BOLD;
			rgb = own ? p->on_accent : p->highlight;
			back = lattice_lrg_color(own ? p->on_accent : p->accent, 0.20);
			has_color = has_back = TRUE;
		}
		if (token != LATTICE_CODE_TOKEN_NONE)
		{
			g_autofree gchar *hex = lattice_theme_get_code_color(theme, token);
			GrlColor code;

			if (parse_hex(hex, &code))
			{
				rgb.r = code.r;
				rgb.g = code.g;
				rgb.b = code.b;
				has_color = TRUE;
			}
		}
		if (parse_hex(lattice_text_span_get_foreground(span), &color))
		{
			rgb.r = color.r;
			rgb.g = color.g;
			rgb.b = color.b;
			has_color = TRUE;
		}
		if (parse_hex(lattice_text_span_get_background(span), &color))
		{
			LatticeLrgRgb b;

			b.r = color.r;
			b.g = color.g;
			b.b = color.b;
			back = lattice_lrg_color(b, 1.0);
			has_back = TRUE;
			rgb = lattice_lrg_readable(has_color ? rgb : p->text, b, 4.5);
			has_color = TRUE;
		}
		else if (has_color)
			rgb = lattice_lrg_readable(rgb, ground, 4.5);
		color = lattice_lrg_color(rgb, 1.0);
		lrg_text_layout_add_span(layout, shift + lattice_text_span_get_start(span), shift + end, out,
		                         has_color ? &color : NULL, has_back ? &back : NULL, scale,
		                         lattice_text_span_get_link(span));
	}
	return layout;
}

static void read_readers(LatticeLrgPane *pane, Row *row);

/* Forgets the members, and the list they are of. */
void
lattice_lrg_timeline_forget_members(
	LatticeLrgPane *pane
){
	if (pane->members_from != NULL)
		g_signal_handlers_disconnect_by_data(pane->members_from, pane);
	g_clear_object(&pane->members_from);
	g_clear_pointer(&pane->members, g_hash_table_unref);
	g_clear_handle_id(&pane->members_due, g_source_remove);
}

/* The names of those who read, again: some came, or were changed. */
static gboolean
on_members_due(
	gpointer user_data
){
	LatticeLrgPane *pane = user_data;
	guint n = pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)) : 0;
	guint i;

	pane->members_due = 0;
	g_clear_pointer(&pane->members, g_hash_table_unref);
	for (i = 0; pane->timeline_list != NULL && i < n; i++)
	{
		LrgWidget *widget = lrg_flow_list_get_row(pane->timeline_list, i);
		Row *row = widget != NULL ? LATTICE_LRG_VIEW(widget)->data : NULL;

		if (row != NULL && row->n_readers > 0)
			read_readers(pane, row);
	}
	lattice_lrg_wake(pane->self);
	return G_SOURCE_REMOVE;
}

/* Behind the daemon the list is empty at first and comes in pieces. */
static void
on_members_changed(
	GListModel *members,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgPane *pane = user_data;

	(void)members;
	(void)position;
	(void)removed;
	(void)added;
	if (pane->members_due == 0)
		pane->members_due = g_timeout_add(100, on_members_due, pane);
}

/*
 * A member of the pane's room, or NULL; the pane keeps it.
 *
 * The list may have tens of thousands, and every row asks for several: they
 * are looked up in a table, made again when the list is another or changed.
 */
static LatticeMember *
member_of(
	LatticeLrgPane *pane,
	const gchar    *user_id
){
	GListModel *members = pane->room_id != NULL ? lattice_app_get_members(pane->self->app, pane->room_id) : NULL;
	guint n = members != NULL ? g_list_model_get_n_items(members) : 0;
	guint i;

	if (members != pane->members_from)
	{
		lattice_lrg_timeline_forget_members(pane);
		if (members != NULL)
		{
			pane->members_from = g_object_ref(members);
			g_signal_connect(members, "items-changed", G_CALLBACK(on_members_changed), pane);
		}
	}
	if (n == 0)
		return NULL;
	if (pane->members == NULL)
	{
		pane->members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
		for (i = 0; i < n; i++)
		{
			LatticeMember *member = g_list_model_get_item(members, i);

			g_hash_table_replace(pane->members, g_strdup(lattice_member_get_user_id(member)), member);
		}
	}
	return g_hash_table_lookup(pane->members, user_id);
}

/* Who has read up to this message: the pictures shown, and all of it in words. */
static void
read_readers(
	LatticeLrgPane *pane,
	Row            *row
){
	const gchar * const *ids = lattice_timeline_item_get_read_by(row->item);
	const gchar *names[LATTICE_LRG_READERS + 1] = { NULL };
	guint i;

	g_clear_pointer(&row->readers, g_ptr_array_unref);
	g_clear_pointer(&row->seen_by, g_free);
	row->n_readers = 0;
	if (ids == NULL || ids[0] == NULL || !lattice_config_get_boolean(pane->self->config, "ui.show_read_receipts"))
		return;
	row->n_readers = g_strv_length((gchar **)ids);
	row->readers = g_ptr_array_new_with_free_func(reader_free);
	for (i = 0; ids[i] != NULL && i < LATTICE_LRG_READERS; i++)
	{
		LatticeMember *member = member_of(pane, ids[i]);
		Reader *r = g_new0(Reader, 1);

		r->id = g_strdup(ids[i]);
		r->name = g_strdup(member != NULL ? lattice_member_get_display_name(member) : ids[i]);
		r->mxc = member != NULL ? g_strdup(lattice_member_get_avatar_mxc(member)) : NULL;
		names[i] = r->name;
		g_ptr_array_add(row->readers, r);
	}
	row->seen_by = lattice_lrg_seen_by(names, row->n_readers);
}

/* (Re)reads the item: what the row will show. */
static void
row_read(
	LatticeLrgPane *pane,
	Row            *row
){
	LatticeLrgBackend *self = pane->self;
	const LatticeLrgPalette *p = &self->palette;
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(row->item);
	const gchar *body = lattice_timeline_item_get_body(row->item);
	LatticeLrgRgb ground;

	g_clear_object(&row->text);
	g_clear_pointer(&row->card, g_free);
	g_clear_pointer(&row->card_detail, g_free);
	row->kind = lattice_lrg_row_kind(row->item);
	row->own = lattice_timeline_item_get_is_own(row->item);
	row->head = lattice_timeline_item_get_run_start(row->item);
	row->laid_width = -1.0f;
	row->has_image = FALSE;
	row->compact = lattice_config_get_boolean(self->config, "ui.compact");
	row->pad_x = row->compact ? 0.0f : PAD_X;
	row->pad_y = row->compact ? 1.0f : PAD_Y;
	if (row->kind == LATTICE_LRG_ROW_WARNING)
		row->text = text_from(self, NULL, body != NULL ? body : "", p->panel, FALSE, "");
	if (row->kind != LATTICE_LRG_ROW_MESSAGE)
		return;
	read_readers(pane, row);
	/* lines, not bubbles: everybody's look the same */
	if (row->compact)
		row->own = FALSE;

	ground = row->own ? p->accent : row->compact ? p->panel : p->bubble;
	if (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER)
	{
		const gchar *caption = lattice_timeline_item_get_caption(row->item);

		row->has_image = TRUE;
		lattice_lrg_fit_size(lattice_timeline_item_get_media_width(row->item),
		                     lattice_timeline_item_get_media_height(row->item),
		                     kind == LATTICE_TIMELINE_ITEM_KIND_STICKER ? 160.0 : IMAGE_WIDTH,
		                     kind == LATTICE_TIMELINE_ITEM_KIND_STICKER ? 160.0 : IMAGE_HEIGHT, &row->full_w,
		                     &row->full_h);
		row->image_w = row->full_w;
		row->image_h = row->full_h;
		if (caption != NULL && *caption != '\0')
			row->text = text_from(self, NULL, caption, ground, row->own, "");
		return;
	}
	row->card = lattice_lrg_row_card(row->item, &row->card_icon, &row->card_detail);
	if (row->card != NULL)
	{
		const gchar *caption = lattice_timeline_item_get_caption(row->item);

		if (caption != NULL && *caption != '\0')
			row->text = text_from(self, NULL, caption, ground, row->own, "");
		return;
	}
	{
		const gchar *name = lattice_timeline_item_get_sender_name(row->item);
		const gchar *why = kind == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE
		                   ? lattice_timeline_item_get_verification_detail(row->item) : NULL;
		/* "/me waves": the name is part of the sentence */
		g_autofree gchar *before = kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE
		                           ? g_strdup_printf("* %s ", name != NULL ? name : lattice_timeline_item_get_sender_id(row->item))
		                           : g_strdup("");
		g_autofree gchar *with_why = why != NULL && *why != '\0' ? g_strdup_printf("%s\n%s", body != NULL ? body : "", why) : NULL;

		row->text = text_from(self, with_why != NULL ? NULL : lattice_timeline_item_get_rich_text(row->item),
		                      with_why != NULL ? with_why : body != NULL ? body : "", ground, row->own, before);
		if (*before != '\0')
			lrg_text_layout_add_span(row->text, 0, G_MAXSIZE, LRG_TEXT_LAYOUT_STYLE_ITALIC, NULL, NULL, 1.0f, NULL);
	}
	if (kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED || kind == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE ||
	    kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE)
	{
		GrlColor c = lattice_lrg_color(lattice_lrg_readable(lattice_lrg_mix(row->own ? p->on_accent : p->bubble_text,
		                                                                    ground, 0.3), ground, 4.5), 1.0);

		lrg_text_layout_add_span(row->text, 0, G_MAXSIZE, LRG_TEXT_LAYOUT_STYLE_ITALIC, &c, NULL, 1.0f, NULL);
	}
	if (lattice_timeline_item_get_big_emoji(row->item))
		lrg_text_layout_set_font_size(row->text, self->text_size * 3.0f);
	lrg_text_layout_set_reveal(row->text, row->reveal);
}

/* ── measuring ────────────────────────────────────────────────────────── */

static gfloat
reply_height(
	Row *row
){
	return lattice_timeline_item_get_reply_to(row->item) != NULL ? 26.0f : 0.0f;
}

static gfloat
preview_height(
	Row *row
){
	return lattice_timeline_item_get_url_preview(row->item) != NULL ? 76.0f : 0.0f;
}

/* The width of one reaction's pill, and what is in it. */
static gfloat
reaction_width(
	LatticeLrgView     *view,
	LatticeReaction    *reaction,
	gchar             **text
){
	LatticeChatController *controller = view->pane != NULL ? view->pane->controller : NULL;
	g_autofree gchar *name = controller != NULL ? lattice_chat_controller_name_reaction(controller, reaction)
	                                            : g_strdup(lattice_reaction_get_key(reaction));

	*text = g_strdup_printf("%s %u", name, lattice_reaction_get_count(reaction));
	return MIN(160.0f, lattice_lrg_label_width(view->lattice, *text, 12.5f, LRG_FACE_REGULAR)) + 18.0f;
}

/* Where the lines under the bubble begin: those of an own one may be longer than it. */
static gfloat
foot_left(
	Row *row
){
	return row->own ? MAX(SIDE_PADDING, MIN(row->bubble_x, row->column - SIDE_PADDING - 300.0f)) : row->bubble_x;
}

/* The most kinds of reactions shown under one message: they are a stranger's
 * to make up, and each is text to be laid out */
#define REACTIONS_MAX (40)

/* Breaks the reactions into lines, for the width the row was measured at. */
static void
break_reactions(
	LatticeLrgView *view,
	Row            *row
){
	GListModel *reactions = lattice_timeline_item_get_reactions(row->item);
	guint n = reactions != NULL ? g_list_model_get_n_items(reactions) : 0;
	gfloat space = row->column - SIDE_PADDING - foot_left(row);
	FootLine line = { 0, 0.0f };
	guint i;

	if (row->foot == NULL)
		row->foot = g_array_new(FALSE, FALSE, sizeof(FootLine));
	g_array_set_size(row->foot, 0);
	for (i = 0; i < MIN(n, REACTIONS_MAX); i++)
	{
		g_autoptr(LatticeReaction) reaction = g_list_model_get_item(reactions, i);
		g_autofree gchar *text = NULL;
		gfloat w = reaction_width(view, reaction, &text);

		if (line.n > 0 && line.width + 6.0f + w > space)
		{
			g_array_append_val(row->foot, line);
			line.n = 0;
			line.width = 0.0f;
		}
		line.width += (line.n > 0 ? 6.0f : 0.0f) + w;
		line.n++;
	}
	if (line.n > 0)
		g_array_append_val(row->foot, line);
	row->foot_more = n - MIN(n, REACTIONS_MAX);
}

/* The lines under the bubble: reactions, thread, a warning, failure. */
static gfloat
foot_height(
	Row *row
){
	gfloat h = 0.0f;

	if (row->foot != NULL && row->foot->len > 0)
		h += 28.0f * (gfloat)row->foot->len + 2.0f + (row->foot_more > 0 ? 20.0f : 0.0f);
	if (lattice_timeline_item_get_thread(row->item) != NULL)
		h += 30.0f;
	if (lattice_lrg_row_doubt(row->item) != NULL)
		h += 20.0f;
	if (lattice_timeline_item_get_send_state(row->item) == LATTICE_SEND_STATE_FAILED)
		h += 30.0f;
	return h;
}

static gfloat
row_measure(
	LatticeLrgView *view,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	Row *row = view->data;
	gfloat spacing = (gfloat)lattice_config_get_int(self->config, "ui.message_spacing");
	gfloat fill = (gfloat)lattice_config_get_int(self->config, "ui.chat_fill") / 100.0f;
	gfloat max;
	gfloat inner = 0.0f;
	gfloat y;

	switch (row->kind)
	{
	case LATTICE_LRG_ROW_NOTE:
		return 26.0f;
	case LATTICE_LRG_ROW_DIVIDER:
		return 44.0f;
	case LATTICE_LRG_ROW_WARNING:
		row->text_h = 0.0f;
		if (row->text != NULL)
		{
			lrg_text_layout_set_width(row->text, MAX(80.0f, width - SIDE_PADDING * 2.0f - 50.0f));
			lrg_text_layout_get_size(row->text, &row->text_w, &row->text_h);
		}
		return row->text_h + 98.0f;
	default:
		break;
	}
	if (row->laid_width != width)
	{
		row->column = lattice_lrg_chat_column(width, lattice_config_get_int(self->config, "ui.chat_width"));
		row->left = floorf((width - row->column) * 0.5f);
		max = row->compact ? MAX(120.0f, row->column - SIDE_PADDING * 2.0f - COMPACT_TIME)
		      : MAX(120.0f, (row->column - SIDE_PADDING * 2.0f - GUTTER) * MIN(fill, 0.86f) - row->pad_x * 2.0f);
		row->text_w = row->text_h = 0.0f;
		if (row->text != NULL)
		{
			lrg_text_layout_set_width(row->text, max);
			lrg_text_layout_get_size(row->text, &row->text_w, &row->text_h);
			row->text_w = MIN(row->text_w, max);
			inner = row->text_w;
		}
		if (row->has_image)
		{
			gdouble shrink = MIN(1.0, max / MAX(1.0, row->full_w));

			row->image_w = row->full_w * shrink;
			row->image_h = row->full_h * shrink;
			inner = MAX(inner, (gfloat)row->image_w);
		}
		if (row->card != NULL)
			inner = MAX(inner, MIN(max, 60.0f + MAX(lattice_lrg_label_width(self, row->card, 14.0f, LRG_FACE_BOLD),
			                                        lattice_lrg_label_width(self, row->card_detail, 12.0f,
			                                                                LRG_FACE_REGULAR))));
		if (lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO)
			inner = MAX(inner, MIN(max, 280.0f));
		if (reply_height(row) > 0.0f)
			inner = MAX(inner, MIN(max, 24.0f + lattice_lrg_label_width(self, lattice_timeline_item_get_reply_preview(row->item),
			                                                           12.0f, LRG_FACE_REGULAR)));
		if (preview_height(row) > 0.0f)
			inner = MAX(inner, MIN(max, 340.0f));
		row->panel_h = 0.0f;
		if (lattice_timeline_item_get_poll(row->item) != NULL || lattice_timeline_item_get_location(row->item) != NULL ||
		    lattice_timeline_item_get_game(row->item) != NULL ||
		    lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
		{
			inner = MIN(max, lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO ? 480.0f : 380.0f);
			row->panel_h = lattice_lrg_card_height(self, row->item, inner);
		}
		row->link_h = 0.0f;
		if (row->panel_h <= 0.0f && lattice_lrg_video_height(self, row->item, 100.0f) > 0.0f)
		{
			inner = MIN(max, 480.0f);
			row->link_h = lattice_lrg_video_height(self, row->item, inner) + 8.0f;
		}
		row->bubble_w = ceilf(inner + row->pad_x * 2.0f);
		row->bubble_x = row->own ? row->column - SIDE_PADDING - row->bubble_w
		                : SIDE_PADDING + (row->compact ? COMPACT_TIME : GUTTER);
		break_reactions(view, row);
		row->laid_width = width;
	}

	if (row->compact)
		y = row->head ? spacing * 0.5f + 19.0f : 1.0f;
	else
		y = row->head ? spacing + 22.0f : 3.0f;
	row->bubble_y = y;
	y += reply_height(row);
	if (row->has_image)
		y += (gfloat)row->image_h + (row->text != NULL ? 6.0f : 0.0f);
	if (row->panel_h > 0.0f)
		y += row->panel_h;
	else if (row->card != NULL)
		y += 42.0f + (row->text != NULL ? 4.0f : 0.0f);
	if (row->text != NULL)
		y += row->text_h;
	y += preview_height(row) + row->link_h + row->pad_y * 2.0f;
	row->bubble_h = y - row->bubble_y;
	return y + foot_height(row) + 1.0f;
}

/* ── drawing ──────────────────────────────────────────────────────────── */

typedef struct
{
	LrgPaintList   *list;
	gfloat          x;
	gfloat          y;
	const GrlColor *color;
} RectPaint;

static void
paint_rect(
	gfloat   x,
	gfloat   y,
	gfloat   width,
	gfloat   height,
	gpointer user_data
){
	RectPaint *r = user_data;

	lrg_paint_list_rect(r->list, r->x + x, r->y + y, width, height, 3.0f, r->color);
}

/* Somebody's identity changed: what that means, and what can be done now. */
static void
paint_warning(
	LatticeLrgView *view,
	Row            *row,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor bg = lattice_lrg_color(p->error, 0.14);
	GrlColor bad = lattice_lrg_color(p->error, 1.0);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);

	x += SIDE_PADDING;
	y += 8.0f;
	width -= SIDE_PADDING * 2.0f;
	height -= 16.0f;
	lrg_paint_list_rect(list, x, y, width, height, 10.0f, &bg);
	lrg_paint_list_border(list, x, y, width, height, 10.0f, 1.0f, &bad);
	lrg_paint_list_icon(list, LRG_ICON_WARNING, x + 12.0f, y + 11.0f, 16.0f, 1.8f, &bad);
	lattice_lrg_paint_label(self, list, "Encryption identity changed", x + 38.0f, y + 10.0f, width - 50.0f, 14.0f, LRG_FACE_BOLD, &bad);
	if (row->text != NULL)
		lrg_text_layout_paint(row->text, list, x + 38.0f, y + 32.0f, &fg);
	lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Verify\xe2\x80\xa6", x + 34.0f, y + height - 40.0f, 90.0f, 30.0f, TRUE,
	                         HIT_VERIFY);
	lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "I understand", x + 132.0f, y + height - 40.0f, 116.0f, 30.0f, FALSE,
	                         HIT_UNDERSTAND);
}

/* Lines and words of rows that are no message. */
static void
paint_plain_row(
	LatticeLrgBackend *self,
	Row               *row,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width
){
	const LatticeLrgPalette *p = &self->palette;
	const gchar *text = lattice_timeline_item_get_body(row->item);
	gboolean unread = lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER;
	GrlColor c;
	gfloat max = width - 80.0f;
	gfloat w;

	if (text == NULL || *text == '\0')
		text = unread ? "New messages" : "";
	w = MIN(max, lattice_lrg_label_width(self, text, 12.0f, row->kind == LATTICE_LRG_ROW_DIVIDER ? LRG_FACE_BOLD
	                                     : LRG_FACE_REGULAR));
	if (row->kind == LATTICE_LRG_ROW_NOTE)
	{
		c = lattice_lrg_color(p->dim, 1.0);
		lattice_lrg_paint_label(self, list, text, x + (width - w) * 0.5f, y + 5.0f, max, 12.0f, LRG_FACE_REGULAR, &c);
		return;
	}
	{
		GrlColor bright = lattice_lrg_color(unread ? p->highlight : p->dim, unread ? 0.9 : 0.35);
		GrlColor clear = lattice_lrg_color(unread ? p->highlight : p->dim, 0.0);
		LrgPaintGradient gradient;
		LrgCornerRadii radii;
		gfloat side = (width - w) * 0.5f - 14.0f;

		c = lattice_lrg_color(unread ? p->highlight : p->dim, 1.0);
		lrg_corner_radii_init_uniform(&radii, 0.0f);
		lrg_paint_gradient_init_linear(&gradient, &clear, &bright, 0.0f);
		lrg_paint_list_rect_ex(list, x + 14.0f, y + 22.0f, MAX(0.0f, side - 14.0f), 1.0f, &radii, &clear, &gradient, 0.0f, NULL);
		lrg_paint_gradient_init_linear(&gradient, &bright, &clear, 0.0f);
		lrg_paint_list_rect_ex(list, x + width - side, y + 22.0f, MAX(0.0f, side - 14.0f), 1.0f, &radii, &clear, &gradient, 0.0f,
		                       NULL);
		lattice_lrg_paint_label(self, list, text, x + (width - w) * 0.5f, y + 14.0f, max, 12.0f, LRG_FACE_BOLD, &c);
	}
}

static void
paint_bubble(
	LatticeLrgBackend *self,
	Row               *row,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y
){
	const LatticeLrgPalette *p = &self->palette;
	gfloat radius = MIN((gfloat)lattice_scene_get_number(self->scene, "accent.radius") + 2.0f, row->bubble_h * 0.5f);
	gboolean failed = lattice_timeline_item_get_send_state(row->item) == LATTICE_SEND_STATE_FAILED;
	gboolean sending = lattice_timeline_item_get_send_state(row->item) == LATTICE_SEND_STATE_SENDING;
	LrgCornerRadii radii;

	/* the corner next to the avatar is sharp: whose bubble it is */
	lrg_corner_radii_init_uniform(&radii, radius);
	if (row->own)
		radii.bottom_right = MIN(4.0f, radius);
	else if (row->head)
		radii.top_left = MIN(4.0f, radius);

	if (row->own)
	{
		GrlColor from = lattice_lrg_color(p->accent, sending ? 0.65 : 1.0);
		GrlColor to = lattice_lrg_color(lattice_lrg_mix(p->accent, p->background[2], 0.18), sending ? 0.65 : 1.0);
		GrlColor glow = lattice_lrg_color(failed ? p->error : p->accent, 0.16 + 0.22 * row->hover.value);
		GrlColor bad = lattice_lrg_color(p->error, 1.0);
		LrgPaintGradient gradient;

		lrg_paint_gradient_init_linear(&gradient, &from, &to, 110.0f);
		if (self->effects.bloom)
			lrg_paint_list_shadow(list, x, y, row->bubble_w, row->bubble_h, radius,
			                      (gfloat)lattice_scene_get_number(self->scene, "accent.glow"), 0.0f, 0.0f, 0.0f, &glow);
		lrg_paint_list_rect_ex(list, x, y, row->bubble_w, row->bubble_h, &radii, &from, &gradient, failed ? 1.5f : 0.0f,
		                       failed ? &bad : NULL);
	}
	else
	{
		GrlColor bg = lattice_lrg_color(p->bubble, 0.94);
		GrlColor line = lattice_lrg_color(p->highlight, 0.10 + 0.30 * row->hover.value);

		lrg_paint_list_rect_ex(list, x, y, row->bubble_w, row->bubble_h, &radii, &bg, NULL, 1.0f, &line);
	}
	if (row->flash.value > 0.01f)
	{
		GrlColor c = lattice_lrg_color(p->highlight, 0.9 * CLAMP(row->flash.value, 0.0f, 1.0f));

		lrg_paint_list_rect_ex(list, x - 3.0f, y - 3.0f, row->bubble_w + 6.0f, row->bubble_h + 6.0f, &radii, NULL, NULL, 2.0f, &c);
	}
}

/*
 * paint_image:
 *
 * A picture, or what stands for it.  One larger than
 * media.auto_download_max_mb allows (or any, when that is 0) is fetched
 * only once it was clicked.
 */
static void
paint_image(
	LatticeLrgView    *view,
	Row               *row,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y
){
	LatticeLrgBackend *self = view->lattice;
	const gchar *mxc = lattice_timeline_item_get_media_mxc(row->item);
	guint64 size = lattice_timeline_item_get_media_size(row->item);
	gboolean shown = lattice_app_get_media_shown(self->app, view->pane->room_id, row->item);
	gboolean allowed = shown && (lattice_lrg_auto_load(self->config, size) || lattice_lrg_media_has(self, mxc, IMAGE_SIDE));
	GrlTexture *texture = NULL;
	gfloat w = (gfloat)row->image_w;
	gfloat h = (gfloat)row->image_h;
	gboolean moves = FALSE;

	if (allowed)
	{
		LatticeGifAutoplay mode = lattice_media_gif_autoplay_effective(self->config, TRUE);
		gboolean play = lattice_lrg_animation_wanted(mode, view->inside, row->playing);

		(void)lattice_lrg_view_hit(view, x, y, w, h, HIT_VIEW, NULL);
		if (mode != LATTICE_GIF_AUTOPLAY_NEVER &&
		    lattice_media_is_animatable_mime(lattice_timeline_item_get_media_mimetype(row->item)))
			texture = lattice_lrg_media_animate(self, view->pane->room_id, mxc, ANIMATION_SIDE, play, &moves);
		if (texture == NULL)
			texture = lattice_lrg_media_get(self, mxc, IMAGE_SIDE);
		if (texture != NULL)
			lrg_paint_list_image(list, texture, NULL, x, y, w, h, 8.0f, NULL);
		if (moves && !play)
		{
			GrlColor disc = lattice_lrg_color(self->palette.window, 0.72);
			GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);

			(void)lattice_lrg_view_hit(view, x + w * 0.5f - 22.0f, y + h * 0.5f - 22.0f, 44.0f, 44.0f, HIT_PLAY, NULL);
			lrg_paint_list_circle(list, x + w * 0.5f, y + h * 0.5f, 22.0f, &disc);
			lrg_paint_list_icon(list, LRG_ICON_PLAY, x + w * 0.5f - 10.0f, y + h * 0.5f - 11.0f, 22.0f, 1.8f, &fg);
		}
		if (texture != NULL)
			return;
	}
	if (texture == NULL && shown)
		texture = lattice_lrg_media_blurhash(self, lattice_timeline_item_get_media_blurhash(row->item));
	if (texture != NULL)
	{
		lrg_paint_list_image(list, texture, NULL, x, y, w, h, 8.0f, NULL);
		if (allowed)
			return;
	}
	else
	{
		GrlColor bg = lattice_lrg_color(self->palette.dim, 0.20);
		GrlColor fg = lattice_lrg_color(self->palette.dim, 1.0);

		lrg_paint_list_rect(list, x, y, w, h, 8.0f, &bg);
		if (allowed)
			lrg_paint_list_icon(list, LRG_ICON_FILE, x + w * 0.5f - 12.0f, y + h * 0.5f - 12.0f, 24.0f, 1.8f, &fg);
	}
	if (!allowed)
	{
		g_autofree gchar *amount = size > 0 ? lattice_text_format_size(size) : NULL;
		g_autofree gchar *label = !shown ? g_strdup("Hidden: show") : amount != NULL ? g_strdup_printf("Load (%s)", amount)
		                                                                      : g_strdup("Load");
		gfloat bw = MIN(w - 8.0f, lattice_lrg_label_width(self, label, 13.0f, LRG_FACE_BOLD) + 28.0f);

		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, label, x + (w - bw) * 0.5f, y + h * 0.5f - 15.0f, bw, 30.0f,
		                         TRUE, HIT_IMAGE);
	}
}

/* Reactions, the thread, a failure: what hangs under the bubble. */
static void
paint_foot(
	LatticeLrgView *view,
	Row            *row,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GListModel *reactions = lattice_timeline_item_get_reactions(row->item);
	LatticeThread *thread = lattice_timeline_item_get_thread(row->item);
	const gchar *doubt = lattice_lrg_row_doubt(row->item);
	gfloat left = x + foot_left(row);
	gfloat limit = x + width - SIDE_PADDING;
	guint first = 0;
	guint line_no;
	guint i;

	for (line_no = 0; reactions != NULL && row->foot != NULL && line_no < row->foot->len; line_no++)
	{
		const FootLine *of = &g_array_index(row->foot, FootLine, line_no);
		/* never more than there still are */
		guint n = MIN(of->n, g_list_model_get_n_items(reactions) - MIN(first, g_list_model_get_n_items(reactions)));
		gfloat at = row->own ? limit - of->width : left;

		for (i = first; i < first + n; i++)
		{
			g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);
			gboolean mine = lattice_reaction_get_mine(r);
			g_autofree gchar *text = NULL;
			gfloat w = reaction_width(view, r, &text);
			GrlColor bg;
			GrlColor line;
			GrlColor fg = lattice_lrg_color(p->text, 1.0);
			gboolean over = lattice_lrg_view_hit(view, at, y + 5.0f, w, 23.0f, HIT_REACTION, lattice_reaction_get_key(r));

			bg = lattice_lrg_color(mine ? p->accent : p->bubble, mine ? 0.45 : over ? 1.0 : 0.85);
			line = lattice_lrg_color(p->highlight, mine ? 0.9 : over ? 0.6 : 0.2);
			lrg_paint_list_rect(list, at, y + 5.0f, w, 23.0f, 11.5f, &bg);
			lrg_paint_list_border(list, at, y + 5.0f, w, 23.0f, 11.5f, 1.0f, &line);
			lattice_lrg_paint_label(self, list, text, at + 9.0f, y + 8.5f, 160.0f, 12.5f, LRG_FACE_REGULAR, &fg);
			at += w + 6.0f;
		}
		first += n;
		y += 28.0f;
	}
	if (line_no > 0)
		y += 2.0f;
	if (row->foot_more > 0)
	{
		g_autofree gchar *more = g_strdup_printf("and %u other kinds", row->foot_more);
		GrlColor dim = lattice_lrg_color(p->dim, 1.0);

		lattice_lrg_paint_label(self, list, more, left + 2.0f, y + 2.0f, 0.0f, 12.0f, LRG_FACE_REGULAR, &dim);
		y += 20.0f;
	}
	/* on every message it is true of, not only on the first of a run */
	if (doubt != NULL)
	{
		GrlColor c = lattice_lrg_color(p->warning, 1.0);
		gfloat w = lattice_lrg_label_width(self, doubt, 11.5f, LRG_FACE_BOLD);
		gfloat at = row->own ? limit - w - 18.0f : left;

		lrg_paint_list_icon(list, LRG_ICON_WARNING, at, y + 4.0f, 12.0f, 1.6f, &c);
		lattice_lrg_paint_label(self, list, doubt, at + 18.0f, y + 3.0f, limit - at - 18.0f, 11.5f, LRG_FACE_BOLD, &c);
		lattice_lrg_view_tip_at(view, at, y + 2.0f, w + 18.0f, 18.0f,
		                        lattice_timeline_item_get_cleartext_warning(row->item) &&
		                        lattice_timeline_item_get_verification_detail(row->item) != NULL
		                        ? lattice_timeline_item_get_verification_detail(row->item)
		                        : lattice_verification_describe(lattice_timeline_item_get_verification(row->item)));
		y += 20.0f;
	}
	if (thread != NULL)
	{
		guint n = lattice_thread_get_reply_count(thread);
		g_autofree gchar *text = g_strdup_printf("%u %s \xc2\xb7 %s", n, n == 1 ? "reply" : "replies",
		                                         lattice_thread_get_latest_sender(thread) != NULL
		                                         ? lattice_thread_get_latest_sender(thread) : "thread");
		gfloat w = MIN(limit - left, lattice_lrg_label_width(self, text, 12.0f, LRG_FACE_BOLD) + 40.0f);
		gboolean over = lattice_lrg_view_hit(view, left, y + 4.0f, w, 24.0f, HIT_THREAD, NULL);
		GrlColor c = lattice_lrg_color(p->highlight, 1.0);
		GrlColor bg = lattice_lrg_color(p->highlight, over ? 0.22 : 0.10);

		lrg_paint_list_rect(list, left, y + 4.0f, w, 24.0f, 8.0f, &bg);
		lrg_paint_list_icon(list, LRG_ICON_CHEVRON_RIGHT, left + 8.0f, y + 10.0f, 12.0f, 1.8f, &c);
		lattice_lrg_paint_label(self, list, text, left + 26.0f, y + 8.0f, w - 34.0f, 12.0f, LRG_FACE_BOLD, &c);
		y += 30.0f;
	}
	if (lattice_timeline_item_get_send_state(row->item) == LATTICE_SEND_STATE_FAILED)
	{
		GrlColor bad = lattice_lrg_color(p->error, 1.0);
		gboolean held = lattice_timeline_item_get_held(row->item) != LATTICE_HELD_STATE_NONE;

		lattice_lrg_paint_button(view, list, LRG_ICON_REFRESH, held ? "Send" : "Retry", limit - 180.0f, y + 3.0f, 84.0f, 25.0f, FALSE,
		                         HIT_RETRY);
		lattice_lrg_paint_button(view, list, LRG_ICON_CLOSE, "Discard", limit - 92.0f, y + 3.0f, 92.0f, 25.0f, FALSE,
		                         HIT_DISCARD);
		{
			gfloat max = MAX(60.0f, limit - 190.0f - (x + SIDE_PADDING));
			const gchar *text = lattice_lrg_row_unsent(row->item);
			gfloat w = MIN(max, lattice_lrg_label_width(self, text, 12.0f, LRG_FACE_REGULAR));

			lattice_lrg_paint_label(self, list, text, limit - 190.0f - w, y + 8.0f, max, 12.0f, LRG_FACE_REGULAR, &bad);
		}
	}
}

/* The small pictures of who has read up to here, and how many more. */
static void
paint_receipts(
	LatticeLrgView *view,
	Row            *row,
	LrgPaintList   *list,
	gfloat          right,
	gfloat          y
){
	LatticeLrgBackend *self = view->lattice;
	gboolean pictures = lattice_config_get_boolean(self->config, "ui.show_avatars");
	gfloat at = right;
	guint i;

	if (row->readers == NULL)
		return;
	if (row->n_readers > row->readers->len)
	{
		g_autofree gchar *more = g_strdup_printf("+%u", row->n_readers - row->readers->len);
		GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
		gfloat w = lattice_lrg_label_width(self, more, 10.5f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, more, at - w, y, 0.0f, 10.5f, LRG_FACE_REGULAR, &dim);
		at -= w + 3.0f;
	}
	for (i = 0; i < row->readers->len; i++)
	{
		const Reader *r = g_ptr_array_index(row->readers, i);

		at -= i == 0 ? 14.0f : 11.0f;
		lattice_lrg_paint_avatar(self, list, r->id, r->name, pictures ? r->mxc : NULL, at, y, 14.0f);
	}
	lattice_lrg_view_tip_at(view, at, y - 2.0f, right - at, 18.0f, row->seen_by);
}

/*
 * The toolbar of the message under the pointer or the cursor: beside the
 * bubble, over it when there is no room.  A message not sent yet has none.
 */
static void
paint_tools(
	LatticeLrgView *view,
	Row            *row,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	static const struct { const gchar *action; LrgIcon icon; const gchar *tip; } tools[] = {
		{ "react", LRG_ICON_HEART, "React" }, { "reply", LRG_ICON_ARROW_LEFT, "Reply" }, { "thread", LRG_ICON_MENU, "Reply in a thread" },
		{ "menu", LRG_ICON_CHEVRON_DOWN, "More" }
	};
	LatticeLrgBackend *self = view->lattice;
	gfloat w = TOOL_SIZE * (gfloat)G_N_ELEMENTS(tools) + 6.0f;
	gfloat left = row->own ? MAX(x + SIDE_PADDING, x + row->bubble_x - w - 8.0f)
	              : MIN(x + width - SIDE_PADDING - w, x + row->bubble_x + row->bubble_w + 8.0f);
	guint i;

	lattice_lrg_paint_sheet(self, list, left, y, w, TOOL_SIZE + 4.0f);
	for (i = 0; i < G_N_ELEMENTS(tools); i++)
	{
		gfloat at = left + 3.0f + (gfloat)i * TOOL_SIZE;
		gboolean over = lattice_lrg_view_hit(view, at, y + 2.0f, TOOL_SIZE, TOOL_SIZE, HIT_TOOL, tools[i].action);
		GrlColor fg = lattice_lrg_color(over ? self->palette.highlight : self->palette.dim, 1.0);

		lattice_lrg_view_tip(view, tools[i].tip);
		if (over)
			lattice_lrg_paint_selection(self, list, at, y + 2.0f, TOOL_SIZE, TOOL_SIZE, 0.6);
		lrg_paint_list_icon(list, tools[i].icon, at + 7.0f, y + 9.0f, 14.0f, 1.8f, &fg);
	}
}

static void
row_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	Row *row = view->data;
	GrlColor ink = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	gfloat bx;
	gfloat by;
	gfloat at;
	gfloat inner;
	LatticeUrlPreview *preview;
	gboolean selected;

	if (row->kind == LATTICE_LRG_ROW_WARNING)
	{
		paint_warning(view, row, list, x, y, width, height);
		return;
	}
	if (row->kind != LATTICE_LRG_ROW_MESSAGE)
	{
		paint_plain_row(self, row, list, x, y, width);
		return;
	}
	if (row->laid_width != width)
		(void)row_measure(view, width);
	/* from here on in the column of messages */
	x += row->left;
	width = row->column;
	bx = x + row->bubble_x;
	by = y + row->bubble_y;
	at = by + row->pad_y;
	inner = row->bubble_w - row->pad_x * 2.0f;
	selected = view->pane->cursor_id != NULL && lattice_timeline_cursor_accepts(row->item) &&
	           (g_strcmp0(view->pane->cursor_id, lattice_timeline_item_get_event_id(row->item)) == 0 ||
	            g_strcmp0(view->pane->cursor_id, lattice_timeline_item_get_txn_id(row->item)) == 0);
	if (selected)
		lattice_lrg_paint_selection(self, list, x + 6.0f, by - 3.0f, width - 12.0f, height - row->bubble_y + 2.0f, 0.55);

	/* who, when, and how far to trust it */
	{
		g_autofree gchar *format = lattice_config_get_string(self->config, "ui.time_format");
		g_autofree gchar *when = lattice_text_time_label(lattice_timeline_item_get_timestamp(row->item),
		                                                 lattice_time_format_from_string(format));
		gboolean bad = FALSE;
		const gchar *shield = lattice_lrg_row_shield(row->item, &bad);
		GrlColor c = lattice_lrg_color(bad ? p->warning : p->success, 1.0);
		gfloat wt = lattice_lrg_label_width(self, when, 11.0f, LRG_FACE_REGULAR);

		/* a doubt is said in words, under each message it is about */
		if (bad)
			shield = NULL;
		if (row->compact)
		{
			const gchar *id = lattice_timeline_item_get_sender_id(row->item);
			const gchar *name = lattice_timeline_item_get_sender_name(row->item);

			lattice_lrg_paint_label(self, list, when, x + SIDE_PADDING, by + 3.0f, COMPACT_TIME - 6.0f, 11.0f, LRG_FACE_REGULAR, &dim);
			if (row->head)
			{
				GrlColor own = lattice_lrg_color(lattice_lrg_sender_color(p, id), 1.0);
				gfloat w = lattice_lrg_paint_label(self, list, name != NULL ? name : id, bx, by - 18.0f, width * 0.5f, 13.5f,
				                                   LRG_FACE_BOLD, &own);

				lattice_lrg_view_tip_at(view, bx, by - 18.0f, w, 18.0f, id);
				if (shield != NULL)
					lrg_paint_list_icon(list, lrg_paint_icon_from_name(shield), bx + w + 8.0f, by - 16.0f, 13.0f, 1.8f, &c);
			}
		}
		else if (row->head && row->own)
		{
			lattice_lrg_paint_label(self, list, when, bx + row->bubble_w - wt, by - 18.0f, 0.0f, 11.0f, LRG_FACE_REGULAR,
			                        &dim);
			if (shield != NULL)
				lrg_paint_list_icon(list, lrg_paint_icon_from_name(shield), bx + row->bubble_w - wt - 20.0f, by - 18.0f,
				                    13.0f, 1.8f, &c);
		}
		else if (row->head)
		{
			const gchar *id = lattice_timeline_item_get_sender_id(row->item);
			const gchar *name = lattice_timeline_item_get_sender_name(row->item);
			GrlColor own = lattice_lrg_color(lattice_lrg_sender_color(p, id), 1.0);
			gfloat w;

			lattice_lrg_paint_avatar(self, list, id, name, lattice_timeline_item_get_avatar_mxc(row->item),
			                         x + SIDE_PADDING, by - 18.0f, AVATAR);
			if (lattice_timeline_item_get_avatar_mxc(row->item) != NULL)
				(void)lattice_lrg_view_hit(view, x + SIDE_PADDING, by - 18.0f, AVATAR, AVATAR, HIT_AVATAR, NULL);
			w = lattice_lrg_paint_label(self, list, name != NULL ? name : id, bx, by - 20.0f, width * 0.5f, 13.5f,
			                            LRG_FACE_BOLD, &own);
			lattice_lrg_view_tip_at(view, x + SIDE_PADDING, by - 20.0f, bx + w - x - SIDE_PADDING, 18.0f, id);
			lattice_lrg_paint_label(self, list, when, bx + w + 8.0f, by - 18.0f, 0.0f, 11.0f, LRG_FACE_REGULAR, &dim);
			if (shield != NULL)
				lrg_paint_list_icon(list, lrg_paint_icon_from_name(shield), bx + w + wt + 16.0f, by - 18.0f, 13.0f, 1.8f, &c);
		}
		else if (row->hover.value > 0.05f && !row->own)
		{
			GrlColor soft = lattice_lrg_color(p->dim, CLAMP(row->hover.value, 0.0f, 1.0f));

			lattice_lrg_paint_label(self, list, when, bx - 10.0f - wt, by + 9.0f, 0.0f, 11.0f, LRG_FACE_REGULAR, &soft);
		}
	}

	/* a sticker or a single big emoji floats; everything else has a bubble */
	if (!row->compact && lattice_timeline_item_get_kind(row->item) != LATTICE_TIMELINE_ITEM_KIND_STICKER &&
	    !lattice_timeline_item_get_big_emoji(row->item))
		paint_bubble(self, row, list, bx, by);

	if (lattice_timeline_item_get_reply_to(row->item) != NULL)
	{
		const gchar *text = lattice_timeline_item_get_reply_preview(row->item);
		GrlColor bar = lattice_lrg_color(row->own ? p->on_accent : p->highlight, 0.8);
		GrlColor soft = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 0.82);

		(void)lattice_lrg_view_hit(view, bx, by, row->bubble_w, 28.0f, HIT_REPLY, lattice_timeline_item_get_reply_to(row->item));
		lrg_paint_list_rect(list, bx + row->pad_x, at + 1.0f, 3.0f, 18.0f, 1.5f, &bar);
		lattice_lrg_paint_label(self, list, text != NULL ? text : "An earlier message", bx + row->pad_x + 10.0f, at + 2.0f,
		                        inner - 10.0f, 12.0f, LRG_FACE_REGULAR, &soft);
		at += 26.0f;
	}
	if (row->has_image)
	{
		paint_image(view, row, list, bx + row->pad_x, at);
		at += (gfloat)row->image_h + (row->text != NULL ? 6.0f : 0.0f);
	}
	if (row->panel_h > 0.0f)
	{
		GrlColor soft = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 0.80);

		lattice_lrg_card_paint(view, row->item, list, bx + row->pad_x, at, inner, &ink, &soft);
		at += row->panel_h;
	}
	else if (row->card != NULL)
	{
		GrlColor disc = lattice_lrg_color(row->own ? p->on_accent : p->highlight, 0.22);
		GrlColor soft = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 0.80);

		if (lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO)
			lattice_lrg_voice_paint(view, row->item, list, bx + row->pad_x, at, inner, &ink, &soft, HIT_SOUND, HIT_WAVE);
		else
		{
			(void)lattice_lrg_view_hit(view, bx, at, row->bubble_w, 40.0f, HIT_CARD, NULL);
			lrg_paint_list_circle(list, bx + row->pad_x + 19.0f, at + 19.0f, 19.0f, &disc);
			lrg_paint_list_icon(list, lrg_paint_icon_from_name(row->card_icon), bx + row->pad_x + 10.0f, at + 10.0f, 18.0f, 1.8f, &ink);
			lattice_lrg_paint_label(self, list, row->card, bx + row->pad_x + 50.0f, at + 1.0f, inner - 50.0f, 14.0f, LRG_FACE_BOLD, &ink);
			lattice_lrg_paint_label(self, list, row->card_detail, bx + row->pad_x + 50.0f, at + 21.0f, inner - 50.0f, 12.0f,
			                        LRG_FACE_REGULAR, &soft);
		}
		at += 42.0f + (row->text != NULL ? 4.0f : 0.0f);
	}
	if (row->text != NULL)
	{
		if (row->cursor != row->anchor)
		{
			GrlColor c = lattice_lrg_color(row->own ? p->on_accent : p->accent, 0.40);
			RectPaint r;

			r.list = list;
			r.x = bx + row->pad_x;
			r.y = at;
			r.color = &c;
			lrg_text_layout_foreach_rect(row->text, MIN(row->cursor, row->anchor), MAX(row->cursor, row->anchor), paint_rect, &r);
		}
		lrg_text_layout_paint(row->text, list, bx + row->pad_x, at, &ink);
		at += row->text_h;
	}
	preview = lattice_timeline_item_get_url_preview(row->item);
	if (preview != NULL)
	{
		GrlColor bar = lattice_lrg_color(row->own ? p->on_accent : p->link, 0.9);
		GrlColor soft = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 0.80);

		const gchar *site = lattice_url_preview_get_site_name(preview);
		GrlTexture *picture = lattice_app_get_media_shown(self->app, view->pane->room_id, row->item)
		                      ? lattice_lrg_media_get(self, lattice_url_preview_get_image_mxc(preview), 160) : NULL;
		gfloat from = bx + row->pad_x + 12.0f;
		gfloat space = inner - 12.0f;

		(void)lattice_lrg_view_hit(view, bx, at + 4.0f, row->bubble_w, 70.0f, HIT_PREVIEW, lattice_url_preview_get_url(preview));
		lattice_lrg_view_tip(view, lattice_url_preview_get_url(preview));
		lrg_paint_list_rect(list, bx + row->pad_x, at + 10.0f, 3.0f, 58.0f, 1.5f, &bar);
		if (picture != NULL)
		{
			gdouble w = 0.0;
			gdouble h = 0.0;

			lattice_lrg_fit_size((guint)grl_texture_get_width(picture), (guint)grl_texture_get_height(picture), 58.0, 58.0, &w, &h);
			lrg_paint_list_image(list, picture, NULL, from, at + 10.0f + (58.0f - (gfloat)h) * 0.5f, (gfloat)w, (gfloat)h, 6.0f, NULL);
			from += (gfloat)w + 10.0f;
			space -= (gfloat)w + 10.0f;
		}
		lattice_lrg_paint_label(self, list, site != NULL && *site != '\0' ? site : lattice_url_preview_get_url(preview), from, at + 9.0f,
		                        space, 11.0f, LRG_FACE_REGULAR, &soft);
		lattice_lrg_paint_label(self, list, lattice_url_preview_get_title(preview), from, at + 26.0f, space, 13.0f, LRG_FACE_BOLD, &ink);
		lattice_lrg_paint_label(self, list, lattice_url_preview_get_description(preview), from, at + 48.0f, space, 12.0f,
		                        LRG_FACE_REGULAR, &soft);
	}
	if (row->link_h > 0.0f)
	{
		GrlColor soft = lattice_lrg_color(row->own ? p->on_accent : row->compact ? p->text : p->bubble_text, 0.80);

		lattice_lrg_video_paint(view, row->item, list, bx + row->pad_x, by + row->bubble_h - row->pad_y - row->link_h + 8.0f, inner, &ink, &soft);
	}
	paint_foot(view, row, list, x, by + row->bubble_h, width);
	paint_receipts(view, row, list, row->own ? bx - 10.0f : x + width - SIDE_PADDING, by + row->bubble_h - 16.0f);
	if (lattice_timeline_item_get_edited(row->item))
	{
		gfloat w = lattice_lrg_label_width(self, "edited", 10.5f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, "edited", row->own ? bx - w - 8.0f : bx + row->bubble_w + 8.0f,
		                        by + row->bubble_h - 18.0f, 0.0f, 10.5f, LRG_FACE_REGULAR, &dim);
	}
	if ((view->inside || selected) && lattice_timeline_item_get_send_state(row->item) != LATTICE_SEND_STATE_FAILED &&
	    lattice_timeline_cursor_accepts(row->item))
		paint_tools(view, row, list, x, by, width);
}

static gboolean
row_step(
	LatticeLrgView *view,
	gfloat          delta
){
	Row *row = view->data;
	gboolean busy;

	lrg_spring_set_target(&row->hover, view->inside ? 1.0f : 0.0f);
	if (!view->lattice->effects.animations)
	{
		lrg_spring_snap(&row->hover, row->hover.target);
		lrg_spring_snap(&row->flash, 0.0f);
		return FALSE;
	}
	/* it flew in once: not again each time it is scrolled into view */
	if (row->arriving > 0.0f && (row->arriving -= delta) <= 0.0f)
		lrg_widget_set_appear(LRG_WIDGET(view), LRG_APPEAR_NONE, 0.0f);
	busy = lrg_spring_step(&row->hover, delta) || row->arriving > 0.0f;
	return lrg_spring_step(&row->flash, delta) || busy;
}

/* ── the pointer ──────────────────────────────────────────────────────── */

/* A point of the window in the text's own coordinates. */
static void
to_text(
	LatticeLrgView *view,
	Row            *row,
	gfloat         *x,
	gfloat         *y
){
	*x -= lrg_widget_get_world_x(LRG_WIDGET(view)) + row->left + row->bubble_x + row->pad_x;
	*y -= lrg_widget_get_world_y(LRG_WIDGET(view)) + row->bubble_y + row->pad_y + reply_height(row);
	if (row->has_image)
		*y -= (gfloat)row->image_h + 6.0f;
	/* the same order as where it is painted: a video's box, or a card */
	if (row->panel_h > 0.0f)
		*y -= row->panel_h;
	else if (row->card != NULL)
		*y -= 46.0f;
}

typedef struct
{
	LatticeChatController *controller;
	gchar                 *txn;
	gchar                 *sessions;   /* the unverified ones the question names */
} RetryAsk;

static void
retry_ask_free(
	gpointer data
){
	RetryAsk *ask = data;

	g_object_unref(ask->controller);
	g_free(ask->txn);
	g_free(ask->sessions);
	g_free(ask);
}

/* "Send anyway" for a message that failed. */
static void
on_retry_anyway(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	RetryAsk *ask = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && !lattice_lrg_is_locked(self))
	{
		(void)lattice_chat_controller_accept_unverified_seen(ask->controller, ask->sessions);
		if (!lattice_chat_controller_retry(ask->controller, ask->txn, &error))
			lattice_lrg_set_status(self, error->message);
	}
	retry_ask_free(ask);
}

static void
act(
	LatticeLrgPane      *pane,
	Row                 *row,
	const LatticeLrgHit *hit
){
	LatticeLrgBackend *self = pane->self;
	g_autoptr(GError) error = NULL;
	const gchar *id = lattice_timeline_item_get_event_id(row->item);
	const gchar *txn = lattice_timeline_item_get_txn_id(row->item);

	if (lattice_lrg_card_clicked(pane, row->item, hit))
		return;
	switch (hit->id)
	{
	case HIT_REACTION:
		(void)lattice_chat_controller_toggle_reaction(pane->controller, id, hit->data, &error);
		break;
	case HIT_RETRY:
		if (!lattice_chat_controller_retry(pane->controller, txn, &error) &&
		    g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			RetryAsk *ask = g_new0(RetryAsk, 1);

			ask->controller = g_object_ref(pane->controller);
			ask->txn = g_strdup(txn);
			ask->sessions = g_strdup(lattice_chat_controller_get_unverified_key(pane->controller));
			lattice_lrg_ask_text(self, "Send to unverified devices?", error->message, "Send anyway", on_retry_anyway, ask,
			                     retry_ask_free);
			g_clear_error(&error);
		}
		break;
	case HIT_DISCARD:
		(void)lattice_chat_controller_discard(pane->controller, txn, &error);
		break;
	case HIT_THREAD:
	{
		g_autofree gchar *room = g_strdup(pane->room_id);
		g_autofree gchar *root = g_strdup(id);

		lattice_lrg_open_thread(self, room, root);
		break;
	}
	case HIT_REPLY:
	{
		g_autofree gchar *target = g_strdup(hit->data);

		lattice_lrg_reveal_event(self, pane->room_id, target);
		break;
	}
	case HIT_PREVIEW:
		lattice_lrg_open_uri(self, hit->data);
		break;
	case HIT_IMAGE:
		lattice_app_show_media(self->app, pane->room_id, row->item);
		(void)lattice_lrg_media_get(self, lattice_timeline_item_get_media_mxc(row->item), IMAGE_SIDE);
		break;
	case HIT_SOUND:
		lattice_lrg_voice_toggle(self, row->item);
		break;
	case HIT_WAVE:
		/* a place in what plays; else it starts */
		if (!lattice_lrg_voice_seek(self, row->item, hit->width > 0.0f ? (self->pointer_x - hit->x) / hit->width : 0.0))
			lattice_lrg_voice_toggle(self, row->item);
		break;
	case LATTICE_LRG_HIT_SOUND_OUTSIDE:
		lattice_lrg_play_outside(self, lattice_timeline_item_get_media_mxc(row->item), lattice_timeline_item_get_media_filename(row->item));
		break;
#ifdef LATTICE_HAVE_GST
	case LATTICE_LRG_HIT_SOUND_VOLUME:
		lattice_voice_play_set_volume(hit->width > 0.0f ? (self->pointer_x - hit->x) / hit->width : 1.0);
		break;
#endif
	case HIT_VIEW:
		lattice_lrg_view_message(self, row->item);
		break;
	case HIT_PLAY:
		row->playing = TRUE;
		break;
	case HIT_AVATAR:
		lattice_lrg_view_picture(self, NULL, lattice_timeline_item_get_avatar_mxc(row->item), NULL,
		                         lattice_timeline_item_get_sender_name(row->item));
		break;
	case HIT_VERIFY:
		lattice_lrg_open_devices_of(self, pane->room_id, lattice_timeline_item_get_sender_id(row->item));
		break;
	case HIT_UNDERSTAND:
	{
		LatticeSecurityCenter *security = lattice_app_get_security(self->app);

		if (security != NULL)
			(void)lattice_security_center_acknowledge_identity(security, lattice_timeline_item_get_sender_id(row->item), &error);
		break;
	}
	case HIT_TOOL:
		if (strcmp(hit->data, "menu") == 0)
			lattice_lrg_open_menu(self, row->item, hit->x, hit->y + hit->height + 4.0f);
		else
			lattice_lrg_message_action(self, row->item, hit->data);
		break;
	case HIT_CARD:
		if (lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_FILE)
		{
			lattice_lrg_message_action(self, row->item, "save");
			break;
		}
		lattice_lrg_set_status(self, "There is nothing to open here");
		break;
	default:
		break;
	}
	if (error != NULL)
		lattice_lrg_set_status(self, error->message);
}

static gboolean
row_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Row *row = view->data;
	gfloat x = lrg_ui_event_get_x(event);
	gfloat y = lrg_ui_event_get_y(event);
	const LatticeLrgHit *hit;

	if ((row->kind != LATTICE_LRG_ROW_MESSAGE && row->kind != LATTICE_LRG_ROW_WARNING) || view->pane->controller == NULL)
		return FALSE;
	if (row->kind == LATTICE_LRG_ROW_MESSAGE && lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN &&
	    lrg_ui_event_get_button(event) == GRL_MOUSE_BUTTON_RIGHT)
	{
		lattice_lrg_open_menu(self, row->item, x, y);
		return TRUE;
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit != NULL)
	{
		LatticeLrgHit copy = *hit;

		/* acting may drop this row, and the hit's text with it */
		copy.data = g_strdup(hit->data);
		g_object_ref(view);
		act(view->pane, row, &copy);
		g_object_unref(view);
		g_free(copy.data);
		return TRUE;
	}
	if (row->kind != LATTICE_LRG_ROW_MESSAGE)
		return view->pressed >= 0;
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		if (lrg_ui_event_get_button(event) != 0 || view->pressed >= 0)
			return view->pressed >= 0;
		if (row->text == NULL)
			return FALSE;
		to_text(view, row, &x, &y);
		g_clear_pointer(&row->pressed_link, g_free);
		row->pressed_link = g_strdup(lrg_text_layout_link_at(row->text, x, y));
		row->anchor = row->cursor = lrg_text_layout_index_at(row->text, x, y);
		row->selecting = TRUE;
		return TRUE;
	case LRG_UI_EVENT_MOUSE_MOVE:
		if (!row->selecting)
			return FALSE;
		to_text(view, row, &x, &y);
		row->cursor = lrg_text_layout_index_at(row->text, x, y);
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		if (!row->selecting)
			return FALSE;
		row->selecting = FALSE;
		if (row->cursor == row->anchor)
		{
			/* a click: a link, or a spoiler to open */
			if (row->pressed_link != NULL)
				lattice_lrg_open_uri(self, row->pressed_link);
			else
			{
				row->reveal = !row->reveal;
				lrg_text_layout_set_reveal(row->text, row->reveal);
			}
		}
		else if (self->has_window)
		{
			g_autofree gchar *text = lattice_lrg_copied_text(row->has_image || row->card != NULL ||
			                                                 lattice_timeline_item_get_kind(row->item) == LATTICE_TIMELINE_ITEM_KIND_EMOTE ||
			                                                 lattice_timeline_item_get_kind(row->item) ==
			                                                 LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE ? NULL
			                                                 : lattice_timeline_item_get_rich_text(row->item),
			                                                 lrg_text_layout_get_text(row->text),
			                                                 MIN(row->anchor, row->cursor), MAX(row->anchor, row->cursor),
			                                                 row->reveal);

			SetClipboardText(text);
			lattice_lrg_set_status(self, "Copied");
		}
		return TRUE;
	default:
		return FALSE;
	}
}

static const LatticeLrgViewFuncs row_funcs = { row_measure, NULL, row_paint, NULL, row_step, row_event };

/* ── rows of the list ─────────────────────────────────────────────────── */

static LrgWidget *
create_row(
	LrgFlowList *list,
	gpointer     item,
	gpointer     user_data
){
	LatticeLrgPane *pane = user_data;
	LatticeLrgBackend *self = pane->self;
	Row *row = g_new0(Row, 1);
	LatticeLrgView *view;

	(void)list;
	row->item = g_object_ref(item);
	lrg_spring_init_full(&row->hover, 0.0f, 0.20f, 1.0f);
	lrg_spring_init_full(&row->flash, 0.0f, 2.4f, 1.0f);
	row_read(pane, row);
	view = lattice_lrg_view_new(self, &row_funcs, row, row_free);
	view->pane = pane;

	/* what arrived after the room was opened flies in */
	if (self->effects.animations && row->kind == LATTICE_LRG_ROW_MESSAGE &&
	    lattice_timeline_item_get_timestamp(row->item) > MAX(pane->opened_at, pane->flown_to))
	{
		lrg_widget_set_appear(LRG_WIDGET(view), row->own ? LRG_APPEAR_FLY_UP : LRG_APPEAR_FLY_RIGHT, 0.0f);
		pane->flown_to = lattice_timeline_item_get_timestamp(row->item);
		row->arriving = 1.5f;
	}
	if (pane->reveal_id != NULL && g_strcmp0(pane->reveal_id, lattice_timeline_item_get_event_id(row->item)) == 0)
	{
		row->flash.value = 1.0f;
		g_clear_pointer(&pane->reveal_id, g_free);
	}
	return LRG_WIDGET(view);
}

/* Lights the row at @position up; FALSE when there is none yet. */
gboolean
lattice_lrg_timeline_light(
	LatticeLrgPane    *pane,
	guint              position
){
	LrgWidget *widget = lrg_flow_list_get_row(pane->timeline_list, position);

	if (widget == NULL)
		return FALSE;
	((Row *)LATTICE_LRG_VIEW(widget)->data)->flash.value = 1.0f;
	lrg_widget_queue_layout(widget);
	return TRUE;
}

static gboolean
rebind_row(
	LrgFlowList *list,
	LrgWidget   *widget,
	gpointer     item,
	gpointer     user_data
){
	Row *row = LATTICE_LRG_VIEW(widget)->data;

	(void)list;
	/* another message: what was opened in the one before stays closed */
	if (g_strcmp0(lattice_timeline_item_get_event_id(row->item), lattice_timeline_item_get_event_id(item)) != 0 &&
	    lattice_timeline_item_get_event_id(row->item) != NULL)
		row->reveal = row->playing = FALSE;
	g_set_object(&row->item, item);
	row->anchor = row->cursor = 0;
	row->selecting = FALSE;
	row_read(user_data, row);
	lrg_widget_queue_layout(widget);
	return TRUE;
}

/* Older history when the top comes near; read when the end is shown. */
static void
on_scrolled(
	LrgFlowList *list,
	gpointer     user_data
){
	LatticeLrgPane *pane = user_data;
	LatticeLrgBackend *self = pane->self;
	guint first;

	if (pane->room_id == NULL || lattice_lrg_is_locked(self))
		return;
	if (lrg_flow_list_get_visible_range(list, &first, NULL) && first < 8 && pane->older_cancel == NULL)
	{
		if (pane->thread_root != NULL)
		{
			if (lattice_app_can_load_older_thread(self->app, pane->room_id, pane->thread_root))
				lattice_app_load_older_thread(self->app, pane->room_id, pane->thread_root);
		}
		else if (lattice_app_can_load_older(self->app, pane->room_id))
			lattice_app_load_older(self->app, pane->room_id);
	}
}

/* Pages in a row that bring no row before filling the view rests, and for
 * how long */
#define OLDER_EMPTY_MAX (5)
#define OLDER_REST_US   (30 * G_USEC_PER_SEC)

typedef struct
{
	LatticeLrgBackend *self;
	GCancellable      *cancel;   /* the pane that has it asked */
} Older;

static void
on_older_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Older *o = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_app_load_older_finish(LATTICE_APP(source), result, &error);
	guint i;

	for (i = 0; o->self->panes != NULL && i < o->self->panes->len; i++)
	{
		LatticeLrgPane *pane = g_ptr_array_index(o->self->panes, i);
		guint n;

		if (pane->older_cancel != o->cancel)
			continue;
		g_clear_object(&pane->older_cancel);
		n = pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)) : 0;
		if (!ok)
			pane->older_empty = OLDER_EMPTY_MAX;
		else
			pane->older_empty = n > pane->older_before ? 0 : pane->older_empty + 1;
		if (pane->older_empty >= OLDER_EMPTY_MAX)
			pane->older_retry_at = g_get_monotonic_time() + OLDER_REST_US;
		lattice_lrg_wake(o->self);
	}
	g_object_unref(o->cancel);
	g_object_unref(o->self);
	g_free(o);
}

/*
 * lattice_lrg_timeline_fill:
 *
 * A conversation shorter than its view cannot be scrolled, so nobody could
 * reach the top to ask for more: after a night offline a room has only what
 * came since.  While the rows do not fill the view the next page is loaded.
 * A thread's history is its thread's.
 */
void
lattice_lrg_timeline_fill(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	guint n;
	guint first = 0;
	guint last = 0;
	Older *o;

	if (pane->room_id == NULL || pane->thread_root != NULL || pane->timeline == NULL || pane->older_cancel != NULL ||
	    lattice_lrg_is_locked(self) || lrg_widget_get_height(LRG_WIDGET(pane->timeline_list)) <= 0.0f)
		return;
	if (pane->older_empty >= OLDER_EMPTY_MAX)
	{
		if (g_get_monotonic_time() < pane->older_retry_at)
			return;
		pane->older_empty = 0;
	}
	n = g_list_model_get_n_items(G_LIST_MODEL(pane->timeline));
	if (n > 0 && (!lrg_flow_list_get_visible_range(pane->timeline_list, &first, &last) || first > 0 || last + 1 < n))
		return;
	if (n > 0)
	{
		LrgWidget *top = lrg_flow_list_get_row(pane->timeline_list, 0);

		/* all of them are on screen, but not whole */
		if (top == NULL || lrg_widget_get_y(top) < -1.0f)
			return;
	}
	if (!lattice_app_can_load_older(self->app, pane->room_id))
		return;
	pane->older_cancel = g_cancellable_new();
	pane->older_before = n;
	o = g_new0(Older, 1);
	o->self = g_object_ref(self);
	o->cancel = g_object_ref(pane->older_cancel);
	lattice_app_load_older_async(self->app, pane->room_id, pane->older_cancel, on_older_page, o);
}

/*
 * lattice_lrg_timeline_seen:
 *
 * Marks the open room or thread as read if somebody can see its end: the
 * newest message shown, nothing over it, the window focused, not locked.
 * Called whenever one of these may have come true.
 */
void
lattice_lrg_timeline_seen(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	/* beside the one with the focus a room is on screen, not read */
	if (pane != self->pane || pane->room_id == NULL || pane->timeline_list == NULL || !self->focused || lattice_lrg_is_covered(self) ||
	    lattice_lrg_is_locked(self) || !lrg_flow_list_get_at_end(pane->timeline_list))
		return;
	pane->unseen = 0;
	if (pane->thread_root != NULL)
		lattice_app_mark_thread_read(self->app, pane->room_id, pane->thread_root);
	else
		lattice_app_mark_read(self->app, pane->room_id);
}

static void
on_at_end(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeLrgPane *pane = user_data;

	(void)pspec;
	if (lrg_flow_list_get_at_end(LRG_FLOW_LIST(object)))
		pane->unseen = 0;
	lattice_lrg_timeline_seen(pane);
}

/* How many reactions a message has, all kinds together. */
static guint
count_reactions(
	LatticeTimelineItem *item
){
	GListModel *all = lattice_timeline_item_get_reactions(item);
	guint n = 0;
	guint i;

	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeReaction) r = g_list_model_get_item(all, i);

		n += lattice_reaction_get_count(r);
	}
	return n;
}

/* The middle of an item's row, for a burst; FALSE when it is not shown. */
static gboolean
row_center(
	LatticeLrgPane    *pane,
	guint              position,
	gfloat            *x,
	gfloat            *y
){
	LrgWidget *widget = lrg_flow_list_get_row(pane->timeline_list, position);
	Row *row;

	if (widget == NULL || !lrg_widget_get_visible(widget))
		return FALSE;
	row = LATTICE_LRG_VIEW(widget)->data;
	*x = lrg_widget_get_world_x(widget) + row->bubble_x + MIN(row->bubble_w * 0.5f, 120.0f);
	*y = lrg_widget_get_world_y(widget) + row->bubble_y + row->bubble_h;
	return *y > lrg_widget_get_world_y(LRG_WIDGET(pane->timeline_list));
}

/*
 * on_timeline_changed:
 *
 * Particles for what just happened.  Runs after the list took the change
 * in; whether a message mentions the user is the library's to say (the
 * room's highlight count), never guessed from the text.
 */
static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgPane *pane = user_data;
	LatticeLrgBackend *self = pane->self;
	guint n = g_list_model_get_n_items(model);
	gfloat x;
	gfloat y;
	guint i;

	lattice_lrg_wake(self);
	for (i = position; i < position + added && i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i);
		const gchar *id = lattice_timeline_item_get_event_id(item);
		guint reactions;

		if (id == NULL || lattice_timeline_item_is_virtual(item))
			continue;
		reactions = count_reactions(item);
		if (removed == added && reactions > GPOINTER_TO_UINT(g_hash_table_lookup(pane->seen_reactions, id)) &&
		    row_center(pane, i, &x, &y))
			lattice_lrg_burst(self, LRG_BURST_REACT, x, y);
		if (reactions > 0 || g_hash_table_contains(pane->seen_reactions, id))
			g_hash_table_insert(pane->seen_reactions, g_strdup(id), GUINT_TO_POINTER(reactions));

		/* a sync brings several at once */
		if (position + added == n && i >= position + removed && !lattice_timeline_item_get_is_own(item) &&
		    lattice_timeline_item_get_timestamp(item) > pane->opened_at && !lrg_flow_list_get_at_end(pane->timeline_list))
			pane->unseen++;

		/* new at the end, after the room was opened, by somebody else */
		if (removed < added && i + 1 == n && !lattice_timeline_item_get_is_own(item) &&
		    lattice_timeline_item_get_timestamp(item) > pane->opened_at)
		{
			LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, pane->room_id);
			gboolean mention = room != NULL && lattice_room_list_item_get_highlight_count(room) > 0;
			LrgWidget *area = LRG_WIDGET(pane->timeline_list);

			lattice_lrg_burst(self, mention ? LRG_BURST_MENTION : LRG_BURST_RECEIVE,
			                  lrg_widget_get_world_x(area) + SIDE_PADDING + AVATAR * 0.5f,
			                  lrg_widget_get_world_y(area) + lrg_widget_get_height(area) - 34.0f);
		}
	}
	/* following the end, the list stays there without saying so again */
	if (added > removed && position + added == n)
		lattice_lrg_timeline_seen(pane);
}

/* ── the "jump to latest" pill ────────────────────────────────────────── */

void
lattice_lrg_timeline_build(
	LatticeLrgPane    *pane
){
	pane->timeline_list = lrg_flow_list_new();
	lrg_flow_list_set_stick_to_end(pane->timeline_list, TRUE);
	lrg_flow_list_set_funcs(pane->timeline_list, create_row, rebind_row, pane, NULL);
	g_signal_connect(pane->timeline_list, "scrolled", G_CALLBACK(on_scrolled), pane);
	g_signal_connect(pane->timeline_list, "notify::at-end", G_CALLBACK(on_at_end), pane);
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->timeline_list));
	g_object_unref(pane->timeline_list);
}

/* Shows the open room's (or thread's) timeline, from its end. */
void
lattice_lrg_timeline_rebind(
	LatticeLrgPane    *pane
){
	guint i;

	if (pane->older_cancel != NULL)
		(void)g_cancellable_cancel(pane->older_cancel);
	g_clear_object(&pane->older_cancel);
	pane->older_empty = 0;
	pane->unseen = 0;
	pane->opened_at = g_get_real_time() / 1000;
	pane->flown_to = 0;
	g_hash_table_remove_all(pane->seen_reactions);
	for (i = 0; pane->timeline != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(pane->timeline), i);
		guint n = count_reactions(item);

		if (n > 0 && lattice_timeline_item_get_event_id(item) != NULL)
			g_hash_table_insert(pane->seen_reactions, g_strdup(lattice_timeline_item_get_event_id(item)),
			                    GUINT_TO_POINTER(n));
	}
	lrg_flow_list_set_model(pane->timeline_list, pane->timeline != NULL ? G_LIST_MODEL(pane->timeline) : NULL);
	if (pane->timeline != NULL)
		pane->timeline_changed_id = g_signal_connect_after(pane->timeline, "items-changed",
		                                                   G_CALLBACK(on_timeline_changed), pane);
}

/* What a row says, as it is drawn, or NULL; for the tests. */
const gchar *
lattice_lrg_timeline_row_text(
	LatticeLrgView *view
){
	const Row *row = view->data;

	return row->text != NULL ? lrg_text_layout_get_text(row->text) : NULL;
}

/* Reads every row again: another theme, scene or font. */
void
lattice_lrg_timeline_redraw(
	LatticeLrgPane    *pane
){
	guint n = pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)) : 0;
	guint i;

	if (pane->timeline_list == NULL)
		return;
	for (i = 0; i < n; i++)
	{
		LrgWidget *widget = lrg_flow_list_get_row(pane->timeline_list, i);

		if (widget == NULL)
			continue;
		row_read(pane, LATTICE_LRG_VIEW(widget)->data);
		lrg_widget_queue_layout(widget);
	}
}
