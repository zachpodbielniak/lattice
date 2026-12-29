/* lattice-lrg-composer.c - writing a message
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The entry, a line above it saying what is replied to or edited, and the
 * completion list.  What Enter does, what a slash command means and
 * whether a send needs a question first are the chat controller's.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define MARGIN      (14.0f)
#define MODE_HEIGHT (30.0f)
#define SEND_SIZE   (40.0f)
#define TOOL        (34.0f)
#define CHIP_HEIGHT (30.0f)
#define NARROW_BAR  (420.0f)
#define MATCHES     (8)
#define MATCH_ROW   (30.0f)

/* What is written in a thread, with its controller */
#define THREAD_DRAFT "lattice-lrg-draft"
/* a room's text the drafts did not take (too long), while lattice runs */
#define KEPT_TEXT "lattice-lrg-kept-text"

enum
{
	HIT_CANCEL,
	HIT_SEND,
	HIT_LATEST,
	HIT_ATTACH,
	HIT_SCHEDULED,
	HIT_EMOJI,
	HIT_STICKER,
	HIT_RECORD,
	HIT_CHIP          /* and up: one for each file */
};

/* ── completion ───────────────────────────────────────────────────────── */

static guint
n_matches(
	LatticeLrgPane    *pane
){
	return pane->matches != NULL ? g_list_model_get_n_items(pane->matches) : 0;
}

static void
close_matches(
	LatticeLrgPane    *pane
){
	if (pane->matches == NULL)
		return;
	g_clear_object(&pane->matches);
	pane->match = 0;
	lrg_widget_queue_layout(LRG_WIDGET(pane->chat));
}

/* The caret as the library counts it: in characters. */
static gint
caret(
	LatticeLrgPane    *pane
){
	return (gint)g_utf8_strlen(lrg_text_area_get_text(pane->entry), (gssize)lrg_text_area_get_cursor(pane->entry));
}

static void
update_matches(
	LatticeLrgPane    *pane
){
	const gchar *text = lrg_text_area_get_text(pane->entry);
	GListModel *found = *text != '\0' && pane->controller != NULL
	                    ? lattice_chat_controller_complete(pane->controller, pane->completion, text, caret(pane), MATCHES)
	                    : NULL;

	close_matches(pane);
	if (found != NULL && g_list_model_get_n_items(found) > 0)
	{
		pane->matches = found;
		pane->match = 0;
		lrg_widget_queue_layout(LRG_WIDGET(pane->chat));
	}
	else
		g_clear_object(&found);
}

static void
take_match(
	LatticeLrgPane    *pane,
	guint              index
){
	g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(pane->matches, index);
	g_autofree gchar *text = NULL;
	gint cursor = 0;

	if (item == NULL)
		return;
	text = lattice_composer_completion_apply(lrg_text_area_get_text(pane->entry), caret(pane), item, &cursor);
	if (text != NULL)
	{
		const gchar *now;

		lrg_text_area_replace_range(pane->entry, 0, G_MAXSIZE, text);
		now = lrg_text_area_get_text(pane->entry);
		cursor = CLAMP(cursor, 0, (gint)g_utf8_strlen(now, -1));
		lrg_text_area_set_cursor(pane->entry, (gsize)(g_utf8_offset_to_pointer(now, cursor) - now));
	}
	close_matches(pane);
}

static gfloat
popup_measure(
	LatticeLrgView *view,
	gfloat          width
){
	LatticeLrgPane *pane = view->pane;
	guint n = n_matches(pane);

	(void)width;
	return n > 0 ? (gfloat)n * MATCH_ROW + 12.0f : 0.0f;
}

