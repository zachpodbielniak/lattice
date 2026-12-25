/* lattice-lrg-shell.c - where the panels go; the space rail and the header
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   +----+-----------+------------------------------+
 *   |    |  filter   |  room name, topic, shield    |
 *   | sp |-----------|------------------------------|
 *   | ac |  rooms    |  messages                    |
 *   | es |           |                              |
 *   |    |           |  composer                    |
 *   +----+-----------+------------------------------+
 *   |  minibuffer, over the bottom, when it is used |
 *
 * In a narrow window the rail and then the room list make way: with a room
 * open only the conversation shows, and the arrow in its header goes back.
 */

#include "lattice-lrg-private.h"

#include <math.h>

#define RAIL_WIDTH     (62.0f)
#define SIDE_WIDTH     (296.0f)
#define HEADER_HEIGHT  (58.0f)
#define NARROW         (820.0f)

enum
{
	HIT_SPACE,
	HIT_MENU,
	HIT_ACCOUNT,
	HIT_BACK,
	HIT_THREADS,
	HIT_CLOSE_PANE,
	HIT_LOCK,
	HIT_CALL,
	HIT_VOICE_CALL,
	HIT_VIDEO_CALL
};

/* ── the rail: every space, and all rooms ─────────────────────────────── */

static void
rail_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	g_autoptr(GListModel) spaces = lattice_room_list_model_list_spaces(self->rooms);
	const gchar *open = lattice_room_list_model_get_space(self->rooms);
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	gfloat at = y + 12.0f;
	gfloat size = 40.0f;
	gfloat left = x + (width - size) * 0.5f;
	guint i;

	lattice_lrg_paint_panel(self, list, x, y, width, height);
	lattice_lrg_paint_selection(self, list, left - 4.0f, at - 4.0f, size + 8.0f, size + 8.0f,
	                            open == NULL ? 1.0 : lattice_lrg_view_hit(view, left, at, size, size, HIT_SPACE, "")
	                            ? 0.5 : 0.0);
	(void)lattice_lrg_view_hit(view, left, at, size, size, HIT_SPACE, "");
	lrg_paint_list_icon(list, LRG_ICON_HOME, left + 10.0f, at + 10.0f, 20.0f, 1.8f, &fg);
	lattice_lrg_paint_badge(self, list, lattice_room_list_model_get_total_unread(self->rooms), FALSE,
	                        left + size + 6.0f, at + 2.0f);
	at += size + 14.0f;
	for (i = 0; i < g_list_model_get_n_items(spaces) && at + size < y + height - 110.0f; i++)
	{
		g_autoptr(LatticeRoomListItem) space = g_list_model_get_item(spaces, i);
		const gchar *id = lattice_room_list_item_get_room_id(space);
		gboolean over = lattice_lrg_view_hit(view, left, at, size, size, HIT_SPACE, id);

		lattice_lrg_paint_selection(self, list, left - 4.0f, at - 4.0f, size + 8.0f, size + 8.0f,
		                            g_strcmp0(id, open) == 0 ? 1.0 : over ? 0.5 : 0.0);
		lattice_lrg_paint_avatar(self, list, id, lattice_room_list_item_get_name(space),
		                         lattice_room_list_item_get_avatar_mxc(space), left, at, size);
		lattice_lrg_paint_badge(self, list, lattice_room_list_model_get_space_unread(self->rooms, id), FALSE,
		                        left + size + 6.0f, at + 2.0f);
		at += size + 12.0f;
	}
	lattice_lrg_paint_button(view, list, LRG_ICON_MENU, NULL, left, y + height - size - 10.0f, size, size, FALSE,
	                         HIT_MENU);
	/* in a call: said here too, for a window that shows no pane */
	if (self->active_call != NULL)
	{
		GrlColor lit = lattice_lrg_color(self->palette.success, self->effects.animations ? 0.7 + 0.3 * sin(self->clock * 3.0) : 1.0);
		gfloat top = y + height - (height > 330.0f ? size * 3.0f + 34.0f : size * 2.0f + 22.0f);

		if (lattice_lrg_view_hit(view, left, top, size, size, HIT_CALL, NULL))
			lattice_lrg_paint_selection(self, list, left - 4.0f, top - 4.0f, size + 8.0f, size + 8.0f, 0.5);
		lattice_lrg_paint_glyph(list, LATTICE_LRG_GLYPH_PHONE, left + size * 0.5f, top + size * 0.5f, 1.2f, &lit);
	}
	/* you, and your other accounts */
	if (height > (self->active_call != NULL ? 330.0f : 260.0f))
	{
		const gchar *user_id = self->account != NULL ? lattice_account_get_user_id(self->account) : lattice_app_get_own_user_id(self->app);
		g_autofree gchar *label = self->account != NULL ? lattice_account_get_label(self->account) : NULL;
		gfloat top = y + height - size * 2.0f - 22.0f;

		if (lattice_lrg_view_hit(view, left, top, size, size, HIT_ACCOUNT, NULL))
			lattice_lrg_paint_selection(self, list, left - 4.0f, top - 4.0f, size + 8.0f, size + 8.0f, 0.5);
		lattice_lrg_paint_avatar(self, list, user_id != NULL ? user_id : "?",
		                         label != NULL ? label : user_id != NULL ? user_id + 1 : "?",
		                         self->account != NULL ? lattice_account_get_avatar_mxc(self->account) : NULL, left + 4.0f, top + 4.0f,
		                         size - 8.0f);
	}
}

