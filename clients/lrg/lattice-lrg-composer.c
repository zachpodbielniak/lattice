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
#define MATCHES     (8)
#define MATCH_ROW   (30.0f)

enum
{
	HIT_CANCEL,
	HIT_SEND,
	HIT_LATEST
};

/* ── completion ───────────────────────────────────────────────────────── */

static guint
n_matches(
	LatticeLrgBackend *self
){
	return self->matches != NULL ? g_list_model_get_n_items(self->matches) : 0;
}

static void
close_matches(
	LatticeLrgBackend *self
){
	if (self->matches == NULL)
		return;
	g_clear_object(&self->matches);
	self->match = 0;
	lrg_widget_queue_layout(LRG_WIDGET(self->chat));
}

/* The caret as the library counts it: in characters. */
static gint
caret(
	LatticeLrgBackend *self
){
	return (gint)g_utf8_strlen(lrg_text_area_get_text(self->entry), (gssize)lrg_text_area_get_cursor(self->entry));
}

static void
update_matches(
	LatticeLrgBackend *self
){
	const gchar *text = lrg_text_area_get_text(self->entry);
	GListModel *found = *text != '\0' ? lattice_composer_completion_complete(self->completion, text, caret(self), MATCHES)
	                    : NULL;

	close_matches(self);
	if (found != NULL && g_list_model_get_n_items(found) > 0)
	{
		self->matches = found;
		self->match = 0;
		lrg_widget_queue_layout(LRG_WIDGET(self->chat));
	}
	else
		g_clear_object(&found);
}

static void
take_match(
	LatticeLrgBackend *self,
	guint              index
){
	g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(self->matches, index);
	g_autofree gchar *text = NULL;
	gint cursor = 0;

	if (item == NULL)
		return;
	text = lattice_composer_completion_apply(lrg_text_area_get_text(self->entry), caret(self), item, &cursor);
	if (text != NULL)
	{
		const gchar *now;

		lrg_text_area_replace_range(self->entry, 0, G_MAXSIZE, text);
		now = lrg_text_area_get_text(self->entry);
		cursor = CLAMP(cursor, 0, (gint)g_utf8_strlen(now, -1));
		lrg_text_area_set_cursor(self->entry, (gsize)(g_utf8_offset_to_pointer(now, cursor) - now));
	}
	close_matches(self);
}

static gfloat
popup_measure(
	LatticeLrgView *view,
	gfloat          width
){
	guint n = n_matches(view->lattice);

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
	LatticeLrgBackend *self = view->lattice;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	GrlColor bg = lattice_lrg_color(self->palette.panel, 0.97);
	GrlColor line = lattice_lrg_color(self->palette.highlight, 0.35);
	guint i;

	lrg_paint_list_rect_ex(list, x, y, width, height, NULL, &bg, NULL, 1.0f, &line);
	for (i = 0; i < n_matches(self); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(self->matches, i);
		gfloat top = y + 6.0f + (gfloat)i * MATCH_ROW;
		gboolean over = lattice_lrg_view_hit(view, x + 6.0f, top, width - 12.0f, MATCH_ROW, (gint)i, NULL);
		gfloat w;

		lattice_lrg_paint_selection(self, list, x + 6.0f, top, width - 12.0f, MATCH_ROW,
		                            (gint)i == self->match ? 1.0 : over ? 0.5 : 0.0);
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
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit != NULL)
		take_match(view->lattice, (guint)hit->id);
	return lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN || hit != NULL;
}

static const LatticeLrgViewFuncs popup_funcs = { popup_measure, NULL, popup_paint, NULL, NULL, popup_event };

/* ── the bar ──────────────────────────────────────────────────────────── */

/* "Replying to Alice", "Editing", or NULL. */
static gchar *
mode_text(
	LatticeLrgBackend *self
){
	return self->controller != NULL ? lattice_chat_controller_describe_mode(self->controller) : NULL;
}