static void
popup_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgPane *pane = view->pane;
	LatticeLrgBackend *self = view->lattice;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	GrlColor bg = lattice_lrg_color(self->palette.panel, 0.97);
	GrlColor line = lattice_lrg_color(self->palette.highlight, 0.35);
	guint i;

	lrg_paint_list_rect_ex(list, x, y, width, height, NULL, &bg, NULL, 1.0f, &line);
	for (i = 0; i < n_matches(pane); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(pane->matches, i);
		gfloat top = y + 6.0f + (gfloat)i * MATCH_ROW;
		gboolean over = lattice_lrg_view_hit(view, x + 6.0f, top, width - 12.0f, MATCH_ROW, (gint)i, NULL);
		gfloat w;

		lattice_lrg_paint_selection(self, list, x + 6.0f, top, width - 12.0f, MATCH_ROW,
		                            (gint)i == pane->match ? 1.0 : over ? 0.5 : 0.0);
		w = lattice_lrg_paint_label(self, list, lattice_completion_item_get_label(item), x + 18.0f, top + 7.0f, width * 0.55f,
		                            13.5f, LRG_FACE_BOLD, &fg);
		lattice_lrg_paint_label(self, list, lattice_completion_item_get_detail(item), x + 28.0f + w, top + 8.0f,
		                        width - w - 48.0f, 12.0f, LRG_FACE_REGULAR, &dim);
	}
}

static gboolean
popup_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgPane *pane = view->pane;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit != NULL)
		take_match(pane, (guint)hit->id);
	return lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN || hit != NULL;
}

static const LatticeLrgViewFuncs popup_funcs = { popup_measure, NULL, popup_paint, NULL, NULL, popup_event };

/* ── the bar ──────────────────────────────────────────────────────────── */

/* "Replying to Alice", "Editing", or NULL. */
static gchar *
mode_text(
	LatticeLrgPane    *pane
){
	return pane->controller != NULL ? lattice_chat_controller_describe_mode(pane->controller) : NULL;
}

/* What stands to the right of the entry: the tools, unless the window is
 * too narrow for them, and the way to send. */
static gfloat
beside_entry(
	gfloat width
){
	return SEND_SIZE + 10.0f + (width < NARROW_BAR ? TOOL : TOOL * 4.0f);
}

static gfloat
bar_measure(
	LatticeLrgView *view,
	gfloat          width
){
	LatticeLrgPane *pane = view->pane;
	g_autofree gchar *mode = mode_text(pane);
	gfloat h = 0.0f;

	if (pane->entry == NULL)
		return 0.0f;
	lrg_widget_set_width(LRG_WIDGET(pane->entry), MAX(60.0f, width - MARGIN * 2.0f - beside_entry(width)));
	lrg_widget_get_preferred_size(LRG_WIDGET(pane->entry), NULL, &h);
	if (lattice_lrg_voice_is_recording(pane))
		h = SEND_SIZE;
	return MAX(h, SEND_SIZE) + MARGIN * 1.5f + (mode != NULL ? MODE_HEIGHT : 0.0f) +
	       (lattice_lrg_attach_count(pane) > 0 ? CHIP_HEIGHT + 6.0f : 0.0f);
}

static void
bar_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgPane *pane = view->pane;
	gfloat h = 0.0f;

	if (pane->entry == NULL)
		return;
	lrg_widget_get_preferred_size(LRG_WIDGET(pane->entry), NULL, &h);
	h = MAX(h, SEND_SIZE);
	/* a recording takes the entry's place */
	lrg_widget_set_visible(LRG_WIDGET(pane->entry), !lattice_lrg_voice_is_recording(pane));
	lrg_widget_allocate(LRG_WIDGET(pane->entry), MARGIN, height - h - MARGIN,
	                    MAX(60.0f, width - MARGIN * 2.0f - beside_entry(width)), h);
}

/* The files that wait, each with a way to leave it out. */
static void
paint_chips(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	guint n = lattice_lrg_attach_count(view->pane);
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor bg = lattice_lrg_color(self->palette.accent, 0.22);
	GrlColor line = lattice_lrg_color(self->palette.highlight, 0.45);
	gfloat at = x;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autofree gchar *text = lattice_lrg_attach_describe(view->pane, i);
		gfloat w = MIN(220.0f, lattice_lrg_label_width(self, text, 12.5f, LRG_FACE_REGULAR)) + 56.0f;

		/* no room for the rest: how many there are */
		if (at + w > x + width && i > 0)
		{
			g_autofree gchar *more = g_strdup_printf("+%u", n - i);

			lattice_lrg_paint_label(self, list, more, at + 4.0f, y + 7.0f, 0.0f, 12.5f, LRG_FACE_BOLD, &fg);
			break;
		}
		w = MIN(w, width);
		lrg_paint_list_rect_ex(list, at, y, w, CHIP_HEIGHT, NULL, &bg, NULL, 1.0f, &line);
		lrg_paint_list_icon(list, LRG_ICON_FILE, at + 9.0f, y + 8.0f, 14.0f, 1.6f, &fg);
		lattice_lrg_paint_label(self, list, text, at + 29.0f, y + 7.0f, w - 56.0f, 12.5f, LRG_FACE_REGULAR, &fg);
		lattice_lrg_paint_button(view, list, LRG_ICON_CROSS, NULL, at + w - 26.0f, y + 3.0f, 24.0f, 24.0f, FALSE,
		                         HIT_CHIP + (gint)i);
		at += w + 6.0f;
	}
}

