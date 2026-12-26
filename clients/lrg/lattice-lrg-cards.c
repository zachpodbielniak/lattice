/* lattice-lrg-cards.c - polls and places in messages, and the banner
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A poll shows its counts only while the library says they are visible, and
 * a click is a vote the library reads (it replaces or toggles).  A place is
 * text and two buttons: no map is ever fetched; the link to one opens on a
 * click only.
 *
 * The banner under the header has a line for the room's pinned messages and
 * one for each running live location.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <string.h>

#define ANSWER_HEIGHT (38.0f)
#define LINE_HEIGHT   (34.0f)
#define MAX_LIVE      (3)

enum
{
	HIT_SECURITY,
	HIT_HELD,
	HIT_MOVED,
	HIT_PIN,
	HIT_PINS,
	HIT_STOP_LIVE,
	HIT_LIVE_MAP       /* and up: one for each share */
};

/* ── polls ────────────────────────────────────────────────────────────── */

static LrgTextLayout *
wrapped(
	LatticeLrgBackend *self,
	const gchar       *text,
	gfloat             width
){
	LrgTextLayout *layout = lrg_text_layout_new(text != NULL ? text : "");

	lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL,
	                          self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(layout, 14.5f);
	lrg_text_layout_add_span(layout, 0, G_MAXSIZE, LRG_TEXT_LAYOUT_STYLE_BOLD, NULL, NULL, 1.0f, NULL);
	lrg_text_layout_set_width(layout, width);
	lrg_text_layout_set_max_lines(layout, 6);
	return layout;
}

/* A button in the colour of the text around it: a bubble may be any. */
void
lattice_lrg_paint_ink_button(
	LatticeLrgView *view,
	LrgPaintList   *list,
	const gchar    *label,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	const GrlColor *ink,
	gint            id
){
	LatticeLrgBackend *self = view->lattice;
	gfloat w = lattice_lrg_label_width(self, label, 13.0f, LRG_FACE_BOLD);
	gboolean over = lattice_lrg_view_hit(view, x, y, width, height, id, NULL);
	GrlColor bg = *ink;
	GrlColor line = *ink;

	bg.a = over ? 60 : 24;
	line.a = over ? 160 : 80;
	lrg_paint_list_rect(list, x, y, width, height, 9.0f, &bg);
	lrg_paint_list_border(list, x, y, width, height, 9.0f, 1.0f, &line);
	lattice_lrg_paint_label(self, list, label, x + (width - w) * 0.5f, y + (height - 16.0f) * 0.5f, 0.0f, 13.0f, LRG_FACE_BOLD,
	                        ink);
}

/* How tall a poll or a place is at @width; 0 for anything else. */
gfloat
lattice_lrg_card_height(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               width
){
	LatticePoll *poll = lattice_timeline_item_get_poll(item);

	if (poll != NULL)
	{
		g_autoptr(LrgTextLayout) question = wrapped(self, lattice_poll_get_question(poll), width);
		gfloat h = 0.0f;

		lrg_text_layout_get_size(question, NULL, &h);
		return h + 8.0f + (gfloat)g_list_model_get_n_items(lattice_poll_get_answers(poll)) * ANSWER_HEIGHT +
		       (lattice_poll_get_can_end(poll) ? 34.0f : 22.0f);
	}
	if (lattice_timeline_item_get_location(item) != NULL)
		return 80.0f;
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
		return lattice_lrg_video_height(self, item, width);
	if (lattice_timeline_item_get_game(item) != NULL)
		return lattice_lrg_game_height(lattice_timeline_item_get_game(item), width);
	return 0.0f;
}