static gboolean
rail_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit == NULL)
		return lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN;
	if (hit->id == HIT_SPACE)
	{
		/* the one that is shown already: what else is in it */
		if (*hit->data != '\0' && g_strcmp0(lattice_room_list_model_get_space(self->rooms), hit->data) == 0)
		{
			g_autofree gchar *space = g_strdup(hit->data);

			lattice_lrg_open_space(self, space);
			return TRUE;
		}
		lattice_room_list_model_set_space(self->rooms, *hit->data != '\0' ? hit->data : NULL);
		lattice_lrg_wake(self);
	}
	else if (hit->id == HIT_CALL)
		lattice_lrg_call_return(self);
	else if (hit->id == HIT_ACCOUNT)
		lattice_lrg_open_accounts(self);
	else if (hit->id == HIT_MENU)
		(void)lattice_commands_run(self->commands, "execute-command");
	return TRUE;
}

static const LatticeLrgViewFuncs rail_funcs = { NULL, NULL, rail_paint, NULL, NULL, rail_event };

/* ── the header of the open room ──────────────────────────────────────── */

/* What to say about the connection; NULL while all is well. */
static const gchar *
connection_text(
	LatticeLrgBackend *self
){
	const gchar *status = lattice_app_get_sync_status(self->app);

	if (lattice_app_get_demo(self->app))
		return "Demo";
	if (lattice_app_get_sync_state(self->app) == LATTICE_SYNC_STATE_ONLINE)
		return NULL;
	return status != NULL && *status != '\0' ? status : lattice_sync_state_get_label(lattice_app_get_sync_state(self->app));
}