static void
bar_paint(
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
	g_autofree gchar *mode = mode_text(pane);
	GListModel *waiting = lattice_app_get_scheduled_messages(self->app);
	guint scheduled = waiting != NULL ? g_list_model_get_n_items(waiting) : 0;

	if (mode != NULL)
	{
		GrlColor c = lattice_lrg_color(p->highlight, 1.0);

		lrg_paint_list_rect(list, x + MARGIN, y + 6.0f, 3.0f, 18.0f, 1.5f, &c);
		lattice_lrg_paint_label(self, list, mode, x + MARGIN + 12.0f, y + 7.0f, width - 90.0f, 12.5f, LRG_FACE_REGULAR, &c);
		lattice_lrg_paint_button(view, list, LRG_ICON_CLOSE, NULL, x + width - MARGIN - 26.0f, y + 2.0f, 26.0f, 26.0f, FALSE,
		                         HIT_CANCEL);
	}
	paint_chips(view, list, x + MARGIN, y + (mode != NULL ? MODE_HEIGHT : 0.0f) + 4.0f, width - MARGIN * 2.0f);
	if (lattice_lrg_voice_is_recording(pane))
		lattice_lrg_voice_paint_bar(view, list, x + MARGIN, y + height - MARGIN - SEND_SIZE, width - MARGIN * 2.0f, SEND_SIZE);
	else
	{
		gfloat top = y + height - MARGIN - (SEND_SIZE + TOOL) * 0.5f;
		gfloat at = x + width - MARGIN - SEND_SIZE - 5.0f - TOOL;

		if (width >= NARROW_BAR)
		{
			lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_MICROPHONE, at, top, TOOL, HIT_RECORD);
			lattice_lrg_view_tip(view, "Record a voice message");
			at -= TOOL;
			lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_STICKER, at, top, TOOL, HIT_STICKER);
			lattice_lrg_view_tip(view, "Stickers");
			at -= TOOL;
			lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_SMILE, at, top, TOOL, HIT_EMOJI);
			lattice_lrg_view_tip(view, "Emoji");
			at -= TOOL;
		}
		lattice_lrg_paint_button(view, list, LRG_ICON_PLUS, NULL, at, top, TOOL, TOOL, FALSE, HIT_ATTACH);
		lattice_lrg_view_tip(view, "Add files, a poll, a place, a game");
		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_RIGHT, NULL, x + width - MARGIN - SEND_SIZE,
		                         y + height - MARGIN - SEND_SIZE, SEND_SIZE, SEND_SIZE,
		                         lrg_text_area_get_text(pane->entry)[0] != '\0' || lattice_lrg_attach_count(pane) > 0,
		                         HIT_SEND);
		lattice_lrg_view_tip(view, "Send; a right click sends it later");
	}
	/* what waits for its time, the account's */
	if (scheduled > 0)
	{
		g_autofree gchar *text = g_strdup_printf("Scheduled (%u)", scheduled);
		gfloat w = lattice_lrg_label_width(self, text, 13.0f, LRG_FACE_BOLD) + 24.0f;

		/* over the way down, where both have no place beside each other */
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, text, x + width - MARGIN - w, y - (width < 460.0f ? 72.0f : 38.0f), w, 30.0f,
		                         FALSE, HIT_SCHEDULED);
		lattice_lrg_view_tip(view, "Messages to be sent later");
	}

	/* scrolled up: the way back down */
	if (pane->timeline != NULL && !lrg_flow_list_get_at_end(pane->timeline_list))
	{
		g_autofree gchar *text = pane->unseen > 0 ? g_strdup_printf("%u new", pane->unseen) : g_strdup("Latest");
		gfloat w = lattice_lrg_label_width(self, text, 13.0f, LRG_FACE_BOLD) + 46.0f;

		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_DOWN, text, x + (width - w) * 0.5f, y - 38.0f, w, 30.0f, TRUE,
		                         HIT_LATEST);
	}
}

