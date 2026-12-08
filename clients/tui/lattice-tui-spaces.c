/* lattice-tui-spaces.c - the space switcher, the space browser and room previews
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One overlay (P / Alt+P) with three views, all drawn from liblattice:
 *
 *   spaces    "All rooms" and every joined space with the unread total of
 *             its rooms (sub-spaces included); Enter filters the room
 *             list to it (lattice_room_list_model_set_space()), b browses
 *   browse    the space's hierarchy (lattice_app_get_space_hierarchy_
 *             async()): rooms and sub-spaces, joined or not; Enter opens
 *             a joined one or joins through the space's `via` servers
 *   preview   /preview #room:server: what a room is before joining (the
 *             library's LatticeRoomPreview); j joins, k asks to join
 *             (knock) after typing a reason
 *
 * Commands: /space name|id|all filters without the overlay; /preview.
 * Every string from the server goes through lattice_tui_draw_text(),
 * which strips control characters.
 */

#include "lattice-tui-private.h"

#include <string.h>

#define SPACES_KEY "lattice-tui-spaces"

typedef enum
{
	VIEW_SPACES,
	VIEW_BROWSE,
	VIEW_PREVIEW
} SpacesView;

typedef struct
{
	SpacesView          view;
	GListModel         *spaces;     /* LatticeRoomListItem: the switcher rows (after "All rooms") */
	GListModel         *children;   /* LatticeSpaceChild: the browser rows */
	gchar              *browsing;   /* the space browsed */
	gchar              *next;       /* the hierarchy's next page */
	LatticeRoomPreview *preview;
	gchar              *target;     /* what the preview is of */
	gboolean            knocking;   /* typing a knock reason */
	GCancellable       *cancel;
} Spaces;

static void
spaces_reset(
	Spaces *sp
){
	if (sp->cancel != NULL)
		g_cancellable_cancel(sp->cancel);
	g_clear_object(&sp->cancel);
	g_clear_object(&sp->spaces);
	g_clear_object(&sp->children);
	g_clear_object(&sp->preview);
	g_clear_pointer(&sp->browsing, g_free);
	g_clear_pointer(&sp->next, g_free);
	g_clear_pointer(&sp->target, g_free);
	sp->knocking = FALSE;
}

static void
spaces_free(
	gpointer data
){
	spaces_reset(data);
	g_free(data);
}

static Spaces *
spaces_of(
	LatticeTuiBackend *self
){
	Spaces *sp;

	sp = g_object_get_data(G_OBJECT(self), SPACES_KEY);
	if (sp == NULL)
	{
		sp = g_new0(Spaces, 1);
		g_object_set_data_full(G_OBJECT(self), SPACES_KEY, sp, spaces_free);
	}
	return sp;
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

/* ── opening ─────────────────────────────────────────────────────────── */

/**
 * lattice_tui_spaces_open:
 * @self: the backend
 *
 * The space switcher.
 */
void
lattice_tui_spaces_open(
	LatticeTuiBackend *self
){
	Spaces *sp;
	const gchar *current;
	guint i;

	sp = spaces_of(self);
	spaces_reset(sp);
	sp->view = VIEW_SPACES;
	sp->cancel = g_cancellable_new();
	sp->spaces = lattice_room_list_model_list_spaces(self->rooms);
	lattice_tui_overlay_open(self, TUI_OVERLAY_SPACES);
	/* start on the current space */
	current = lattice_room_list_model_get_space(self->rooms);
	self->ov_sel = 0;
	for (i = 0; current != NULL && i < g_list_model_get_n_items(sp->spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(sp->spaces, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), current) == 0)
			self->ov_sel = (gint)i + 1;
	}
}