static void
header_paint(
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
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor line = lattice_lrg_color(p->highlight, 0.18);
	const gchar *connection = connection_text(self);
	LatticeRoomListItem *room = pane->room_id != NULL ? lattice_room_list_model_lookup(self->rooms, pane->room_id) : NULL;
	gfloat left = x + 16.0f;
	gfloat right = x + width - 14.0f;
	gboolean narrow = self->width < NARROW;

	if (self->panes->len > 1 && !narrow)
	{
		lattice_lrg_paint_button(view, list, LRG_ICON_CROSS, NULL, right - 28.0f, y + 13.0f, 32.0f, 32.0f, FALSE, HIT_CLOSE_PANE);
		right -= 36.0f;
	}
	/* said once */
	if (connection != NULL && pane == self->pane)
	{
		gfloat w = MIN(lattice_lrg_label_width(self, connection, 12.0f, LRG_FACE_REGULAR), narrow ? 150.0f : 260.0f);
		GrlColor dot = lattice_lrg_color(lattice_app_get_demo(self->app) ? p->highlight : p->warning,
		                                 0.6 + 0.4 * sin(self->clock * 3.0));

		lattice_lrg_paint_label(self, list, connection, right - w, y + 21.0f, w + 1.0f, 12.0f, LRG_FACE_REGULAR, &dim);
		lrg_paint_list_circle(list, right - w - 10.0f, y + 29.0f, 3.5f, &dot);
		right -= w + 26.0f;
	}
	if (room == NULL)
	{
		lattice_lrg_paint_label(self, list, "lattice", left, y + 17.0f, 0.0f, 19.0f, LRG_FACE_BOLD, &fg);
		return;
	}
	if (pane->thread_root != NULL || narrow)
	{
		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_LEFT, NULL, left - 6.0f, y + 13.0f, 32.0f, 32.0f, FALSE,
		                         HIT_BACK);
		left += 32.0f;
	}
	if (pane->thread_root == NULL)
	{
		GListModel *threads = lattice_app_get_threads(self->app, pane->room_id);
		guint unread = 0;
		guint i;

		lattice_lrg_paint_button(view, list, LRG_ICON_LOCK, NULL, right - 32.0f, y + 13.0f, 32.0f, 32.0f, FALSE,
		                         HIT_LOCK);
		right -= 36.0f;
		for (i = 0; threads != NULL && i < g_list_model_get_n_items(threads); i++)
		{
			g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);

			unread += lattice_thread_get_unread_count(thread);
		}
		if (threads != NULL && g_list_model_get_n_items(threads) > 0)
		{
			lattice_lrg_paint_button(view, list, LRG_ICON_MENU, NULL, right - 32.0f, y + 13.0f, 32.0f, 32.0f, FALSE,
			                         HIT_THREADS);
			lattice_lrg_paint_badge(self, list, unread, FALSE, right + 2.0f, y + 15.0f);
			right -= 36.0f;
		}
		right -= 4.0f;
		right = lattice_lrg_call_paint_header(view, list, right, y + 13.0f, HIT_VOICE_CALL, HIT_VIDEO_CALL);
	}
	lattice_lrg_paint_avatar(self, list, pane->room_id, lattice_room_list_item_get_name(room),
	                         lattice_room_list_item_get_avatar_mxc(room), left, y + 11.0f, 36.0f);
	left += 48.0f;
	{
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(room);
		LatticeTrustLevel trust = lattice_room_flags_get_trust(flags);
		const gchar *topic = lattice_room_list_item_get_topic(room);
		g_autofree gchar *typing = lattice_app_get_typing_label(self->app, pane->room_id);
		const gchar *under = pane->thread_root != NULL ? "Thread" : typing != NULL && *typing != '\0' ? typing : topic;
		gfloat name = lattice_lrg_paint_label(self, list, lattice_room_list_item_get_name(room), left,
		                                      y + (under != NULL && *under != '\0' ? 10.0f : 19.0f),
		                                      right - left - 24.0f, 16.0f, LRG_FACE_BOLD, &fg);

		/* never more than the library verified */
		if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
		{
			LatticeLrgRgb c = trust == LATTICE_TRUST_LEVEL_VERIFIED ? p->success
			                  : trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED ? p->error : p->dim;
			GrlColor shield = lattice_lrg_color(c, 1.0);

			lrg_paint_list_icon(list, trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED ? LRG_ICON_WARNING : LRG_ICON_LOCK,
			                    left + name + 8.0f, y + (under != NULL && *under != '\0' ? 13.0f : 22.0f), 14.0f, 1.6f,
			                    &shield);
		}
		if (under != NULL && *under != '\0')
		{
			GrlColor c = under == typing ? lattice_lrg_color(p->highlight, 1.0) : dim;

			lattice_lrg_paint_label(self, list, under, left, y + 32.0f, right - left, 12.0f, LRG_FACE_REGULAR, &c);
		}
	}
	lrg_paint_list_rect(list, x + 14.0f, y + height - 1.0f, width - 28.0f, 1.0f, 0.0f, &line);
}