static void
paint_poll(
	LatticeLrgView *view,
	LatticePoll    *poll,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	const GrlColor *ink,
	const GrlColor *soft
){
	LatticeLrgBackend *self = view->lattice;
	GListModel *answers = lattice_poll_get_answers(poll);
	gboolean visible = lattice_poll_get_results_visible(poll);
	gboolean votable = lattice_poll_can_vote(poll);
	g_autoptr(LrgTextLayout) question = wrapped(self, lattice_poll_get_question(poll), width);
	g_autofree gchar *summary = lattice_poll_dup_summary(poll);
	gfloat h = 0.0f;
	guint i;

	lrg_text_layout_get_size(question, NULL, &h);
	lrg_text_layout_paint(question, list, x, y, ink);
	y += h + 8.0f;
	for (i = 0; i < g_list_model_get_n_items(answers); i++, y += ANSWER_HEIGHT)
	{
		g_autoptr(LatticePollAnswer) answer = g_list_model_get_item(answers, i);
		g_autofree gchar *label = lattice_poll_dup_answer_label(poll, answer);
		gboolean mine = lattice_poll_answer_get_selected(answer);
		gboolean over = votable && lattice_lrg_view_hit(view, x, y, width, ANSWER_HEIGHT - 5.0f, LATTICE_LRG_HIT_VOTE,
		                                                lattice_poll_answer_get_id(answer));
		GrlColor bg = *ink;
		GrlColor line = *ink;
		GrlColor bar = *ink;

		bg.a = over ? 40 : 20;
		line.a = mine ? 230 : over ? 120 : 50;
		bar.a = lattice_poll_answer_get_winning(answer) ? 90 : 50;
		lrg_paint_list_rect(list, x, y, width, ANSWER_HEIGHT - 5.0f, 9.0f, &bg);
		if (visible)
			lrg_paint_list_rect(list, x, y, width * (gfloat)MIN(lattice_poll_answer_get_percent(answer), 100) / 100.0f,
			                    ANSWER_HEIGHT - 5.0f, 9.0f, &bar);
		lrg_paint_list_border(list, x, y, width, ANSWER_HEIGHT - 5.0f, 9.0f, mine ? 2.0f : 1.0f, &line);
		if (mine)
			lrg_paint_list_icon(list, LRG_ICON_CHECK, x + 10.0f, y + 9.0f, 14.0f, 2.2f, ink);
		lattice_lrg_paint_label(self, list, label, x + (mine ? 32.0f : 12.0f), y + 7.5f, width - (mine ? 42.0f : 24.0f), 13.5f,
		                        mine ? LRG_FACE_BOLD : LRG_FACE_REGULAR, ink);
	}
	if (lattice_poll_get_can_end(poll))
	{
		lattice_lrg_paint_ink_button(view, list, "End poll", x + width - 84.0f, y + 2.0f, 84.0f, 28.0f, ink, LATTICE_LRG_HIT_END_POLL);
		width -= 94.0f;
		y += 6.0f;
	}
	lattice_lrg_paint_label(self, list, summary, x, y + 2.0f, width, 12.0f, LRG_FACE_REGULAR, soft);
}

static void
paint_place(
	LatticeLrgView  *view,
	LatticeLocation *place,
	LrgPaintList    *list,
	gfloat           x,
	gfloat           y,
	gfloat           width,
	const GrlColor  *ink,
	const GrlColor  *soft
){
	LatticeLrgBackend *self = view->lattice;
	const gchar *name = lattice_location_get_description(place);
	g_autofree gchar *where = lattice_location_format_coordinates(place);
	GrlColor disc = *ink;

	disc.a = 40;
	lrg_paint_list_circle(list, x + 19.0f, y + 19.0f, 19.0f, &disc);
	/* a pin: a drop with a hole */
	lrg_paint_list_circle(list, x + 19.0f, y + 15.0f, 7.0f, ink);
	lrg_paint_list_triangle(list, x + 12.8f, y + 18.4f, x + 25.2f, y + 18.4f, x + 19.0f, y + 29.0f, ink);
	lrg_paint_list_circle(list, x + 19.0f, y + 15.0f, 2.6f, &disc);
	lattice_lrg_paint_label(self, list, name != NULL && *name != '\0' ? name : "Location", x + 50.0f, y + 1.0f, width - 50.0f,
	                        14.0f, LRG_FACE_BOLD, ink);
	lattice_lrg_paint_label(self, list, where, x + 50.0f, y + 21.0f, width - 50.0f, 12.0f, LRG_FACE_MONO, soft);
	lattice_lrg_paint_ink_button(view, list, "Open map", x, y + 46.0f, 94.0f, 29.0f, ink, LATTICE_LRG_HIT_MAP);
	lattice_lrg_paint_ink_button(view, list, "Copy geo: link", x + 100.0f, y + 46.0f, 126.0f, 29.0f, ink, LATTICE_LRG_HIT_GEO);
}