/* Kept with a conversation's controller: what was being written when an edit
 * began, and the edit itself while its room is not open */
#define BEFORE_EDIT "lattice-lrg-before-edit"
#define EDIT_TEXT   "lattice-lrg-edit-text"

/* The edit is over: what was being written before it is back. */
static void
end_edit(
	LatticeLrgPane *pane
){
	g_autofree gchar *before = g_object_steal_data(G_OBJECT(pane->controller), BEFORE_EDIT);

	g_object_set_data(G_OBJECT(pane->controller), EDIT_TEXT, NULL);
	pane->loading_draft = TRUE;
	lrg_text_area_set_text(pane->entry, before != NULL ? before : "");
	pane->loading_draft = FALSE;
}

/* Leaves a reply or an edit; the text of a message being edited goes too,
 * or the next Enter would send it again. */
void
lattice_lrg_composer_leave_mode(
	LatticeLrgPane    *pane
){
	gboolean editing = lattice_chat_controller_get_editing(pane->controller) != NULL;

	lattice_chat_controller_cancel(pane->controller);
	if (editing)
		end_edit(pane);
	lattice_lrg_composer_mode_changed(pane);
}

/*
 * lattice_lrg_composer_begin_edit:
 *
 * The controller edits a message: @text takes the place of what was being
 * written, which comes back when the edit is sent or left.
 */
void
lattice_lrg_composer_begin_edit(
	LatticeLrgPane *pane,
	const gchar    *text
){
	GObject *c = G_OBJECT(pane->controller);

	/* from one edit to the next: what is there is not a draft */
	if (g_object_get_data(c, BEFORE_EDIT) == NULL)
		g_object_set_data_full(c, BEFORE_EDIT, g_strdup(lrg_text_area_get_text(pane->entry)), g_free);
	lrg_text_area_replace_range(pane->entry, 0, G_MAXSIZE, text);
	lrg_canvas_set_focused_widget(pane->self->canvas, LRG_WIDGET(pane->entry));
	lattice_lrg_composer_mode_changed(pane);
}

static gboolean
bar_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgPane *pane = view->pane;
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit;

	/* a right click on Send: later */
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN && lrg_ui_event_get_button(event) == 1)
	{
		hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
		if (hit != NULL && hit->id == HIT_SEND)
		{
			lattice_lrg_open_send_later(self);
			return TRUE;
		}
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_CANCEL:
		lattice_lrg_composer_leave_mode(pane);
		break;
	case HIT_SEND:
		lattice_lrg_composer_send(pane);
		break;
	case HIT_LATEST:
		lrg_flow_list_scroll_to_end(pane->timeline_list, TRUE);
		break;
	case HIT_SCHEDULED:
		(void)lattice_commands_run(self->commands, "scheduled-messages");
		break;
	case HIT_ATTACH:
		lattice_lrg_open_add(self);
		break;
	case HIT_EMOJI:
		lattice_lrg_open_picker(self, LATTICE_LRG_PICK_EMOJI, NULL);
		break;
	case HIT_STICKER:
		lattice_lrg_open_picker(self, LATTICE_LRG_PICK_STICKER, NULL);
		break;
	case HIT_RECORD:
		lattice_lrg_voice_record(self, NULL);
		break;
	default:
		if (!lattice_lrg_voice_bar_clicked(self, hit->id) && hit->id >= HIT_CHIP)
			lattice_lrg_attach_remove(pane, (guint)(hit->id - HIT_CHIP));
		break;
	}
	return TRUE;
}

static const LatticeLrgViewFuncs bar_funcs = { bar_measure, bar_layout, bar_paint, NULL, NULL, bar_event };

/* ── sending ──────────────────────────────────────────────────────────── */