static gboolean
header_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_BACK:
		if (!lattice_lrg_leave_thread(self))
			lattice_lrg_open_room(self, NULL);
		return TRUE;
	case HIT_CLOSE_PANE:
		lattice_lrg_pane_close_later(view->pane);
		return TRUE;
	case HIT_THREADS:
		lattice_lrg_show_threads(self);
		return TRUE;
	case HIT_VOICE_CALL:
	case HIT_VIDEO_CALL:
		lattice_lrg_call_join(self, view->pane->call, hit->id == HIT_VIDEO_CALL ? LATTICE_CALL_INTENT_VIDEO : LATTICE_CALL_INTENT_AUDIO,
		                      FALSE);
		return TRUE;
	case HIT_LOCK:
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
			lattice_lrg_set_status(self, error->message);
		return TRUE;
	}
	default:
		return FALSE;
	}
}

static const LatticeLrgViewFuncs header_funcs = { NULL, NULL, header_paint, NULL, NULL, header_event };

/* ── the conversation panel ───────────────────────────────────────────── */

static void
chat_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgPane *pane = view->pane;
	gboolean open = pane->controller != NULL;
	gfloat bar = 0.0f;
	gfloat banner = 0.0f;
	gfloat strip = 0.0f;
	gfloat top = HEADER_HEIGHT;
	gboolean call;

	if (pane->call_view == NULL || pane->call_strip == NULL || pane->header == NULL || pane->banner == NULL || pane->bar == NULL || pane->timeline_list == NULL)
		return;
	lrg_widget_allocate(LRG_WIDGET(pane->header), 0.0f, 0.0f, width, HEADER_HEIGHT);
	/* the call the user is in takes the transcript's place; one that goes on, or is elsewhere, a strip */
	call = open && lattice_lrg_call_is_shown(pane);
	lrg_widget_set_width(LRG_WIDGET(pane->call_strip), width);
	lrg_widget_get_preferred_size(LRG_WIDGET(pane->call_strip), NULL, &strip);
	lrg_widget_set_visible(LRG_WIDGET(pane->call_strip), strip > 0.0f);
	lrg_widget_allocate(LRG_WIDGET(pane->call_strip), 0.0f, top, width, strip);
	top += strip;
	lrg_widget_set_visible(LRG_WIDGET(pane->call_view), call);
	lrg_widget_allocate(LRG_WIDGET(pane->call_view), 0.0f, top, width, MAX(0.0f, height - top));
	lrg_widget_set_visible(LRG_WIDGET(pane->banner), open && !call);
	if (pane->home != NULL)
	{
		lrg_widget_set_visible(LRG_WIDGET(pane->home), !open);
		lrg_widget_allocate(LRG_WIDGET(pane->home), 0.0f, top, width, MAX(0.0f, height - top));
	}
	lrg_widget_set_visible(LRG_WIDGET(pane->bar), open && !call);
	lrg_widget_set_visible(LRG_WIDGET(pane->timeline_list), open && !call);
	if (open)
	{
		if (lrg_widget_get_width(LRG_WIDGET(pane->bar)) != width)
			lrg_widget_set_width(LRG_WIDGET(pane->bar), width);
		lrg_widget_get_preferred_size(LRG_WIDGET(pane->bar), NULL, &bar);
		lrg_widget_allocate(LRG_WIDGET(pane->bar), 0.0f, height - bar, width, bar);
		lrg_widget_set_width(LRG_WIDGET(pane->banner), width);
		lrg_widget_get_preferred_size(LRG_WIDGET(pane->banner), NULL, &banner);
		/* a window too low for it does without */
		if (height - top - bar - banner < 120.0f)
			banner = 0.0f;
		lrg_widget_allocate(LRG_WIDGET(pane->banner), 0.0f, top, width, banner);
		lrg_widget_allocate(LRG_WIDGET(pane->timeline_list), 0.0f, top + banner, width,
		                    MAX(0.0f, height - top - banner - bar));
	}
	if (pane->popup != NULL)
	{
		gfloat popup = 0.0f;

		lrg_widget_set_width(LRG_WIDGET(pane->popup), MIN(width - 40.0f, 460.0f));
		lrg_widget_get_preferred_size(LRG_WIDGET(pane->popup), NULL, &popup);
		lrg_widget_set_visible(LRG_WIDGET(pane->popup), open && !call && popup > 0.0f);
		lrg_widget_allocate(LRG_WIDGET(pane->popup), 20.0f, height - bar - popup - 6.0f, MIN(width - 40.0f, 460.0f),
		                    popup);
	}
}

