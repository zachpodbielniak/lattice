/* lattice-gtk-tiles.c - several rooms side by side
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The conversation area holds one or more panes, each a whole chat
 * (LatticeGtkChat: header, transcript, composer), tiled in a layout the
 * user chooses (ui.tile_layout):
 *
 *   columns  side by side             rows  one above another
 *   grid     as square as it goes     main  one large, the rest stacked beside it
 *
 * Open a room in a new pane by dragging it from the room list onto the
 * conversation area (it goes after the pane it is dropped on), or with
 * "Open in new pane" in its menu; a room that is open already gets the
 * focus instead.  The focused pane is the backend's chat (self->chat):
 * the room list, the threads pane, the keyboard and everything else act
 * on it; clicking or typing in a pane focuses it.  Each pane gets a close
 * button once there are two; only the top corners keep the window's own
 * buttons.  The splits are GtkPaned, so they can be dragged; a new layout
 * or pane shares the space evenly again.  At most LATTICE_GTK_MAX_PANES.
 *
 * Keys: Ctrl+Alt+Right / Left move the focus, Ctrl+Shift+W closes the
 * focused pane, Ctrl+Alt+L goes to the next layout; the layouts are in
 * the main menu too (app.tile-layout).
 */

#include "lattice-gtk-private.h"

#include <math.h>

static const gchar * const layouts[] = { "columns", "rows", "grid", "main", NULL };

/* The configured layout, one of layouts[]. */
static const gchar *
current_layout(
	LatticeGtkBackend *self
){
	g_autofree gchar *value = lattice_config_get_string(lattice_app_get_config(self->app), "ui.tile_layout");
	guint i;

	for (i = 0; layouts[i] != NULL; i++)
		if (g_strcmp0(value, layouts[i]) == 0)
			return layouts[i];
	return layouts[0];
}

/* A split of @a and @b; a NULL side gives the other alone. */
static GtkWidget *
paned(
	GtkOrientation  orientation,
	GtkWidget      *a,
	GtkWidget      *b
){
	GtkWidget *p;

	if (a == NULL)
		return b;
	if (b == NULL)
		return a;
	p = gtk_paned_new(orientation);
	gtk_paned_set_wide_handle(GTK_PANED(p), TRUE);
	gtk_paned_set_start_child(GTK_PANED(p), a);
	gtk_paned_set_end_child(GTK_PANED(p), b);
	/* a pane may go below its minimum (it is cut off): panes side by side
	 * never make the window wider than the screen when it is made
	 * smaller (opening one more checks it fits: pane_fits()) */
	gtk_paned_set_shrink_start_child(GTK_PANED(p), TRUE);
	gtk_paned_set_shrink_end_child(GTK_PANED(p), TRUE);
	gtk_widget_add_css_class(p, "lattice-tiles-split");
	return p;
}

/*
 * detach:
 *
 * Takes @widget out of its parent the way the parent knows of: a split
 * or a bin forgets the child (unparenting a GtkPaned's child behind its
 * back leaves it pointing at nothing, and its dispose crashes).
 */
static void
detach(
	GtkWidget *widget
){
	GtkWidget *parent = gtk_widget_get_parent(widget);

	if (parent == NULL)
		return;
	if (GTK_IS_PANED(parent))
	{
		if (gtk_paned_get_start_child(GTK_PANED(parent)) == widget)
			gtk_paned_set_start_child(GTK_PANED(parent), NULL);
		else
			gtk_paned_set_end_child(GTK_PANED(parent), NULL);
	}
	else if (ADW_IS_BIN(parent))
		adw_bin_set_child(ADW_BIN(parent), NULL);
	else
		gtk_widget_unparent(widget);
}

/* The roots of panes [from, to) in a chain along @orientation. */
static GtkWidget *
chain(
	LatticeGtkBackend *self,
	GtkOrientation     orientation,
	guint              from,
	guint              to
){
	GtkWidget *tree = NULL;
	guint i;

	/* from the end: (a | (b | (c ...))) */
	for (i = to; i > from; i--)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i - 1);

		tree = paned(orientation, chat->root, tree);
	}
	return tree;
}

/*
 * equalize:
 *
 * Every split shares its space evenly between its panes (a chain of n
 * gives its first pane 1/n, the next split the rest); the main layout's
 * first pane takes 60 %.  After the layout has a size.
 */