/* The answer to "send although not everybody is verified?" */
static void
on_unverified_answer(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autoptr(LatticeChatController) asked = g_steal_pointer(&self->unverified_for);
	g_autoptr(LatticeSticker) sticker = g_steal_pointer(&self->unverified_sticker);
	g_autofree gchar *sessions = g_steal_pointer(&self->unverified_key);
	LatticeLrgPane *pane = lattice_lrg_pane_with(self, asked);

	(void)user_data;
	if (!yes || asked == NULL)
		return;
	/* another room may have opened under the question, with its own text */
	if (pane == NULL)
	{
		lattice_lrg_set_status(self, "Not sent: another conversation is open now");
		return;
	}
	/* with somebody else there by now, sending asks anew */
	(void)lattice_chat_controller_accept_unverified_seen(pane->controller, sessions);
	/* what was asked about, not what happens to be written */
	if (sticker != NULL)
		lattice_lrg_send_sticker(pane, sticker);
	else
		lattice_lrg_composer_send(pane);
}

/* Asks whether to send although not everybody is verified. */
void
lattice_lrg_composer_ask_unverified(
	LatticeLrgPane    *pane,
	const gchar       *why
){
	LatticeLrgBackend *self = pane->self;
	g_clear_object(&self->unverified_sticker);
	g_set_object(&self->unverified_for, pane->controller);
	g_free(self->unverified_key);
	self->unverified_key = g_strdup(lattice_chat_controller_get_unverified_key(pane->controller));
	lattice_lrg_ask(self, "Send to unverified devices?", why, "Send anyway", on_unverified_answer, NULL);
}

/* Sends a sticker at once; what is written stays. */
void
lattice_lrg_send_sticker(
	LatticeLrgPane    *pane,
	LatticeSticker    *sticker
){
	LatticeLrgBackend *self = pane->self;
	g_autoptr(GError) error = NULL;

	if (pane->controller == NULL || lattice_lrg_is_locked(self))
		return;
	if (lattice_chat_controller_send_sticker(pane->controller, sticker, &error))
		lrg_flow_list_scroll_to_end(pane->timeline_list, TRUE);
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		lattice_lrg_composer_ask_unverified(pane, error->message);
		g_set_object(&self->unverified_sticker, sticker);
	}
	else
		lattice_lrg_set_status(self, error->message);
}

/* The text went: the entry and the room's draft are empty. */
static void
empty_entry(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	pane->loading_draft = TRUE;
	lrg_text_area_set_text(pane->entry, "");
	pane->loading_draft = FALSE;
	/* a thread keeps no draft: the one stored is the room's */
	if (pane->thread_root == NULL)
		(void)lattice_chat_controller_keep_draft(pane->controller, lattice_app_get_drafts(self->app), NULL, NULL);
	g_object_set_data(G_OBJECT(pane->controller), KEPT_TEXT, NULL);
	lattice_app_set_typing(self->app, pane->room_id, FALSE);
}

/* To the end of the conversation, with sparks from the send button. */
static void
celebrate(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	LrgWidget *w = LRG_WIDGET(pane->bar);

	lrg_flow_list_scroll_to_end(pane->timeline_list, TRUE);
	lattice_lrg_burst(self, LRG_BURST_SEND, lrg_widget_get_world_x(w) + lrg_widget_get_width(w) - MARGIN - SEND_SIZE * 0.5f,
	                  lrg_widget_get_world_y(w) + lrg_widget_get_height(w) - MARGIN - SEND_SIZE * 0.5f);
}

/* A file went, with what was written as its caption. */
void
lattice_lrg_composer_sent(
	LatticeLrgPane    *pane
){
	close_matches(pane);
	empty_entry(pane);
	celebrate(pane);
}

/*
 * lattice_lrg_composer_send:
 *
 * Hands the text to the controller.  It stays in the entry unless it was
 * taken, so nothing typed is lost to an error or a question.
 */
void
lattice_lrg_composer_send(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	g_autofree gchar *text = NULL;

	/* never from under a page: what is typed there is not for the room */
	if (pane->controller == NULL || lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self))
		return;
	if (lattice_lrg_voice_send(pane))
		return;
	text = g_strdup(lrg_text_area_get_text(pane->entry));
	/* files first; with one the text is its caption */
	if (!lattice_lrg_attach_send(pane, text))
		lattice_lrg_composer_send_text(pane);
}