static gfloat
bar_measure(
	LatticeLrgView *view,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	g_autofree gchar *mode = mode_text(self);
	gfloat h = 0.0f;

	if (self->entry == NULL)
		return 0.0f;
	lrg_widget_set_width(LRG_WIDGET(self->entry), MAX(60.0f, width - MARGIN * 2.0f - SEND_SIZE - 10.0f));
	lrg_widget_get_preferred_size(LRG_WIDGET(self->entry), NULL, &h);
	return MAX(h, SEND_SIZE) + MARGIN * 1.5f + (mode != NULL ? MODE_HEIGHT : 0.0f);
}

static void
bar_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	gfloat h = 0.0f;

	if (self->entry == NULL)
		return;
	lrg_widget_get_preferred_size(LRG_WIDGET(self->entry), NULL, &h);
	h = MAX(h, SEND_SIZE);
	lrg_widget_allocate(LRG_WIDGET(self->entry), MARGIN, height - h - MARGIN,
	                    MAX(60.0f, width - MARGIN * 2.0f - SEND_SIZE - 10.0f), h);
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
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	g_autofree gchar *mode = mode_text(self);

	if (mode != NULL)
	{
		GrlColor c = lattice_lrg_color(p->highlight, 1.0);

		lrg_paint_list_rect(list, x + MARGIN, y + 6.0f, 3.0f, 18.0f, 1.5f, &c);
		lattice_lrg_paint_label(self, list, mode, x + MARGIN + 12.0f, y + 7.0f, width - 90.0f, 12.5f, LRG_FACE_REGULAR, &c);
		lattice_lrg_paint_button(view, list, LRG_ICON_CLOSE, NULL, x + width - MARGIN - 26.0f, y + 2.0f, 26.0f, 26.0f, FALSE,
		                         HIT_CANCEL);
	}
	lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_RIGHT, NULL, x + width - MARGIN - SEND_SIZE,
	                         y + height - MARGIN - SEND_SIZE, SEND_SIZE, SEND_SIZE,
	                         lrg_text_area_get_text(self->entry)[0] != '\0', HIT_SEND);

	/* scrolled up: the way back down */
	if (self->timeline != NULL && !lrg_flow_list_get_at_end(self->timeline_list))
	{
		g_autofree gchar *text = self->unseen > 0 ? g_strdup_printf("%u new", self->unseen) : g_strdup("Latest");
		gfloat w = lattice_lrg_label_width(self, text, 13.0f, LRG_FACE_BOLD) + 46.0f;

		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_DOWN, text, x + (width - w) * 0.5f, y - 38.0f, w, 30.0f, TRUE,
		                         HIT_LATEST);
	}
}

/* Leaves a reply or an edit; the text of a message being edited goes too,
 * or the next Enter would send it again. */
static void
cancel_mode(
	LatticeLrgBackend *self
){
	gboolean editing = lattice_chat_controller_get_editing(self->controller) != NULL;

	lattice_chat_controller_cancel(self->controller);
	if (editing)
		lrg_text_area_set_text(self->entry, "");
	lattice_lrg_composer_mode_changed(self);
}

static gboolean
bar_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_CANCEL:
		cancel_mode(self);
		break;
	case HIT_SEND:
		lattice_lrg_composer_send(self);
		break;
	case HIT_LATEST:
		lrg_flow_list_scroll_to_end(self->timeline_list, TRUE);
		break;
	default:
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

	(void)user_data;
	if (!yes || asked == NULL)
		return;
	/* another room may have opened under the question, with its own text */
	if (asked != self->controller)
	{
		lattice_lrg_set_status(self, "Not sent: another conversation is open now");
		return;
	}
	lattice_chat_controller_accept_unverified(self->controller);
	lattice_lrg_composer_send(self);
}