void
lattice_lrg_card_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft
){
	if (lattice_timeline_item_get_poll(item) != NULL)
		paint_poll(view, lattice_timeline_item_get_poll(item), list, x, y, width, ink, soft);
	else if (lattice_timeline_item_get_location(item) != NULL)
		paint_place(view, lattice_timeline_item_get_location(item), list, x, y, width, ink, soft);
	else if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
		lattice_lrg_video_paint(view, item, list, x, y, width, ink, soft);
	else if (lattice_timeline_item_get_game(item) != NULL)
		lattice_lrg_game_paint(view, lattice_timeline_item_get_game(item), list, x, y, width, ink, soft);
}

static void
copy_geo(
	LatticeLrgBackend *self,
	LatticeLocation   *place
){
	g_autofree gchar *geo = lattice_location_dup_geo_uri(place);

	if (geo == NULL)
		return;
	if (self->has_window)
		SetClipboardText(geo);
	lattice_lrg_set_status(self, "Copied");
}

static void
open_map(
	LatticeLrgBackend *self,
	LatticeLocation   *place
){
	g_autofree gchar *url = lattice_location_dup_map_url(place);

	if (url != NULL)
		lattice_lrg_open_uri(self, url);
}

static void
on_end_answer(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autofree gchar *id = g_steal_pointer(&self->ending_poll);
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (yes && id != NULL && self->pane->controller != NULL && !lattice_chat_controller_end_poll(self->pane->controller, id, &error))
		lattice_lrg_set_status(self, error->message);
}

/* A click on a card.  TRUE when the hit was one of a card's. */
gboolean
lattice_lrg_card_clicked(
	LatticeLrgPane      *pane,
	LatticeTimelineItem *item,
	const LatticeLrgHit *hit
){
	LatticeLrgBackend *self = pane->self;
	LatticePoll *poll = lattice_timeline_item_get_poll(item);
	LatticeLocation *place = lattice_timeline_item_get_location(item);
	g_autoptr(GError) error = NULL;

	switch (hit->id)
	{
	case LATTICE_LRG_HIT_VOTE:
		if (poll != NULL && !lattice_chat_controller_vote_poll(pane->controller, lattice_poll_get_event_id(poll), hit->data, &error))
			lattice_lrg_set_status(self, error->message);
		return TRUE;
	case LATTICE_LRG_HIT_END_POLL:
		if (poll != NULL)
		{
			g_free(self->ending_poll);
			self->ending_poll = g_strdup(lattice_poll_get_event_id(poll));
			lattice_lrg_ask(self, "End this poll?", "Nobody can vote afterwards, and everybody sees the result.", "End poll",
			                on_end_answer, NULL);
		}
		return TRUE;
	case LATTICE_LRG_HIT_MAP:
		if (place != NULL)
			open_map(self, place);
		return TRUE;
	case LATTICE_LRG_HIT_GEO:
		if (place != NULL)
			copy_geo(self, place);
		return TRUE;
	default:
		if (lattice_lrg_video_clicked(self, item, hit))
			return TRUE;
		return lattice_timeline_item_get_game(item) != NULL && lattice_lrg_game_clicked(pane, lattice_timeline_item_get_game(item), hit->id);
	}
}

/* ── the banner ───────────────────────────────────────────────────────── */

static guint
n_pinned(
	LatticeLrgPane    *pane
){
	return pane->pinned != NULL && pane->thread_root == NULL
	       ? g_list_model_get_n_items(lattice_pinned_messages_get_items(pane->pinned)) : 0;
}

/* The live locations that still run. */
static GPtrArray *
running(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
	GListModel *all = pane->room_id != NULL && pane->thread_root == NULL
	                  ? lattice_app_get_live_locations(self->app, pane->room_id) : NULL;
	gint64 now = g_get_real_time() / 1000;
	guint i;

	for (i = 0; all != NULL && i < g_list_model_get_n_items(all) && out->len < MAX_LIVE; i++)
	{
		g_autoptr(LatticeLiveLocation) live = g_list_model_get_item(all, i);

		if (lattice_live_location_is_live_at(live, now))
			g_ptr_array_add(out, g_steal_pointer(&live));
	}
	return out;
}

/*
 * An upgraded room: what to say about it, or NULL.  Its other half is only
 * named when matrix-glib has checked both rooms.
 */