/* The text alone, whatever files wait. */
void
lattice_lrg_composer_send_text(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *room = NULL;
	g_autoptr(GError) error = NULL;
	gboolean editing;

	if (pane->controller == NULL || lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self))
		return;
	text = g_strdup(lrg_text_area_get_text(pane->entry));
	if (*text == '\0')
		return;
	close_matches(pane);
	editing = lattice_chat_controller_get_editing(pane->controller) != NULL;
	room = g_strdup(pane->room_id);
	if (!lattice_chat_controller_send_text(pane->controller, text, &feedback, &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_lrg_composer_ask_unverified(pane, error->message);
		else
			lattice_lrg_set_status(self, error->message);
		return;
	}
	if (feedback != NULL && *feedback != '\0')
		lattice_lrg_set_status(self, feedback);

	/* a command may have opened another room, with a draft of its own */
	if (g_strcmp0(room, pane->room_id) != 0)
		return;
	if (editing)
		end_edit(pane);
	else
		empty_entry(pane);
	if (text[0] != '/')
		celebrate(pane);
	lattice_lrg_composer_mode_changed(pane);
}

static void
on_submit(
	LrgTextArea *entry,
	gpointer     user_data
){
	(void)entry;
	lattice_lrg_composer_send(user_data);
}

static void
on_changed(
	LrgTextArea *entry,
	gpointer     user_data
){
	LatticeLrgPane *pane = user_data;
	LatticeLrgBackend *self = pane->self;
	const gchar *text = lrg_text_area_get_text(entry);

	if (pane->loading_draft || pane->room_id == NULL)
		return;
	/* a command is not something being written to the room */
	lattice_app_set_typing(self->app, pane->room_id, *text != '\0' && *text != '/');
	update_matches(pane);
	lattice_lrg_spell_mark(pane);
	lattice_lrg_wake(self);
}

/* The completions are for the word at the cursor, wherever it is now. */
static void
on_cursor_moved(
	LrgTextArea *entry,
	gpointer     user_data
){
	LatticeLrgPane *pane = user_data;

	(void)entry;
	if (!pane->loading_draft && pane->room_id != NULL && n_matches(pane) > 0)
		update_matches(pane);
}

/* The drafts were read after a room was open: its is shown, unless
 * something is being written there already. */
void
lattice_lrg_composer_drafts_loaded(
	LatticeLrgPane *pane
){
	const gchar *draft;

	if (pane->room_id == NULL || pane->controller == NULL || pane->thread_root != NULL || pane->entry == NULL || lrg_text_area_get_text(pane->entry)[0] != '\0')
		return;
	draft = lattice_chat_controller_get_draft(pane->controller, lattice_app_get_drafts(pane->self->app));
	pane->loading_draft = TRUE;
	lrg_text_area_set_text(pane->entry, draft != NULL ? draft : "");
	pane->loading_draft = FALSE;
}

/*
 * lattice_lrg_composer_key:
 *
 * Keys the entry leaves to its surroundings: choosing a completion, and
 * Escape.  Returns whether the key was used.
 */
gboolean
lattice_lrg_composer_key(
	LatticeLrgPane    *pane,
	const gchar       *key
){
	LatticeLrgBackend *self = pane->self;
	gint n = (gint)n_matches(pane);

	if (pane->controller != NULL && lattice_lrg_voice_key(self, key))
		return TRUE;
	if (lrg_canvas_get_focused_widget(self->canvas) != LRG_WIDGET(pane->entry) || pane->controller == NULL)
		return FALSE;
	/* files or a picture; text is the entry's to paste */
	if ((strcmp(key, "C-v") == 0 || strcmp(key, "S-Insert") == 0) && lattice_lrg_attach_paste(self))
		return TRUE;
	if (n > 0)
	{
		if (strcmp(key, "Up") == 0 || strcmp(key, "C-p") == 0)
			pane->match = (pane->match + n - 1) % n;
		else if (strcmp(key, "Down") == 0 || strcmp(key, "C-n") == 0)
			pane->match = (pane->match + 1) % n;
		else if (strcmp(key, "TAB") == 0 || strcmp(key, "RET") == 0)
			take_match(pane, (guint)pane->match);
		else if (strcmp(key, "ESC") == 0)
			close_matches(pane);
		else
			return FALSE;
		return TRUE;
	}
	if (strcmp(key, "ESC") == 0)
	{
		g_autofree gchar *mode = mode_text(pane);

		if (mode == NULL)
			return FALSE;
		lattice_lrg_composer_leave_mode(pane);
		return TRUE;
	}
	/* Up in an empty entry: the last message, to correct it */
	if (strcmp(key, "Up") == 0 && lrg_text_area_get_text(pane->entry)[0] == '\0')
	{
		g_autofree gchar *text = NULL;

		if (!lattice_chat_controller_start_edit_last(pane->controller, &text))
			return FALSE;
		lattice_lrg_composer_begin_edit(pane, text != NULL ? text : "");
		return TRUE;
	}
	return FALSE;
}