static void
equalize_tree(
	GtkWidget *tree,
	gboolean   main_layout
){
	GtkWidget *end;
	guint n = 1;
	gint size;

	if (!GTK_IS_PANED(tree))
		return;
	/* how many panes along this chain */
	for (end = gtk_paned_get_end_child(GTK_PANED(tree));
	     GTK_IS_PANED(end) && gtk_orientable_get_orientation(GTK_ORIENTABLE(end)) ==
	                          gtk_orientable_get_orientation(GTK_ORIENTABLE(tree));
	     end = gtk_paned_get_end_child(GTK_PANED(end)))
		n++;
	n++;
	size = (gtk_orientable_get_orientation(GTK_ORIENTABLE(tree)) == GTK_ORIENTATION_HORIZONTAL)
	       ? gtk_widget_get_width(tree) : gtk_widget_get_height(tree);
	if (size > 0)
		gtk_paned_set_position(GTK_PANED(tree), main_layout ? size * 3 / 5 : size / (gint)n);
	equalize_tree(gtk_paned_get_start_child(GTK_PANED(tree)), FALSE);
	equalize_tree(gtk_paned_get_end_child(GTK_PANED(tree)), FALSE);
}

static gboolean
equalize(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *tree = adw_bin_get_child(ADW_BIN(self->tiles));

	self->equalize_id = 0;
	equalize_tree(tree, g_strcmp0(current_layout(self), "main") == 0 && self->panes->len > 1);
	return G_SOURCE_REMOVE;
}

/*
 * decorate:
 *
 * What depends on a pane's place: the close button (with two panes or
 * more), the window's buttons (only on the top-left pane for those at
 * the start and the top-right one for those at the end, so a window has
 * one set), the room list's button (top left) and the focus mark.
 */
static void
decorate(
	LatticeGtkBackend *self,
	guint              top_left,
	guint              top_right
){
	guint i;

	for (i = 0; i < self->panes->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		gtk_widget_set_visible(chat->pane_close, self->panes->len > 1);
		adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(chat->header), i == top_left);
		adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(chat->header), i == top_right);
		if (self->panes->len > 1 && chat == self->chat)
			gtk_widget_add_css_class(chat->root, "lattice-pane-active");
		else
			gtk_widget_remove_css_class(chat->root, "lattice-pane-active");
	}
}

/*
 * lattice_gtk_tiles_relayout:
 *
 * Builds the tiles again for the panes and the layout: the panes' roots
 * leave their old splits and go into new ones.
 */
void
lattice_gtk_tiles_relayout(
	LatticeGtkBackend *self
){
	const gchar *layout = current_layout(self);
	GtkWidget *tree = NULL;
	guint n = self->panes->len;
	guint top_left = 0;
	guint top_right = 0;
	guint i;

	/* every root out of the old tree (kept alive), then the old tree goes */
	for (i = 0; i < n; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		g_object_ref(chat->root);
		detach(chat->root);
	}
	adw_bin_set_child(ADW_BIN(self->tiles), NULL);

	if (n <= 1 || g_strcmp0(layout, "columns") == 0)
	{
		tree = chain(self, GTK_ORIENTATION_HORIZONTAL, 0, n);
		top_right = n - 1;
	}
	else if (g_strcmp0(layout, "rows") == 0)
		tree = chain(self, GTK_ORIENTATION_VERTICAL, 0, n);
	else if (g_strcmp0(layout, "grid") == 0)
	{
		/* as square as it goes: rows of `cols` columns */
		guint cols = 1;
		guint row;

		while (cols * cols < n)
			cols++;
		for (row = (n + cols - 1) / cols; row > 0; row--)
		{
			guint from = (row - 1) * cols;

			tree = paned(GTK_ORIENTATION_VERTICAL, chain(self, GTK_ORIENTATION_HORIZONTAL, from, MIN(from + cols, n)),
			             tree);
		}
		top_right = MIN(cols, n) - 1;
	}
	else
	{
		/* main: the first pane, the rest stacked beside it */
		LatticeGtkChat *first = g_ptr_array_index(self->panes, 0);

		tree = paned(GTK_ORIENTATION_HORIZONTAL, first->root, chain(self, GTK_ORIENTATION_VERTICAL, 1, n));
		top_right = 1;
	}
	adw_bin_set_child(ADW_BIN(self->tiles), tree);
	for (i = 0; i < n; i++)
		g_object_unref(((LatticeGtkChat *)g_ptr_array_index(self->panes, i))->root);
	decorate(self, top_left, top_right);
	if (self->equalize_id == 0)
		self->equalize_id = g_idle_add(equalize, self);
}