/* With no room open: what this is, and how to get anywhere. */
static void
chat_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgPane *pane = view->pane;
	LatticeLrgBackend *self = view->lattice;

	lattice_lrg_paint_panel(self, list, x, y, width, height);
	/* of several, the one the keys are about */
	if (self->panes->len > 1 && pane == self->pane && self->width >= NARROW)
	{
		GrlColor ring = lattice_lrg_color(self->palette.highlight, 0.75);

		lrg_paint_list_border(list, x, y, width, height, self->look_radius, 1.5f, &ring);
	}
}

/* A click into its entry is the canvas's business; whose it was is noticed here. */
static gboolean
tiles_step(
	LatticeLrgView *view,
	gfloat          delta
){
	(void)delta;
	lattice_lrg_panes_follow(view->lattice);
	lattice_lrg_dashboard_settle(view->lattice);
	return FALSE;
}

static void
tiles_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	g_autofree gchar *layout = lattice_config_get_string(self->config, "ui.tile_layout");
	/* a narrow window has space for one */
	gboolean one = self->width < NARROW;
	guint n = one ? 1 : self->panes->len;
	guint i;

	for (i = 0; i < self->panes->len; i++)
	{
		LatticeLrgPane *pane = g_ptr_array_index(self->panes, i);
		LatticeLrgTile t = lattice_lrg_tiles_place(layout, n, one ? 0 : i, width, height, self->look_gap);

		if (pane->chat == NULL)
			continue;
		lrg_widget_set_visible(LRG_WIDGET(pane->chat), !one || pane == self->pane);
		lrg_widget_allocate(LRG_WIDGET(pane->chat), roundf((gfloat)t.x), roundf((gfloat)t.y), roundf((gfloat)t.width),
		                    roundf((gfloat)t.height));
	}
}

static const LatticeLrgViewFuncs chat_funcs = { NULL, chat_layout, chat_paint, NULL, NULL, NULL };
static const LatticeLrgViewFuncs tiles_funcs = { NULL, tiles_layout, NULL, NULL, tiles_step, NULL };

/* ── all of it ────────────────────────────────────────────────────────── */