/*
 * lattice_lrg_composer_send:
 *
 * Hands the text to the controller.  It stays in the entry unless it was
 * taken, so nothing typed is lost to an error or a question.
 */
void
lattice_lrg_composer_send(
	LatticeLrgBackend *self
){
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *room = NULL;
	g_autoptr(GError) error = NULL;

	if (self->controller == NULL || lattice_lrg_is_locked(self))
		return;
	text = g_strdup(lrg_text_area_get_text(self->entry));
	if (*text == '\0')
		return;
	close_matches(self);
	room = g_strdup(self->room_id);
	if (!lattice_chat_controller_send_text(self->controller, text, &feedback, &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			g_set_object(&self->unverified_for, self->controller);
			lattice_lrg_ask(self, "Send to unverified devices?", error->message, "Send anyway", on_unverified_answer, NULL);
		}
		else
			lattice_lrg_set_status(self, error->message);
		return;
	}
	if (feedback != NULL && *feedback != '\0')
		lattice_lrg_set_status(self, feedback);

	/* a command may have opened another room, with a draft of its own */
	if (g_strcmp0(room, self->room_id) != 0)
		return;
	self->loading_draft = TRUE;
	lrg_text_area_set_text(self->entry, "");
	self->loading_draft = FALSE;
	/* a thread keeps no draft: the one stored is the room's */
	if (self->thread_root == NULL)
		(void)lattice_draft_store_set(lattice_app_get_drafts(self->app), self->room_id, NULL, NULL);
	lattice_app_set_typing(self->app, self->room_id, FALSE);
	if (text[0] != '/')
	{
		LrgWidget *w = LRG_WIDGET(self->entry);

		lrg_flow_list_scroll_to_end(self->timeline_list, TRUE);
		lattice_lrg_burst(self, LRG_BURST_SEND,
		                  lrg_widget_get_world_x(w) + lrg_widget_get_width(w) + 10.0f + SEND_SIZE * 0.5f,
		                  lrg_widget_get_world_y(w) + lrg_widget_get_height(w) - SEND_SIZE * 0.5f);
	}
	lattice_lrg_composer_mode_changed(self);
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
	LatticeLrgBackend *self = user_data;
	const gchar *text = lrg_text_area_get_text(entry);

	if (self->loading_draft || self->room_id == NULL)
		return;
	/* a command is not something being written to the room */
	lattice_app_set_typing(self->app, self->room_id, *text != '\0' && *text != '/');
	update_matches(self);
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_composer_key:
 *
 * Keys the entry leaves to its surroundings: choosing a completion, and
 * Escape.  Returns whether the key was used.
 */
gboolean
lattice_lrg_composer_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	gint n = (gint)n_matches(self);

	if (lrg_canvas_get_focused_widget(self->canvas) != LRG_WIDGET(self->entry) || self->controller == NULL)
		return FALSE;
	if (n > 0)
	{
		if (strcmp(key, "Up") == 0 || strcmp(key, "C-p") == 0)
			self->match = (self->match + n - 1) % n;
		else if (strcmp(key, "Down") == 0 || strcmp(key, "C-n") == 0)
			self->match = (self->match + 1) % n;
		else if (strcmp(key, "TAB") == 0 || strcmp(key, "RET") == 0)
			take_match(self, (guint)self->match);
		else if (strcmp(key, "ESC") == 0)
			close_matches(self);
		else
			return FALSE;
		return TRUE;
	}
	if (strcmp(key, "ESC") == 0)
	{
		g_autofree gchar *mode = mode_text(self);

		if (mode == NULL)
			return FALSE;
		cancel_mode(self);
		return TRUE;
	}
	/* Up in an empty entry: the last message, to correct it */
	if (strcmp(key, "Up") == 0 && lrg_text_area_get_text(self->entry)[0] == '\0')
	{
		g_autofree gchar *text = NULL;

		if (!lattice_chat_controller_start_edit_last(self->controller, &text))
			return FALSE;
		lrg_text_area_set_text(self->entry, text);
		lattice_lrg_composer_mode_changed(self);
		return TRUE;
	}
	return FALSE;
}