/* The pane whose widgets hold @widget, or NULL. */
static LatticeGtkChat *
pane_of(
	LatticeGtkBackend *self,
	GtkWidget         *widget
){
	guint i;

	for (; widget != NULL; widget = gtk_widget_get_parent(widget))
		for (i = 0; i < self->panes->len; i++)
			if (((LatticeGtkChat *)g_ptr_array_index(self->panes, i))->root == widget)
				return g_ptr_array_index(self->panes, i);
	return NULL;
}

/* The pane showing @room_id, or NULL. */
LatticeGtkChat *
lattice_gtk_tiles_find(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	guint i;

	for (i = 0; room_id != NULL && self->panes != NULL && i < self->panes->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		if (g_strcmp0(chat->room_id, room_id) == 0)
			return chat;
	}
	return NULL;
}

/* The focus mark: on the focused pane, when there are two or more. */
static void
mark_focus(
	LatticeGtkBackend *self
){
	guint i;

	for (i = 0; i < self->panes->len; i++)
	{
		LatticeGtkChat *pane = g_ptr_array_index(self->panes, i);

		if (self->panes->len > 1 && pane == self->chat)
			gtk_widget_add_css_class(pane->root, "lattice-pane-active");
		else
			gtk_widget_remove_css_class(pane->root, "lattice-pane-active");
	}
}

/*
 * lattice_gtk_tiles_focus:
 *
 * @chat becomes the focused pane: the room list selects its room, the
 * threads pane closes if it showed another room's threads, the mark
 * moves.
 */
void
lattice_gtk_tiles_focus(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
){
	/* a pane that was closed by this very click is none any more */
	if (chat == NULL || chat == self->chat || chat->widgets_gone)
		return;
	self->chat = chat;
	lattice_gtk_threads_follow_pane(self);
	lattice_gtk_sidebar_follow_open_room(self);
	mark_focus(self);
}

/* A click or the keyboard in a pane focuses it. */
static void
on_pane_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkChat *chat = user_data;

	(void)n_press;
	(void)x;
	(void)y;
	(void)gesture;
	lattice_gtk_tiles_focus(chat->backend, chat);
}

static void
on_pane_focus_enter(
	GtkEventControllerFocus *controller,
	gpointer                 user_data
){
	LatticeGtkChat *chat = user_data;

	(void)controller;
	lattice_gtk_tiles_focus(chat->backend, chat);
}

static void
on_pane_close(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;

	(void)button;
	lattice_gtk_tiles_close(chat->backend, chat);
}

/*
 * adopt_pane:
 *
 * Makes @chat a pane: its close button, and the click and focus that
 * focus it.
 */
/*
 * pane_fits:
 *
 * Whether @n panes fit the window in the current layout, each at the
 * focused pane's minimum size, beside everything else (the room list,
 * the threads pane): opening one more must not ask for more than the
 * screen (a 1280 x 720 one has room for two side by side).
 */
static gboolean
pane_fits(
	LatticeGtkBackend *self,
	guint              n
){
	const gchar *layout = current_layout(self);
	GtkWidget *content = adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window));
	guint cols = n;
	guint rows = 1;
	gint pane_w = 0;
	gint pane_h = 0;
	gint all_w = 0;
	gint all_h = 0;
	gint tiles_w = 0;
	gint tiles_h = 0;

	if (self->chat == NULL || content == NULL || n <= 1)
		return TRUE;
	if (g_strcmp0(layout, "rows") == 0)
		cols = 1, rows = n;
	else if (g_strcmp0(layout, "grid") == 0)
	{
		cols = (guint)ceil(sqrt((gdouble)n));
		rows = (n + cols - 1) / cols;
	}
	else if (g_strcmp0(layout, "main") == 0)
		cols = 2, rows = n - 1;
	gtk_widget_measure(self->chat->root, GTK_ORIENTATION_HORIZONTAL, -1, &pane_w, NULL, NULL, NULL);
	gtk_widget_measure(self->chat->root, GTK_ORIENTATION_VERTICAL, -1, &pane_h, NULL, NULL, NULL);
	gtk_widget_measure(content, GTK_ORIENTATION_HORIZONTAL, -1, &all_w, NULL, NULL, NULL);
	gtk_widget_measure(content, GTK_ORIENTATION_VERTICAL, -1, &all_h, NULL, NULL, NULL);
	gtk_widget_measure(self->tiles, GTK_ORIENTATION_HORIZONTAL, -1, &tiles_w, NULL, NULL, NULL);
	gtk_widget_measure(self->tiles, GTK_ORIENTATION_VERTICAL, -1, &tiles_h, NULL, NULL, NULL);
	return all_w - tiles_w + (gint)cols * pane_w <= gtk_widget_get_width(self->window) &&
	       all_h - tiles_h + (gint)rows * pane_h <= gtk_widget_get_height(self->window);
}