static void
shell_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	gfloat gap = self->look_gap;
	gfloat x = gap;
	gfloat inner = height - gap * 2.0f;
	gboolean narrow = width < NARROW;
	gboolean open = self->pane->controller != NULL;
	gboolean side = !narrow || !open;
	gboolean locked = lattice_lrg_is_locked(self);
	gint wanted = (gint)lattice_config_get_int(self->config, "ui.sidebar_width");
	gfloat side_width = wanted > 0 ? CLAMP((gfloat)wanted, 200.0f, width * 0.5f) : SIDE_WIDTH;

	if (self->tiles == NULL || self->side == NULL || self->minibuffer_view == NULL || self->page_view == NULL)
		return;

	/* a locked client lays out nothing but the lock page */
	lrg_widget_set_visible(LRG_WIDGET(self->rail), side && !locked);
	lrg_widget_set_visible(LRG_WIDGET(self->side), side && !locked);
	lrg_widget_set_visible(LRG_WIDGET(self->tiles), (open || !narrow) && !locked);
	lrg_widget_set_visible(LRG_WIDGET(self->minibuffer_view), !locked);
	lrg_widget_set_visible(LRG_WIDGET(self->veil), self->page != LRG_PAGE_NONE);
	lrg_widget_set_visible(LRG_WIDGET(self->page_view), self->page != LRG_PAGE_NONE);
	if (side)
	{
		lrg_widget_allocate(LRG_WIDGET(self->rail), x, gap, RAIL_WIDTH, inner);
		x += RAIL_WIDTH + gap;
		if (narrow)
			side_width = MAX(160.0f, width - x - gap);
		lrg_widget_allocate(LRG_WIDGET(self->side), x, gap, side_width, inner);
		x += side_width + gap;
	}
	lrg_widget_allocate(LRG_WIDGET(self->tiles), x, gap, MAX(0.0f, width - x - gap), inner);
	lrg_widget_allocate(LRG_WIDGET(self->minibuffer_view), 0.0f, 0.0f, width, height);
	lrg_widget_allocate(LRG_WIDGET(self->menu_view), 0.0f, 0.0f, width, height);
	lrg_widget_allocate(LRG_WIDGET(self->viewer_view), 0.0f, 0.0f, width, height);
	lrg_widget_allocate(LRG_WIDGET(self->video_view), 0.0f, 0.0f, width, height);
	lrg_widget_set_visible(LRG_WIDGET(self->video_view), !locked && lattice_lrg_theatre_is_open(self));
	lrg_widget_allocate(LRG_WIDGET(self->picker_view), 0.0f, 0.0f, width, height);
	lrg_widget_allocate(LRG_WIDGET(self->form_view), 0.0f, 0.0f, width, height);
	lrg_widget_set_visible(LRG_WIDGET(self->form_view), !locked && lattice_lrg_form_is_open(self));
	lrg_widget_set_visible(LRG_WIDGET(self->picker_view), !locked && lattice_lrg_picker_is_open(self));
	lrg_widget_set_visible(LRG_WIDGET(self->viewer_view), !locked && lattice_lrg_viewer_is_open(self));
	lrg_widget_set_visible(LRG_WIDGET(self->menu_view), !locked && lattice_lrg_menu_is_open(self));
	lrg_widget_allocate(LRG_WIDGET(self->veil), 0.0f, 0.0f, width, height);
	if (self->page != LRG_PAGE_NONE)
	{
		gfloat w = MIN(width - 32.0f, self->page == LRG_PAGE_TEXT ? 720.0f : 440.0f);
		gfloat h = 0.0f;

		lrg_widget_set_width(LRG_WIDGET(self->page_view), w);
		lrg_widget_get_preferred_size(LRG_WIDGET(self->page_view), NULL, &h);
		h = MIN(h, height - 32.0f);
		lrg_widget_allocate(LRG_WIDGET(self->page_view), roundf((width - w) * 0.5f), roundf((height - h) * 0.5f), w, h);
	}
	if (self->call_card != NULL)
	{
		gfloat w = MIN(width - 32.0f, 460.0f);

		lrg_widget_set_visible(LRG_WIDGET(self->call_card), lattice_lrg_call_card_is_shown(self));
		lrg_widget_allocate(LRG_WIDGET(self->call_card), roundf((width - w) * 0.5f), 18.0f, w, 84.0f);
	}
}

static void
shell_paint_over(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	(void)x;
	(void)y;
	(void)width;
	(void)height;
	view->lattice->painted = TRUE;
	if (view->lattice->page == LRG_PAGE_NONE)
		lattice_lrg_paint_bursts(view->lattice, list);
}