static void
on_hierarchy(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	Spaces *sp;
	g_autoptr(GListModel) page = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;

	page = lattice_app_get_space_hierarchy_finish(LATTICE_APP(source), result, &next, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_object_unref(user_data);
		return;
	}
	self = LATTICE_TUI_BACKEND(user_data);
	sp = spaces_of(self);
	if (page == NULL)
		set_status(self, error->message);
	else
	{
		GListStore *all = g_list_store_new(LATTICE_TYPE_SPACE_CHILD);
		guint i;

		/* append the page to what is shown already */
		for (i = 0; sp->children != NULL && i < g_list_model_get_n_items(sp->children); i++)
		{
			g_autoptr(GObject) child = g_list_model_get_item(sp->children, i);

			g_list_store_append(all, child);
		}
		for (i = 0; i < g_list_model_get_n_items(page); i++)
		{
			g_autoptr(GObject) child = g_list_model_get_item(page, i);

			g_list_store_append(all, child);
		}
		g_clear_object(&sp->children);
		sp->children = G_LIST_MODEL(all);
		g_free(sp->next);
		sp->next = g_steal_pointer(&next);
		set_status(self, sp->next != NULL ? "m loads more" : NULL);
	}
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
browse(
	LatticeTuiBackend *self,
	Spaces            *sp,
	const gchar       *space_id
){
	g_clear_object(&sp->children);
	g_free(sp->browsing);
	sp->browsing = g_strdup(space_id);
	g_clear_pointer(&sp->next, g_free);
	sp->view = VIEW_BROWSE;
	self->ov_sel = 0;
	set_status(self, "Loading\xe2\x80\xa6");
	lattice_app_get_space_hierarchy_async(self->app, space_id, NULL, 50, sp->cancel, on_hierarchy,
	                                      g_object_ref(self));
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
draw_row(
	LatticeTuiBackend *self,
	gint               row,
	gint               x,
	gint               w,
	gboolean           sel,
	const gchar       *mark,
	const gchar       *title,
	const gchar       *detail
){
	gshort pair;

	pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
	(void)self;
	lattice_tui_fill(row, x + 1, 1, w - 2, pair);
	lattice_tui_draw_text(row, x + 2, 3, mark, A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
	lattice_tui_draw_text(row, x + 5, 30, title, sel ? A_BOLD : A_NORMAL, pair);
	if (detail != NULL)
		lattice_tui_draw_text(row, x + 36, w - 38, detail, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
}

static void
draw_spaces(
	LatticeTuiBackend *self,
	Spaces            *sp,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	const gchar *current;
	g_autofree gchar *all = NULL;
	gint n;
	gint row;
	gint i;

	current = lattice_room_list_model_get_space(self->rooms);
	n = 1 + (gint)g_list_model_get_n_items(sp->spaces);
	self->ov_sel = CLAMP(self->ov_sel, 0, n - 1);
	lattice_tui_draw_text(y + 2, x + 2, w - 4, "Show the rooms of one space (sub-spaces included)", A_NORMAL,
	                      PAIR_POPUP_DIM);
	row = y + 4;
	all = g_strdup_printf("%u unread", lattice_room_list_model_get_total_unread(self->rooms));
	draw_row(self, row++, x, w, self->ov_sel == 0, current == NULL ? "\xe2\x97\x8f" : " ", "All rooms", all);
	for (i = 1; i < n && row < y + h - 3; i++, row++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(sp->spaces, (guint)(i - 1));
		const gchar *id = lattice_room_list_item_get_room_id(item);
		g_autofree gchar *detail = NULL;
		const gchar *topic = lattice_room_list_item_get_topic(item);
		guint unread = lattice_room_list_model_get_space_unread(self->rooms, id);

		detail = (topic != NULL) ? g_strdup_printf("%u unread \xc2\xb7 %s", unread, topic)
		                         : g_strdup_printf("%u unread", unread);
		draw_row(self, row, x, w, self->ov_sel == i, g_strcmp0(current, id) == 0 ? "\xe2\x97\x8f" : " ",
		         lattice_room_list_item_get_name(item), detail);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Enter show   b browse the space   Esc close", A_NORMAL,
	                      PAIR_POPUP_DIM);
}

static void
draw_browse(
	LatticeTuiBackend *self,
	Spaces            *sp,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	LatticeRoomListItem *space;
	gint n;
	gint row;
	gint i;
	gint visible;

	space = lattice_room_list_model_lookup(self->rooms, sp->browsing);
	lattice_tui_draw_text(y + 2, x + 2, w - 4, space != NULL ? lattice_room_list_item_get_name(space) : sp->browsing,
	                      A_BOLD, PAIR_POPUP);
	n = (sp->children != NULL) ? (gint)g_list_model_get_n_items(sp->children) : 0;
	if (n == 0)
	{
		lattice_tui_draw_text(y + 4, x + 2, w - 4, sp->children != NULL ? "This space has no rooms yet" : "",
		                      A_NORMAL, PAIR_POPUP_DIM);
	}
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX(0, n - 1));
	visible = MAX(1, h - 8);
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	if (self->ov_sel >= self->ov_top + visible)
		self->ov_top = self->ov_sel - visible + 1;
	row = y + 4;
	for (i = self->ov_top; i < n && row < y + h - 3; i++, row++)
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(sp->children, (guint)i);
		g_autofree gchar *detail = lattice_space_child_describe(child);
		const gchar *name = lattice_space_child_get_name(child);

		if (name == NULL)
			name = lattice_space_child_get_room_id(child);
		draw_row(self, row, x, w, self->ov_sel == i, lattice_space_child_get_is_space(child) ? "\xe2\x96\xa3" : "#",
		         name, detail);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "Enter open or join   b browse a sub-space   m more   Esc back", A_NORMAL, PAIR_POPUP_DIM);
}

static void
draw_preview(
	LatticeTuiBackend *self,
	Spaces            *sp,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	g_autofree gchar *line = NULL;
	const gchar *name;
	const gchar *topic;
	gint row;

	if (sp->preview == NULL)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, sp->target != NULL ? sp->target : "", A_BOLD, PAIR_POPUP);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "j try to join   Esc close", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	name = lattice_room_preview_get_name(sp->preview);
	if (name == NULL)
		name = lattice_room_preview_get_canonical_alias(sp->preview);
	if (name == NULL)
		name = lattice_room_preview_get_room_id(sp->preview);
	line = lattice_room_preview_describe(sp->preview);
	topic = lattice_room_preview_get_topic(sp->preview);
	row = y + 3;
	lattice_tui_draw_text(row++, x + 2, w - 4, name, A_BOLD, PAIR_POPUP);
	lattice_tui_draw_text(row++, x + 2, w - 4, lattice_room_preview_get_room_id(sp->preview), A_NORMAL,
	                      PAIR_POPUP_DIM);
	row++;
	lattice_tui_draw_text(row++, x + 2, w - 4, line, A_NORMAL, PAIR_POPUP);
	if (topic != NULL)
		lattice_tui_draw_text(row++, x + 2, w - 4, topic, A_NORMAL, PAIR_POPUP_DIM);
	if (sp->knocking)
	{
		g_autofree gchar *edit = g_strdup_printf("Reason: %s\xe2\x96\x8f", self->ov_edit->str);

		row++;
		lattice_tui_draw_text(row, x + 2, w - 4, edit, A_BOLD, PAIR_ACCENT);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Enter ask to join   Esc cancel", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      lattice_room_preview_get_can_knock(sp->preview) ? "k ask to join (knock)   Esc close"
	                                                                     : "j join   Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/**
 * lattice_tui_spaces_draw:
 * @self: the backend
 *
 * Draws the overlay's current view.
 */
void
lattice_tui_spaces_draw(
	LatticeTuiBackend *self
){
	Spaces *sp;
	gint y;
	gint x;
	gint h;
	gint w;

	sp = spaces_of(self);
	w = 100;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, sp->view == VIEW_PREVIEW ? "Room preview"
	                                           : sp->view == VIEW_BROWSE ? "Explore space" : "Spaces");
	if (sp->view == VIEW_SPACES)
		draw_spaces(self, sp, y, x, h, w);
	else if (sp->view == VIEW_BROWSE)
		draw_browse(self, sp, y, x, h, w);
	else
		draw_preview(self, sp, y, x, h, w);
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
}

/* ── keys ────────────────────────────────────────────────────────────── */

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autofree gchar *room_id = NULL;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		lattice_tui_set_status(self, error->message);
	else
	{
		lattice_room_list_model_set_space(self->rooms, NULL);
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
		lattice_tui_set_status(self, "Joined; the room opens once it syncs");
	}
	g_object_unref(self);
}

static void
on_knocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autofree gchar *room_id = NULL;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	lattice_tui_set_status(self, room_id != NULL ? "Asked to join; a moderator will let you in" : error->message);
	g_object_unref(self);
}