static const gchar *
moved(
	LatticeLrgPane     *pane,
	const gchar       **target
){
	LatticeLrgBackend *self = pane->self;
	LatticeRoom *room = pane->room_id != NULL && pane->thread_root == NULL ? lattice_app_get_room(self->app, pane->room_id) : NULL;
	const gchar *other;

	if (target != NULL)
		*target = NULL;
	if (room == NULL)
		return NULL;
	if (lattice_room_get_tombstoned(room))
	{
		other = lattice_room_get_successor_id(room);
		if (target != NULL)
			*target = other;
		return other != NULL ? "This room was replaced: open the new one"
		                     : "This room was replaced; the new one is not known to this account";
	}
	other = lattice_room_get_predecessor_id(room);
	if (target != NULL)
		*target = other;
	return other != NULL ? "This room continues an older one: open that" : NULL;
}

static gfloat
banner_measure(
	LatticeLrgView *view,
	gfloat          width
){
	LatticeLrgPane *pane = view->pane;
	g_autoptr(GPtrArray) live = running(pane);
	g_autofree gchar *held = lattice_lrg_held_hint(view->lattice);
	guint lines = live->len + (held != NULL ? 1 : 0) + (n_pinned(pane) > 0 ? 1 : 0) +
	              (lattice_lrg_security_hint(view->lattice) != NULL ? 1 : 0) + (moved(pane, NULL) != NULL ? 1 : 0);

	(void)width;
	pane->banner_lines = lines;
	return lines > 0 ? (gfloat)lines * LINE_HEIGHT + 6.0f : 0.0f;
}