/* ── drafts and rooms ─────────────────────────────────────────────────── */

/* Keeps what is written for the room being left. */
void
lattice_lrg_composer_save_draft(
	LatticeLrgPane *pane
){
	const gchar *text;

	if (pane->room_id == NULL || pane->controller == NULL)
		return;
	text = lrg_text_area_get_text(pane->entry);
	if (lattice_chat_controller_get_editing(pane->controller) != NULL)
	{
		/* the edit waits with its room; the draft is what was there before */
		g_object_set_data_full(G_OBJECT(pane->controller), EDIT_TEXT, g_strdup(text), g_free);
		text = g_object_get_data(G_OBJECT(pane->controller), BEFORE_EDIT);
	}
	/* the drafts are still being read: nothing here is not an empty one */
	if ((text == NULL || *text == '\0') && !lattice_draft_store_get_loaded(lattice_app_get_drafts(pane->self->app)))
		return;
	lattice_lrg_composer_keep_draft(pane->self, pane->controller, text != NULL ? text : "");
}

/*
 * lattice_lrg_composer_keep_draft:
 *
 * @text is what is written in @controller's conversation: a room's goes to
 * the drafts on disk, a thread's stays with its controller while lattice
 * runs, as the drafts are kept by room.
 */
void
lattice_lrg_composer_keep_draft(
	LatticeLrgBackend     *self,
	LatticeChatController *controller,
	const gchar           *text
){
	g_autoptr(GError) error = NULL;

	if (lattice_chat_controller_get_thread_root(controller) != NULL)
	{
		g_object_set_data_full(G_OBJECT(controller), THREAD_DRAFT, *text != '\0' ? g_strdup(text) : NULL, g_free);
		return;
	}
	/* one the store refuses stays with its room for this run, and is said */
	if (!lattice_chat_controller_keep_draft(controller, lattice_app_get_drafts(self->app), text, &error))
	{
		g_autofree gchar *said = g_strdup_printf("%s: the text stays in its room until lattice quits", error->message);

		g_object_set_data_full(G_OBJECT(controller), KEPT_TEXT, g_strdup(text), g_free);
		lattice_lrg_set_status(self, said);
		return;
	}
	g_object_set_data(G_OBJECT(controller), KEPT_TEXT, NULL);
	lattice_draft_store_save_in_background(lattice_app_get_drafts(self->app));
}

/* As lattice_lrg_composer_keep_draft(), for what an editor gives back after
 * its room was closed: of a message being edited it is the edit. */
void
lattice_lrg_composer_keep_written(
	LatticeLrgBackend     *self,
	LatticeChatController *controller,
	const gchar           *text
){
	if (lattice_chat_controller_get_editing(controller) != NULL)
		g_object_set_data_full(G_OBJECT(controller), EDIT_TEXT, g_strdup(text), g_free);
	else
		lattice_lrg_composer_keep_draft(self, controller, text);
}

/* The reply or edit started or ended. */
void
lattice_lrg_composer_mode_changed(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	lrg_widget_queue_layout(LRG_WIDGET(pane->bar));
	lrg_widget_queue_layout(LRG_WIDGET(pane->chat));
	lattice_lrg_wake(self);
}