static void
adopt_pane(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
){
	GtkGesture *click = gtk_gesture_click_new();
	GtkEventController *focus = gtk_event_controller_focus_new();

	(void)self;
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
	g_signal_connect(click, "pressed", G_CALLBACK(on_pane_pressed), chat);
	gtk_widget_add_controller(chat->root, GTK_EVENT_CONTROLLER(click));
	g_signal_connect(focus, "enter", G_CALLBACK(on_pane_focus_enter), chat);
	gtk_widget_add_controller(chat->root, focus);
	g_signal_connect(chat->pane_close, "clicked", G_CALLBACK(on_pane_close), chat);
}

/*
 * lattice_gtk_tiles_open:
 *
 * Opens @room_id in a new pane after @after (NULL: at the end), or
 * focuses the pane that shows it already.  With LATTICE_GTK_MAX_PANES
 * open, the room opens in the focused pane instead.
 *
 * Returns: (transfer none): the pane showing the room
 */
LatticeGtkChat *
lattice_gtk_tiles_open(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	LatticeGtkChat    *after
){
	LatticeGtkChat *chat = lattice_gtk_tiles_find(self, room_id);
	guint at;

	if (room_id == NULL)
		return NULL;
	if (chat != NULL)
	{
		/* the keyboard too: it decides the focus when panes come and go */
		lattice_gtk_tiles_focus(self, chat);
		lattice_gtk_composer_focus(chat);
		return chat;
	}
	/* a pane with nothing open takes the room */
	if (self->chat != NULL && self->chat->room_id == NULL)
	{
		lattice_gtk_chat_open_room(self->chat, room_id);
		lattice_gtk_sidebar_follow_open_room(self);
		return self->chat;
	}
	if (self->panes->len >= LATTICE_GTK_MAX_PANES || !pane_fits(self, self->panes->len + 1))
	{
		lattice_gtk_toast(self, self->panes->len >= LATTICE_GTK_MAX_PANES
		                        ? "That is as many panes as fit; the room opens here"
		                        : "No room for another pane at this window size; the room opens here");
		lattice_gtk_chat_open_room(self->chat, room_id);
		lattice_gtk_sidebar_follow_open_room(self);
		return self->chat;
	}
	chat = lattice_gtk_chat_new(self);
	adopt_pane(self, chat);
	at = self->panes->len;
	if (after != NULL)
	{
		guint i;

		for (i = 0; i < self->panes->len; i++)
			if (g_ptr_array_index(self->panes, i) == after)
				at = i + 1;
	}
	g_ptr_array_insert(self->panes, (gint)at, chat);
	lattice_gtk_tiles_relayout(self);
	lattice_gtk_chat_open_room(chat, room_id);
	/* the new pane is where the user looks next */
	lattice_gtk_tiles_focus(self, chat);
	lattice_gtk_composer_focus(chat);
	return chat;
}

/*
 * lattice_gtk_tiles_close:
 *
 * Closes a pane (its draft is kept, as when a room is left for another);
 * the last pane never closes.  The focus goes to its neighbour.
 */