static void
banner_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgPane *pane = view->pane;
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	g_autoptr(GPtrArray) live = running(pane);
	guint n = n_pinned(pane);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	GrlColor bg = lattice_lrg_color(p->highlight, 0.10);
	gfloat left = x + 14.0f;
	gfloat w = width - 28.0f;
	g_autofree gchar *held = lattice_lrg_held_hint(self);
	guint i;

	(void)height;
	y += 4.0f;
	if (lattice_lrg_security_hint(self) != NULL)
	{
		GrlColor warn = lattice_lrg_color(p->warning, 1.0);
		GrlColor ground = lattice_lrg_color(p->warning, 0.14);

		lrg_paint_list_rect(list, left, y, w, LINE_HEIGHT - 4.0f, 9.0f, &ground);
		if (lattice_lrg_view_hit(view, left, y, w, LINE_HEIGHT - 4.0f, HIT_SECURITY, NULL))
			lattice_lrg_paint_selection(self, list, left, y, w, LINE_HEIGHT - 4.0f, 0.4);
		lrg_paint_list_icon(list, LRG_ICON_LOCK, left + 10.0f, y + 8.0f, 14.0f, 1.7f, &warn);
		lattice_lrg_paint_label(self, list, lattice_lrg_security_hint(self), left + 32.0f, y + 6.5f, w - 44.0f, 13.0f,
		                        LRG_FACE_REGULAR, &fg);
		y += LINE_HEIGHT;
	}
	/* what an earlier run did not send waits for the user */
	if (held != NULL)
	{
		GrlColor warn = lattice_lrg_color(p->warning, 1.0);
		GrlColor ground = lattice_lrg_color(p->warning, 0.14);

		lrg_paint_list_rect(list, left, y, w, LINE_HEIGHT - 4.0f, 9.0f, &ground);
		if (lattice_lrg_view_hit(view, left, y, w, LINE_HEIGHT - 4.0f, HIT_HELD, NULL))
			lattice_lrg_paint_selection(self, list, left, y, w, LINE_HEIGHT - 4.0f, 0.4);
		lrg_paint_list_icon(list, LRG_ICON_WARNING, left + 10.0f, y + 8.0f, 14.0f, 1.7f, &warn);
		lattice_lrg_paint_label(self, list, held, left + 32.0f, y + 6.5f, w - 44.0f, 13.0f, LRG_FACE_REGULAR, &fg);
		y += LINE_HEIGHT;
	}
	if (moved(pane, NULL) != NULL)
	{
		const gchar *target;
		const gchar *text = moved(pane, &target);

		lrg_paint_list_rect(list, left, y, w, LINE_HEIGHT - 4.0f, 9.0f, &bg);
		if (target != NULL && lattice_lrg_view_hit(view, left, y, w, LINE_HEIGHT - 4.0f, HIT_MOVED, target))
			lattice_lrg_paint_selection(self, list, left, y, w, LINE_HEIGHT - 4.0f, 0.4);
		lrg_paint_list_icon(list, LRG_ICON_ARROW_RIGHT, left + 10.0f, y + 8.0f, 14.0f, 1.7f, &hot);
		lattice_lrg_paint_label(self, list, text, left + 32.0f, y + 6.5f, w - 44.0f, 13.0f, LRG_FACE_REGULAR, &fg);
		y += LINE_HEIGHT;
	}
	if (n > 0)
	{
		guint index = pane->pinned_index % n;
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(lattice_pinned_messages_get_items(pane->pinned), index);
		g_autofree gchar *text = lattice_pinned_messages_describe(item);
		g_autofree gchar *count = n > 1 ? g_strdup_printf("%u/%u", index + 1, n) : NULL;
		gfloat right = left + w - 34.0f;

		lrg_paint_list_rect(list, left, y, w, LINE_HEIGHT - 4.0f, 9.0f, &bg);
		if (lattice_lrg_view_hit(view, left, y, w - 34.0f, LINE_HEIGHT - 4.0f, HIT_PIN, NULL))
			lattice_lrg_paint_selection(self, list, left, y, w - 34.0f, LINE_HEIGHT - 4.0f, 0.4);
		lrg_paint_list_icon(list, LRG_ICON_STAR, left + 10.0f, y + 8.0f, 14.0f, 1.7f, &hot);
		if (count != NULL)
		{
			right -= lattice_lrg_label_width(self, count, 12.0f, LRG_FACE_BOLD) + 8.0f;
			lattice_lrg_paint_label(self, list, count, right, y + 7.5f, 0.0f, 12.0f, LRG_FACE_BOLD, &hot);
		}
		lattice_lrg_paint_label(self, list, text, left + 32.0f, y + 6.5f, right - left - 42.0f, 13.0f, LRG_FACE_REGULAR, &fg);
		lattice_lrg_paint_button(view, list, LRG_ICON_MENU, NULL, left + w - 31.0f, y + 1.0f, 28.0f, 28.0f, FALSE, HIT_PINS);
		y += LINE_HEIGHT;
	}
	for (i = 0; i < live->len; i++, y += LINE_HEIGHT)
	{
		LatticeLiveLocation *l = g_ptr_array_index(live, i);
		g_autofree gchar *text = lattice_live_location_describe(l, g_get_real_time() / 1000);
		gfloat at = left + w;
		GrlColor dot = lattice_lrg_color(p->success, self->effects.animations ? 0.6 + 0.4 * sin(self->clock * 3.0) : 1.0);

		lrg_paint_list_rect(list, left, y, w, LINE_HEIGHT - 4.0f, 9.0f, &bg);
		lrg_paint_list_circle(list, left + 17.0f, y + 15.0f, 5.0f, &dot);
		if (lattice_live_location_get_own(l))
		{
			at -= 58.0f;
			lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Stop", at, y + 1.0f, 54.0f, 28.0f, FALSE, HIT_STOP_LIVE);
		}
		if (lattice_live_location_get_location(l) != NULL)
		{
			at -= 58.0f;
			lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Map", at, y + 1.0f, 54.0f, 28.0f, FALSE, HIT_LIVE_MAP + (gint)i);
		}
		lattice_lrg_paint_label(self, list, text, left + 32.0f, y + 6.5f, at - left - 42.0f, 13.0f, LRG_FACE_REGULAR, &fg);
	}
}

/* A share ran out, or one began: the banner is another height. */
static gboolean
banner_step(
	LatticeLrgView *view,
	gfloat          delta
){
	LatticeLrgPane *pane = view->pane;
	guint before = pane->banner_lines;

	(void)delta;
	(void)banner_measure(view, 0.0f);
	if (pane->banner_lines != before)
		lattice_lrg_shell_relayout(view->lattice);
	return FALSE;
}