static gboolean
shell_step(
	LatticeLrgView *view,
	gfloat          delta
){
	(void)delta;
	lattice_lrg_call_follow(view->lattice);
	lattice_lrg_video_settle(view->lattice);
	if (view->lattice->width < NARROW)
		lattice_lrg_voice_in_sight(view->lattice);
	return FALSE;
}

static const LatticeLrgViewFuncs shell_funcs = { NULL, shell_layout, NULL, shell_paint_over, shell_step, NULL };

/* Darkens what is behind a page, and keeps the pointer from it. */
static void
veil_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	GrlColor c = lattice_lrg_color(view->lattice->palette.window, lattice_lrg_is_locked(view->lattice) ? 0.30 : 0.62);

	lrg_paint_list_rect(list, x, y, width, height, 0.0f, &c);
}

static gboolean
veil_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	(void)view;
	(void)event;
	return TRUE;
}

static const LatticeLrgViewFuncs veil_funcs = { NULL, NULL, veil_paint, NULL, NULL, veil_event };

/* Adds a view to @parent, which then owns it. */
static LatticeLrgView *
add(
	LatticeLrgBackend         *self,
	LatticeLrgView            *parent,
	const LatticeLrgViewFuncs *funcs
){
	LatticeLrgView *view = lattice_lrg_view_new(self, funcs, NULL, NULL);

	lrg_container_add_child(LRG_CONTAINER(parent), LRG_WIDGET(view));
	g_object_unref(view);
	return view;
}

/*
 * lattice_lrg_shell_build:
 *
 * The rail, the panels and the header.  The sidebar, the timeline, the
 * composer, the minibuffer and the pages add their own widgets to these.
 */
/* The widgets of a conversation, in the area they share. */
void
lattice_lrg_shell_build_pane(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;

	pane->chat = add(self, self->tiles, &chat_funcs);
	pane->chat->pane = pane;
	pane->header = add(self, pane->chat, &header_funcs);
	pane->header->pane = pane;
	pane->home = lattice_lrg_dashboard_view_new(pane);
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->home));
	g_object_unref(pane->home);
	lattice_lrg_banner_build(pane);
	lattice_lrg_timeline_build(pane);
	lattice_lrg_composer_build(pane);
	lattice_lrg_call_build_pane(pane);
}

void
lattice_lrg_shell_build(
	LatticeLrgBackend *self
){
	self->shell = lattice_lrg_view_new(self, &shell_funcs, NULL, NULL);
	self->rail = add(self, self->shell, &rail_funcs);
	lattice_lrg_sidebar_build(self);
	self->tiles = add(self, self->shell, &tiles_funcs);
	lattice_lrg_shell_build_pane(self->pane);
	lattice_lrg_video_build(self);
	lattice_lrg_form_build(self);
	lattice_lrg_viewer_build(self);
	lattice_lrg_picker_build(self);
	lattice_lrg_actions_build(self);
	/* the minibuffer's view is added by lattice_lrg_keys_init() */
}

/* The veil and the pages go last: over everything. */
void
lattice_lrg_shell_add_veil(
	LatticeLrgBackend *self
){
	self->veil = add(self, self->shell, &veil_funcs);
}

/* Places everything again. */
void
lattice_lrg_shell_relayout(
	LatticeLrgBackend *self
){
	guint i;

	if (self->shell == NULL)
		return;
	for (i = 0; self->tiles != NULL && i < self->panes->len; i++)
		if (((LatticeLrgPane *)g_ptr_array_index(self->panes, i))->chat != NULL)
			lrg_widget_queue_layout(LRG_WIDGET(((LatticeLrgPane *)g_ptr_array_index(self->panes, i))->chat));
	if (self->tiles != NULL)
		lrg_widget_queue_layout(LRG_WIDGET(self->tiles));
	lrg_widget_queue_layout(LRG_WIDGET(self->shell));
	lattice_lrg_wake(self);
}