void
lattice_gtk_tiles_close(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
){
	guint at = 0;
	guint i;
	GtkWidget *root;

	if (chat == NULL || self->panes->len <= 1)
		return;
	for (i = 0; i < self->panes->len; i++)
		if (g_ptr_array_index(self->panes, i) == chat)
			at = i;
	g_ptr_array_remove_index(self->panes, at);
	if (self->chat == chat)
		self->chat = g_ptr_array_index(self->panes, MIN(at, self->panes->len - 1));
	/* the keyboard goes to the focused pane before the closed one's
	 * widgets leave, so GTK does not hand it (and the focus) elsewhere */
	lattice_gtk_composer_focus(self->chat);
	/* its call's view goes while it is in the window, whose surface it
	 * follows; then out of the tree; its draft is saved while the widgets
	 * are there; then the widgets go, and the chat last.  GTK may hold the
	 * widgets a little longer (the click that closed the pane is still
	 * being handed on): they are not to be touched all the same */
	lattice_gtk_call_view_free(chat);
	root = g_object_ref(chat->root);
	lattice_gtk_tiles_relayout(self);
	detach(root);
	lattice_gtk_composer_unbind(chat);
	g_object_unref(root);
	chat->widgets_gone = TRUE;
	lattice_gtk_chat_free(chat);
	lattice_gtk_threads_follow_pane(self);
	lattice_gtk_sidebar_follow_open_room(self);
	mark_focus(self);
}

/*
 * lattice_gtk_tiles_drop_gone:
 *
 * Rooms that left @rooms (left, forgotten, another account): their panes
 * close, or the last pane shows nothing.
 */
void
lattice_gtk_tiles_drop_gone(
	LatticeGtkBackend    *self,
	LatticeRoomListModel *rooms
){
	g_autoptr(GPtrArray) gone = g_ptr_array_new();
	guint i;

	if (self->panes == NULL)
		return;
	for (i = 0; i < self->panes->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		if (chat->room_id != NULL && (rooms == NULL || lattice_room_list_model_lookup(rooms, chat->room_id) == NULL))
			g_ptr_array_add(gone, chat);
	}
	for (i = 0; i < gone->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(gone, i);

		if (self->panes->len > 1)
			lattice_gtk_tiles_close(self, chat);
		else
		{
			lattice_gtk_chat_open_room(chat, NULL);
			lattice_gtk_threads_follow_pane(self);
		}
	}
}

/**
 * lattice_gtk_tiles_close_all:
 * @self: the backend
 *
 * The room list is another account's now: every pane closes, the rooms both
 * accounts are in too, as a pane writes as the account it was opened with.
 */
void
lattice_gtk_tiles_close_all(
	LatticeGtkBackend *self
){
	if (self->panes == NULL)
		return;
	while (self->panes->len > 1)
		lattice_gtk_tiles_close(self, g_ptr_array_index(self->panes, self->panes->len - 1));
	if (self->panes->len > 0)
		lattice_gtk_chat_open_room(g_ptr_array_index(self->panes, 0), NULL);
	lattice_gtk_threads_reset(self);
}

/**
 * lattice_gtk_tiles_foreach:
 * @self: the backend
 * @func: called with each pane
 *
 * Every pane, the focused one included.
 */
void
lattice_gtk_tiles_foreach(
	LatticeGtkBackend *self,
	void             (*func)(LatticeGtkChat *chat)
){
	guint i;

	if (self->panes == NULL)
	{
		if (self->chat != NULL)
			func(self->chat);
		return;
	}
	for (i = 0; i < self->panes->len; i++)
		func(g_ptr_array_index(self->panes, i));
}

/* ── dropping a room on the conversation ─────────────────────────────── */

static gboolean
on_tiles_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeRoomListItem *item = g_value_get_object(value);
	GtkWidget *picked;

	(void)target;
	if (item == NULL || (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE))
		return FALSE;
	picked = gtk_widget_pick(self->tiles, x, y, GTK_PICK_DEFAULT);
	lattice_gtk_tiles_open(self, lattice_room_list_item_get_room_id(item), pane_of(self, picked));
	return TRUE;
}

/* ── actions ─────────────────────────────────────────────────────────── */