/* Another room is open: its draft, its members, its name in the hint. */
void
lattice_lrg_composer_room_changed(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	const gchar *draft = NULL;

	close_matches(pane);
	/* an editor may have the text of the conversation before */
	lrg_text_area_set_editable(pane->entry, TRUE);
	pane->loading_draft = TRUE;
	if (pane->controller != NULL)
	{
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, pane->room_id);
		g_autofree gchar *hint = g_strdup_printf(pane->thread_root != NULL ? "Reply in this thread" : "Message %s",
		                                         room != NULL ? lattice_room_list_item_get_name(room) : "");

		lrg_text_area_set_placeholder(pane->entry, hint);
		lrg_text_area_set_submit_on_enter(pane->entry, lattice_config_get_boolean(self->config, "composer.send_on_enter"));
		if (g_object_get_data(G_OBJECT(pane->controller), KEPT_TEXT) != NULL)
			draft = g_object_get_data(G_OBJECT(pane->controller), KEPT_TEXT);
		else if (pane->thread_root == NULL)
			draft = lattice_chat_controller_get_draft(pane->controller, lattice_app_get_drafts(self->app));
		else
			draft = g_object_get_data(G_OBJECT(pane->controller), THREAD_DRAFT);
		lattice_chat_controller_update_completion(pane->controller, pane->completion);
		lattice_composer_completion_set_members(pane->completion, lattice_app_get_members(self->app, pane->room_id));
		lattice_composer_completion_set_rooms(pane->completion, G_LIST_MODEL(self->rooms));
		lattice_composer_completion_set_emoji_enabled(pane->completion,
		                                              lattice_config_get_boolean(self->config, "composer.emoji_completion"));
	}
	/* an edit that was left for another room goes on */
	if (pane->controller != NULL && lattice_chat_controller_get_editing(pane->controller) != NULL &&
	    g_object_get_data(G_OBJECT(pane->controller), EDIT_TEXT) != NULL)
	{
		g_object_set_data_full(G_OBJECT(pane->controller), BEFORE_EDIT, g_strdup(draft != NULL ? draft : ""), g_free);
		draft = g_object_get_data(G_OBJECT(pane->controller), EDIT_TEXT);
	}
	lrg_text_area_set_text(pane->entry, draft != NULL ? draft : "");
	pane->loading_draft = FALSE;
	lattice_lrg_composer_mode_changed(pane);
}

/* The composer's own settings, as they are now. */
void
lattice_lrg_composer_settings(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	lrg_text_area_set_submit_on_enter(pane->entry, lattice_config_get_boolean(self->config, "composer.send_on_enter"));
	lattice_composer_completion_set_emoji_enabled(pane->completion,
	                                              lattice_config_get_boolean(self->config, "composer.emoji_completion"));
	lattice_lrg_spell_mark(pane);
}

/* The entry in the font, and the size, of messages. */
void
lattice_lrg_composer_look(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LrgTextLayout *layout;

	if (pane->entry == NULL)
		return;
	layout = lrg_text_area_get_layout(pane->entry);
	lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL, self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(layout, self->text_size);
	lattice_lrg_spell_mark(pane);
}

void
lattice_lrg_composer_build(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	pane->completion = lattice_composer_completion_new();
	pane->bar = lattice_lrg_view_new(self, &bar_funcs, NULL, NULL);
	pane->bar->pane = pane;
	lrg_container_set_overflow_hit_test(LRG_CONTAINER(pane->bar), TRUE);
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->bar));
	g_object_unref(pane->bar);

	pane->entry = lrg_text_area_new();
	lattice_lrg_composer_look(pane);
	lrg_text_area_set_max_height(pane->entry, 220.0f);
	g_signal_connect(pane->entry, "submit", G_CALLBACK(on_submit), pane);
	g_signal_connect(pane->entry, "changed", G_CALLBACK(on_changed), pane);
	g_signal_connect(pane->entry, "cursor-moved", G_CALLBACK(on_cursor_moved), pane);
	lrg_container_add_child(LRG_CONTAINER(pane->bar), LRG_WIDGET(pane->entry));
	g_object_unref(pane->entry);

	pane->popup = lattice_lrg_view_new(self, &popup_funcs, NULL, NULL);
	pane->popup->pane = pane;
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->popup));
	g_object_unref(pane->popup);
}