static gboolean
banner_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgPane *pane = view->pane;
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit;
	g_autoptr(GError) error = NULL;
	guint n = n_pinned(pane);

	hit = lattice_lrg_view_clicked(view, event);
	if (hit == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_SECURITY:
		lattice_lrg_open_security(self);
		break;
	case HIT_HELD:
		lattice_lrg_open_held(self);
		break;
	case HIT_MOVED:
	{
		g_autofree gchar *room = g_strdup(hit->data);

		if (lattice_room_list_model_lookup(self->rooms, room) != NULL)
			lattice_lrg_open_room(self, room);
		else
			lattice_lrg_open_preview(self, room);
		break;
	}
	case HIT_PIN:
		if (n > 0)
		{
			/* to the message, then the next pin */
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(lattice_pinned_messages_get_items(pane->pinned),
			                                                            pane->pinned_index % n);
			g_autofree gchar *room = g_strdup(pane->room_id);

			pane->pinned_index = (pane->pinned_index + 1) % n;
			lattice_lrg_reveal_event(self, room, lattice_timeline_item_get_event_id(item));
		}
		break;
	case HIT_PINS:
		(void)lattice_commands_run(self->commands, "pinned-messages");
		break;
	case HIT_STOP_LIVE:
		if (!lattice_chat_controller_stop_live_location(pane->controller, &error))
			lattice_lrg_set_status(self, error->message);
		break;
	default:
	{
		g_autoptr(GPtrArray) live = running(pane);
		guint at = (guint)(hit->id - HIT_LIVE_MAP);

		if (at < live->len && lattice_live_location_get_location(g_ptr_array_index(live, at)) != NULL)
			open_map(self, lattice_live_location_get_location(g_ptr_array_index(live, at)));
		break;
	}
	}
	return TRUE;
}

static const LatticeLrgViewFuncs banner_funcs = { banner_measure, NULL, banner_paint, NULL, banner_step, banner_event };

static void
on_pinned_changed(
	LatticePinnedMessages *pinned,
	gpointer               user_data
){
	(void)pinned;
	lattice_lrg_shell_relayout(user_data);
}

/* Another room, or none: its pins. */
void
lattice_lrg_banner_room_changed(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	if (pane->pinned != NULL)
		g_signal_handlers_disconnect_by_func(pane->pinned, on_pinned_changed, self);
	g_clear_object(&pane->pinned);
	pane->pinned_index = 0;
	if (pane->room_id == NULL)
		return;
	pane->pinned = lattice_pinned_messages_new(self->app, pane->room_id);
	g_signal_connect(pane->pinned, "changed", G_CALLBACK(on_pinned_changed), self);
}

void
lattice_lrg_banner_build(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	pane->banner = lattice_lrg_view_new(self, &banner_funcs, NULL, NULL);
	pane->banner->pane = pane;
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->banner));
	g_object_unref(pane->banner);
}

/* ── the list of threads ──────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *room_id;
} ThreadList;

static void
thread_list_free(
	gpointer data
){
	ThreadList *list = data;

	g_object_unref(list->self);
	g_free(list->room_id);
	g_free(list);
}

static void
on_thread_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	ThreadList *list = user_data;

	(void)candidate;
	/* its own room, whichever opened meanwhile */
	if (value != NULL && *value != '\0' && list->self->app != NULL)
		lattice_lrg_open_thread(list->self, list->room_id, value);
}

/* Every thread of the room, the newest activity first, in the minibuffer. */
void
lattice_lrg_show_threads(
	LatticeLrgBackend *self
){
	GListModel *threads = self->pane->room_id != NULL ? lattice_app_get_threads(self->app, self->pane->room_id) : NULL;
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	ThreadList *list;
	guint i;

	if (self->pane->room_id == NULL)
		return;
	/* those the loaded history does not show come with the answer */
	lattice_app_refresh_threads(self->app, self->pane->room_id);
	for (i = 0; threads != NULL && i < g_list_model_get_n_items(threads); i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);
		g_autofree gchar *line = lattice_thread_describe(thread);
		g_autofree gchar *detail = NULL;
		const gchar *root = lattice_thread_get_root_preview(thread);
		guint unread = lattice_thread_get_unread_count(thread);

		detail = unread > 0 ? g_strdup_printf("%u new \xc2\xb7 %s", unread, line) : g_strdup(line);
		g_ptr_array_add(all, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, root != NULL && *root != '\0' ? root : "Thread",
		                                           detail, lattice_thread_get_root_id(thread)));
	}
	if (all->len == 0)
	{
		lattice_minibuffer_message(self->minibuffer, "No threads in this room (t on a message starts one)");
		return;
	}
	list = g_new0(ThreadList, 1);
	list->self = g_object_ref(self);
	list->room_id = g_strdup(self->pane->room_id);
	lattice_minibuffer_read(self->minibuffer, "Thread:", NULL, all, NULL, NULL, NULL, TRUE, on_thread_chosen, list,
	                        thread_list_free);
}