/* ── drafts and rooms ─────────────────────────────────────────────────── */

/* Keeps what is written for the room being left. */
void
lattice_lrg_composer_save_draft(
	LatticeLrgBackend *self
){
	if (self->room_id == NULL || self->thread_root != NULL || self->controller == NULL ||
	    lattice_chat_controller_get_editing(self->controller) != NULL)
		return;
	(void)lattice_draft_store_set(lattice_app_get_drafts(self->app), self->room_id,
	                              lrg_text_area_get_text(self->entry), NULL);
	lattice_draft_store_save_in_background(lattice_app_get_drafts(self->app));
}

/* The reply or edit started or ended. */
void
lattice_lrg_composer_mode_changed(
	LatticeLrgBackend *self
){
	lrg_widget_queue_layout(LRG_WIDGET(self->bar));
	lrg_widget_queue_layout(LRG_WIDGET(self->chat));
	lattice_lrg_wake(self);
}

/* Another room is open: its draft, its members, its name in the hint. */
void
lattice_lrg_composer_room_changed(
	LatticeLrgBackend *self
){
	const gchar *draft = NULL;

	close_matches(self);
	self->loading_draft = TRUE;
	if (self->controller != NULL)
	{
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, self->room_id);
		g_autofree gchar *hint = g_strdup_printf(self->thread_root != NULL ? "Reply in this thread" : "Message %s",
		                                         room != NULL ? lattice_room_list_item_get_name(room) : "");

		lrg_text_area_set_placeholder(self->entry, hint);
		lrg_text_area_set_submit_on_enter(self->entry, lattice_config_get_boolean(self->config, "composer.send_on_enter"));
		if (self->thread_root == NULL)
			draft = lattice_draft_store_get(lattice_app_get_drafts(self->app), self->room_id);
		lattice_chat_controller_update_completion(self->controller, self->completion);
		lattice_composer_completion_set_members(self->completion, lattice_app_get_members(self->app, self->room_id));
		lattice_composer_completion_set_rooms(self->completion, G_LIST_MODEL(self->rooms));
		lattice_composer_completion_set_emoji_enabled(self->completion,
		                                              lattice_config_get_boolean(self->config, "composer.emoji_completion"));
	}
	lrg_text_area_set_text(self->entry, draft != NULL ? draft : "");
	self->loading_draft = FALSE;
	lattice_lrg_composer_mode_changed(self);
}

void
lattice_lrg_composer_build(
	LatticeLrgBackend *self
){
	self->completion = lattice_composer_completion_new();
	self->bar = lattice_lrg_view_new(self, &bar_funcs, NULL, NULL);
	lrg_container_set_overflow_hit_test(LRG_CONTAINER(self->bar), TRUE);
	lrg_container_add_child(LRG_CONTAINER(self->chat), LRG_WIDGET(self->bar));
	g_object_unref(self->bar);

	self->entry = lrg_text_area_new();
	lrg_text_layout_set_fonts(lrg_text_area_get_layout(self->entry), self->faces[LRG_FACE_REGULAR],
	                          self->faces[LRG_FACE_BOLD], NULL, self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(lrg_text_area_get_layout(self->entry), 14.5f);
	lrg_text_area_set_max_height(self->entry, 220.0f);
	g_signal_connect(self->entry, "submit", G_CALLBACK(on_submit), self);
	g_signal_connect(self->entry, "changed", G_CALLBACK(on_changed), self);
	lrg_container_add_child(LRG_CONTAINER(self->bar), LRG_WIDGET(self->entry));
	g_object_unref(self->entry);

	self->popup = lattice_lrg_view_new(self, &popup_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->chat), LRG_WIDGET(self->popup));
	g_object_unref(self->popup);
}