/* Opens a joined room (clearing a space filter that hides it) or joins it. */
static void
open_or_join(
	LatticeTuiBackend *self,
	LatticeSpaceChild *child
){
	LatticeAccount *account;

	if (lattice_space_child_get_joined(child))
	{
		if (lattice_space_child_get_is_space(child))
			lattice_room_list_model_set_space(self->rooms, lattice_space_child_get_room_id(child));
		else
		{
			lattice_room_list_model_set_space(self->rooms, NULL);
			lattice_tui_open_room(self, lattice_space_child_get_room_id(child));
		}
		lattice_tui_overlay_close(self);
		return;
	}
	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
	{
		set_status(self, "The offline demo cannot join rooms");
		return;
	}
	set_status(self, "Joining\xe2\x80\xa6");
	lattice_account_join_room_via_async(account, lattice_space_child_get_room_id(child),
	                                    lattice_space_child_get_via(child), NULL, on_joined, g_object_ref(self));
}

static gboolean
preview_key(
	LatticeTuiBackend *self,
	Spaces            *sp,
	wint_t             ch,
	gboolean           function_key
){
	LatticeAccount *account;

	account = lattice_app_get_active_account(self->app);
	if (sp->knocking)
	{
		if (!function_key && ch == 27)
		{
			sp->knocking = FALSE;
			g_string_truncate(self->ov_edit, 0);
		}
		else if (is_enter(ch, function_key))
		{
			sp->knocking = FALSE;
			if (account != NULL)
				lattice_account_knock_room_async(account, sp->target, self->ov_edit->len > 0 ? self->ov_edit->str
				                                                                               : NULL,
				                                 NULL, NULL, on_knocked, g_object_ref(self));
			g_string_truncate(self->ov_edit, 0);
			lattice_tui_overlay_close(self);
		}
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, LATTICE_KNOCK_REASON_MAX);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
		lattice_tui_overlay_close(self);
	else if (!function_key && ch == 'j' && account != NULL &&
	         (sp->preview == NULL || !lattice_room_preview_get_can_knock(sp->preview)))
	{
		lattice_account_join_room_async(account, sp->target, NULL, on_joined, g_object_ref(self));
		lattice_tui_overlay_close(self);
	}
	else if (!function_key && ch == 'k' && account != NULL && sp->preview != NULL &&
	         lattice_room_preview_get_can_knock(sp->preview))
	{
		g_string_truncate(self->ov_edit, 0);
		sp->knocking = TRUE;
	}
	else if (!function_key && (ch == 'j' || ch == 'k') && account == NULL)
		set_status(self, "The offline demo cannot join rooms");
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/**
 * lattice_tui_spaces_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a curses KEY_* code
 *
 * Returns: %TRUE (the overlay takes every key)
 */
gboolean
lattice_tui_spaces_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	Spaces *sp;
	gint n;

	sp = spaces_of(self);
	if (sp->view == VIEW_PREVIEW)
		return preview_key(self, sp, ch, function_key);
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		if (sp->view == VIEW_BROWSE)
		{
			sp->view = VIEW_SPACES;
			self->ov_sel = 0;
			g_clear_pointer(&self->ov_status, g_free);
			lattice_tui_queue_redraw(self);
		}
		else
			lattice_tui_overlay_close(self);
		return TRUE;
	}
	n = (sp->view == VIEW_SPACES) ? 1 + (gint)g_list_model_get_n_items(sp->spaces)
	                              : (sp->children != NULL ? (gint)g_list_model_get_n_items(sp->children) : 0);
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(0, n - 1));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (sp->view == VIEW_SPACES && (is_enter(ch, function_key) || (!function_key && ch == ' ')))
	{
		g_autoptr(LatticeRoomListItem) item = (self->ov_sel > 0)
		                                      ? g_list_model_get_item(sp->spaces, (guint)(self->ov_sel - 1)) : NULL;

		lattice_room_list_model_set_space(self->rooms, item != NULL ? lattice_room_list_item_get_room_id(item)
		                                                            : NULL);
		self->room_sel = 0;
		lattice_tui_overlay_close(self);
	}
	else if (sp->view == VIEW_SPACES && !function_key && ch == 'b' && self->ov_sel > 0)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(sp->spaces, (guint)(self->ov_sel - 1));

		browse(self, sp, lattice_room_list_item_get_room_id(item));
	}
	else if (sp->view == VIEW_BROWSE && n > 0 && (is_enter(ch, function_key) || (!function_key && ch == 'b')))
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(sp->children, (guint)self->ov_sel);

		if (!function_key && ch == 'b' && lattice_space_child_get_is_space(child))
			browse(self, sp, lattice_space_child_get_room_id(child));
		else if (is_enter(ch, function_key))
			open_or_join(self, child);
	}
	else if (sp->view == VIEW_BROWSE && !function_key && ch == 'm' && sp->next != NULL)
	{
		g_autofree gchar *from = g_strdup(sp->next);

		lattice_app_get_space_hierarchy_async(self->app, sp->browsing, from, 50, sp->cancel, on_hierarchy,
		                                      g_object_ref(self));
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* ── commands ────────────────────────────────────────────────────────── */

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	Spaces *sp;
	g_autoptr(GError) error = NULL;
	LatticeRoomPreview *preview;

	preview = lattice_app_preview_room_finish(LATTICE_APP(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_object_unref(user_data);
		return;
	}
	self = LATTICE_TUI_BACKEND(user_data);
	sp = spaces_of(self);
	g_clear_object(&sp->preview);
	sp->preview = preview;
	if (preview == NULL)
		set_status(self, error->message);
	else
		g_clear_pointer(&self->ov_status, g_free);
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

/* /space name|id|all: the room list's space filter. */
static void
space_command(
	LatticeTuiBackend *self,
	const gchar       *argument
){
	g_autoptr(GListModel) spaces = NULL;
	g_autofree gchar *want = NULL;
	guint i;

	want = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	if (*want == '\0' || g_ascii_strcasecmp(want, "all") == 0)
	{
		lattice_room_list_model_set_space(self->rooms, NULL);
		lattice_tui_set_status(self, "All rooms");
		return;
	}
	spaces = lattice_room_list_model_list_spaces(self->rooms);
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(spaces, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), want) == 0 ||
		    g_ascii_strcasecmp(lattice_room_list_item_get_name(item), want) == 0)
		{
			lattice_room_list_model_set_space(self->rooms, lattice_room_list_item_get_room_id(item));
			self->room_sel = 0;
			lattice_tui_set_status(self, lattice_room_list_item_get_name(item));
			return;
		}
	}
	lattice_tui_set_status(self, "No such space (P lists them)");
}

/**
 * lattice_tui_spaces_command:
 * @self: the backend
 * @command: the command name
 * @argument: its argument
 *
 * /space and /preview, run by the terminal frontend.
 *
 * Returns: %TRUE if @command was one of them
 */
gboolean
lattice_tui_spaces_command(
	LatticeTuiBackend *self,
	const gchar       *command,
	const gchar       *argument
){
	Spaces *sp;

	if (g_strcmp0(command, "space") == 0)
	{
		space_command(self, argument);
		return TRUE;
	}
	if (g_strcmp0(command, "preview") != 0)
		return FALSE;
	sp = spaces_of(self);
	spaces_reset(sp);
	sp->view = VIEW_PREVIEW;
	sp->cancel = g_cancellable_new();
	sp->target = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	lattice_tui_overlay_open(self, TUI_OVERLAY_SPACES);
	set_status(self, "Loading\xe2\x80\xa6");
	lattice_app_preview_room_async(self->app, sp->target, sp->cancel, on_preview, g_object_ref(self));
	return TRUE;
}