static void
on_layout_action(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autoptr(GError) error = NULL;
	const gchar *layout = g_variant_get_string(parameter, NULL);

	if (!g_strv_contains(layouts, layout))
		return;
	g_simple_action_set_state(action, g_variant_new_string(layout));
	if (!lattice_config_set_string(config, "ui.tile_layout", layout, &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	if (lattice_config_get_path(config) != NULL)
		lattice_gtk_save_config(self, NULL);
}

static void
on_layout_next(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	const gchar *now = current_layout(self);
	guint i;

	(void)action;
	(void)parameter;
	for (i = 0; layouts[i] != NULL; i++)
		if (g_strcmp0(layouts[i], now) == 0)
			break;
	/* layouts[] ends in NULL: G_N_ELEMENTS - 1 layouts */
	g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "tile-layout",
	                               g_variant_new_string(layouts[(i + 1) % (G_N_ELEMENTS(layouts) - 1)]));
}

static void
move_focus(
	LatticeGtkBackend *self,
	gint               delta
){
	guint i;
	guint n = self->panes->len;

	for (i = 0; i < n; i++)
		if (g_ptr_array_index(self->panes, i) == self->chat)
			break;
	if (n < 2 || i >= n)
		return;
	lattice_gtk_tiles_focus(self, g_ptr_array_index(self->panes, ((gint)i + delta + (gint)n) % (gint)n));
	lattice_gtk_composer_focus(self->chat);
}

static void
on_pane_next(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	(void)action;
	(void)parameter;
	move_focus(user_data, 1);
}

static void
on_pane_prev(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	(void)action;
	(void)parameter;
	move_focus(user_data, -1);
}

static void
on_pane_close_action(
	GSimpleAction *action,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	(void)action;
	(void)parameter;
	lattice_gtk_tiles_close(self, self->chat);
}

/* ui.tile_layout changed (the menu, the keys, the configuration file). */
static void
on_layout_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	GAction *action = g_action_map_lookup_action(G_ACTION_MAP(self->adw_app), "tile-layout");

	(void)config;
	(void)key;
	if (action != NULL)
		g_simple_action_set_state(G_SIMPLE_ACTION(action), g_variant_new_string(current_layout(self)));
	lattice_gtk_tiles_relayout(self);
}

/**
 * lattice_gtk_tiles_new:
 * @self: the backend
 *
 * The conversation area with the backend's first chat as its one pane,
 * the drop target, the actions and their keys.
 *
 * Returns: (transfer none): the area's widget
 */
GtkWidget *
lattice_gtk_tiles_new(
	LatticeGtkBackend *self
){
	const GActionEntry actions[] = {
		{ "tile-layout", NULL, "s", "'columns'", on_layout_action, { 0 } },
		{ "tile-layout-next", on_layout_next, NULL, NULL, NULL, { 0 } },
		{ "pane-next", on_pane_next, NULL, NULL, NULL, { 0 } },
		{ "pane-prev", on_pane_prev, NULL, NULL, NULL, { 0 } },
		{ "pane-close", on_pane_close_action, NULL, NULL, NULL, { 0 } },
	};
	static const gchar *next_accels[] = { "<Control><Alt>Right", NULL };
	static const gchar *prev_accels[] = { "<Control><Alt>Left", NULL };
	static const gchar *close_accels[] = { "<Control><Shift>w", NULL };
	static const gchar *layout_accels[] = { "<Control><Alt>l", NULL };
	GtkDropTarget *target;

	self->panes = g_ptr_array_new();
	self->tiles = adw_bin_new();
	gtk_widget_add_css_class(self->tiles, "lattice-tiles");
	g_ptr_array_add(self->panes, self->chat);
	adopt_pane(self, self->chat);
	target = gtk_drop_target_new(LATTICE_TYPE_ROOM_LIST_ITEM, GDK_ACTION_MOVE | GDK_ACTION_COPY);
	g_signal_connect(target, "drop", G_CALLBACK(on_tiles_drop), self);
	gtk_widget_add_controller(self->tiles, GTK_EVENT_CONTROLLER(target));
	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	g_simple_action_set_state(G_SIMPLE_ACTION(g_action_map_lookup_action(G_ACTION_MAP(self->adw_app), "tile-layout")),
	                          g_variant_new_string(current_layout(self)));
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.pane-next", next_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.pane-prev", prev_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.pane-close", close_accels);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.tile-layout-next", layout_accels);
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::ui.tile_layout",
	                        G_CALLBACK(on_layout_changed), self, 0);
	lattice_gtk_tiles_relayout(self);
	return self->tiles;
}

/**
 * lattice_gtk_tiles_free:
 * @self: the backend
 *
 * Every pane but the backend's chat (the caller frees that one) lets go
 * of its room and is freed.
 */
void
lattice_gtk_tiles_free(
	LatticeGtkBackend *self
){
	guint i;

	g_clear_handle_id(&self->equalize_id, g_source_remove);
	if (self->panes == NULL)
		return;
	for (i = 0; i < self->panes->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		if (chat != self->chat)
			lattice_gtk_chat_free(chat);
	}
	g_clear_pointer(&self->panes, g_ptr_array_unref);
}
