/* lattice-gtk-stickers.c - the sticker picker, inside the window
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `/sticker` and the composer's sticker button open it: an AdwDialog, so
 * it is drawn within the window whatever its size (a popover is a surface
 * of its own and may hang over the window's edge).  A search entry on
 * top, then per pack its header (lattice_gtk_emote_pack_header()) and its
 * stickers; the keys that work now at the bottom.
 *
 * What a key does is the library's to say (lattice_keymap_feed_picker()):
 * in none and emacs the search has the keyboard and typing filters; in
 * doom and vim the stickers have it, `/` goes to the search and Escape
 * comes back.  The selected sticker is marked (.lattice-sticker-selected)
 * whoever has the keyboard; the entry keeps the ones that type.
 *
 * The picker belongs to its chat: it closes when the chat shows another
 * room or goes away (lattice_gtk_stickers_close()).
 *
 * M-x sticker-picker is the library's (lattice-commands.c), in the
 * minibuffer.
 */

#include "lattice-gtk-private.h"

#include <math.h>
#include <string.h>

/* how large a sticker is drawn */
#define CELL_SIZE (64)

/* a sticker's button */
typedef struct
{
	GtkWidget      *button;
	GtkWidget      *child;     /* its GtkFlowBoxChild */
	LatticeSticker *sticker;   /* ref */
	gboolean        shown;     /* the search finds it */
} Cell;

/* a pack: its header and its stickers, hidden when the search finds none */
typedef struct
{
	GtkWidget *header;
	GtkWidget *grid;
	guint      first;          /* its cells: [first, end) */
	guint      end;
} Pack;

typedef struct
{
	LatticeGtkChat *chat;      /* NULL once closed */
	AdwDialog      *dialog;
	GtkWidget      *entry;
	GtkWidget      *scroller;
	GtkWidget      *content;
	GtkWidget      *empty;
	GtkWidget      *hints;
	GListModel     *packs;
	GArray         *cells;     /* Cell */
	GArray         *groups;    /* Pack */
	gint            selected;  /* into cells, or -1 */
} StickerView;

static void
cell_clear(
	gpointer data
){
	g_clear_object(&((Cell *)data)->sticker);
}

static void
view_free(
	gpointer data
){
	StickerView *view = data;

	g_array_unref(view->cells);
	g_array_unref(view->groups);
	g_clear_object(&view->packs);
	g_free(view);
}

static StickerView *
view_of(
	LatticeGtkChat *chat
){
	return chat != NULL && chat->sticker_dialog != NULL
	       ? g_object_get_data(G_OBJECT(chat->sticker_dialog), "lattice-sticker-view") : NULL;
}

/*
 * lattice_gtk_stickers_thumbnail:
 *
 * A sticker's image, @size pixels square whatever the image is: a
 * GtkPicture asks for its paintable's size, so it lies over a box of the
 * size wanted (an overlay costs none of its own).  @image is a local file
 * or an mxc:// one, read, fetched and decoded (at twice @size, for HiDPI)
 * off the UI thread; %NULL leaves the space empty.
 */
GtkWidget *
lattice_gtk_stickers_thumbnail(
	LatticeGtkBackend *self,
	const gchar       *image,
	gint               size
){
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *space = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *picture = gtk_picture_new();

	gtk_widget_set_size_request(space, size, size);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), space);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), picture);
	gtk_widget_set_halign(overlay, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(overlay, GTK_ALIGN_CENTER);
	if (image == NULL)
		return overlay;
	if (g_path_is_absolute(image))
		lattice_gtk_media_load_file_picture(picture, image, (guint)size * 2);
	else
		lattice_gtk_media_load_picture(self, picture, image, (guint)size, (guint)size);
	return overlay;
}

/* ── sending ─────────────────────────────────────────────────────────── */

/* "Send anyway" was the answer: the sticker that asked goes. */
static void
send_pending(
	LatticeGtkChat *chat
){
	g_autoptr(LatticeSticker) sticker = g_steal_pointer(&chat->sticker_pending);

	if (sticker != NULL)
		lattice_gtk_stickers_send(chat, sticker);
}

/*
 * lattice_gtk_stickers_send:
 *
 * Sends @sticker to @chat's room; unverified sessions there ask first,
 * any other refusal is a toast.
 */
void
lattice_gtk_stickers_send(
	LatticeGtkChat *chat,
	LatticeSticker *sticker
){
	g_autoptr(GError) error = NULL;

	if (chat->controller == NULL || lattice_chat_controller_send_sticker(chat->controller, sticker, &error))
		return;
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_set_object(&chat->sticker_pending, sticker);
		lattice_gtk_unverified_confirm(chat, error->message, send_pending);
	}
	else
		lattice_gtk_toast(chat->backend, error->message);
}

/* ── the selection ───────────────────────────────────────────────────── */

static Cell *
cell_at(
	StickerView *view,
	gint         i
){
	return i >= 0 && (guint)i < view->cells->len ? &g_array_index(view->cells, Cell, i) : NULL;
}

/* The widget with the keyboard, when it is in the picker. */
static GtkWidget *
view_focus(
	StickerView *view
){
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(view->dialog));
	GtkWidget *focus = root != NULL ? gtk_root_get_focus(root) : NULL;

	return focus != NULL && gtk_widget_is_ancestor(focus, GTK_WIDGET(view->dialog)) ? focus : NULL;
}

static gboolean
view_in_entry(
	StickerView *view
){
	GtkWidget *focus = view_focus(view);

	return focus != NULL && (focus == view->entry || gtk_widget_is_ancestor(focus, view->entry));
}

static gboolean
view_is_modal(
	StickerView *view
){
	LatticeKeymap *keymap = view->chat != NULL ? view->chat->backend->keymap : NULL;

	return keymap != NULL && lattice_keymap_is_modal(keymap);
}

/* Where @cell is in the scrolled content; FALSE before it is laid out. */
static gboolean
cell_bounds(
	StickerView     *view,
	Cell            *cell,
	graphene_rect_t *bounds
){
	return gtk_widget_compute_bounds(cell->button, view->content, bounds) && bounds->size.height > 0;
}

/* Marks cell @i (-1: none), scrolls it into view and, while the stickers
 * have the keyboard, hands it over. */
static void
select_cell(
	StickerView *view,
	gint         i
){
	Cell *cell = cell_at(view, view->selected);
	graphene_rect_t at;

	if (cell != NULL)
		gtk_widget_remove_css_class(cell->button, "lattice-sticker-selected");
	view->selected = i;
	cell = cell_at(view, i);
	if (cell == NULL)
		return;
	gtk_widget_add_css_class(cell->button, "lattice-sticker-selected");
	if (view_is_modal(view) && !view_in_entry(view))
		gtk_widget_grab_focus(cell->button);
	if (cell_bounds(view, cell, &at))
		gtk_adjustment_clamp_page(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller)),
		                          at.origin.y - 6, at.origin.y + at.size.height + 6);
}

/* The next shown cell from @from in steps of @step, or -1. */
static gint
next_shown(
	StickerView *view,
	gint         from,
	gint         step
){
	gint i;

	for (i = from; i >= 0 && (guint)i < view->cells->len; i += step)
		if (g_array_index(view->cells, Cell, i).shown)
			return i;
	return -1;
}

/*
 * move_rows:
 *
 * Up (@dir -1) or down (@dir 1) by about @distance pixels, a row at
 * least, across packs: of the rows that way the one nearest to the
 * distance, and in it the sticker nearest to the selected one's column.
 */
static void
move_rows(
	StickerView *view,
	gint         dir,
	gdouble      distance
){
	Cell *from = cell_at(view, view->selected);
	graphene_rect_t start;
	gdouble best_y = 0;
	gdouble best_x = 0;
	gint best = -1;
	guint i;

	if (from == NULL || !cell_bounds(view, from, &start))
	{
		/* not laid out yet: a step along the list still moves */
		gint next = next_shown(view, view->selected + dir, dir);

		if (next >= 0)
			select_cell(view, next);
		return;
	}
	for (i = 0; i < view->cells->len; i++)
	{
		Cell *cell = &g_array_index(view->cells, Cell, i);
		graphene_rect_t at;
		gdouble ahead;
		gdouble dy;
		gdouble dx;

		if (!cell->shown || !cell_bounds(view, cell, &at))
			continue;
		ahead = (at.origin.y - start.origin.y) * dir;
		if (ahead < 1)
			continue;
		dy = fabs(ahead - distance);
		dx = fabs(at.origin.x - start.origin.x);
		if (best < 0 || dy < best_y - 0.5 || (dy < best_y + 0.5 && dx < best_x))
		{
			best = (gint)i;
			best_y = dy;
			best_x = dx;
		}
	}
	if (best >= 0)
		select_cell(view, best);
}

static void
move_to_end(
	StickerView *view,
	gboolean     last
){
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller));

	select_cell(view, next_shown(view, last ? (gint)view->cells->len - 1 : 0, last ? -1 : 1));
	/* the first one with its pack's header */
	if (!last)
		gtk_adjustment_set_value(adj, gtk_adjustment_get_lower(adj));
}

/* ── the content ─────────────────────────────────────────────────────── */

/* The keys that work now, under the grid. */
static void
draw_hints(
	StickerView *view
){
	LatticeKeymap *keymap = view->chat != NULL ? view->chat->backend->keymap : NULL;
	g_autoptr(GPtrArray) hints = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	guint i;

	if (keymap == NULL || lattice_gtk_is_touch())
		return;
	hints = lattice_keymap_get_picker_hints(keymap, !view_is_modal(view) || view_in_entry(view));
	for (i = 0; i < hints->len; i++)
	{
		LatticeKeyHint *hint = g_ptr_array_index(hints, i);
		g_autofree gchar *key = g_markup_escape_text(lattice_key_hint_get_key(hint), -1);
		g_autofree gchar *what = g_markup_escape_text(lattice_key_hint_get_description(hint), -1);

		g_string_append_printf(text, "%s<b>%s</b>\xc2\xa0%s", i > 0 ? "   " : "", key, what);
	}
	gtk_label_set_markup(GTK_LABEL(view->hints), text->str);
}

/*
 * apply_search:
 *
 * Shows what the entry's text finds (the library searches) and hides the
 * rest, and the packs with nothing left; the first one found is selected.
 */
static void
apply_search(
	StickerView *view
){
	g_autoptr(GHashTable) found = NULL;
	LatticeStickerStore *store;
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(view->entry));
	gboolean any = FALSE;
	guint i;
	guint j;

	if (view->chat == NULL)
		return;
	if (*text != '\0')
	{
		g_autoptr(GListModel) list = lattice_sticker_packs_search(view->packs, text, LATTICE_STICKER_USAGE_STICKER,
		                                                         view->cells->len + 1);

		found = g_hash_table_new(NULL, NULL);
		for (i = 0; i < g_list_model_get_n_items(list); i++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(list, i);

			/* the packs hold it: only its address is kept */
			g_hash_table_add(found, sticker);
		}
	}
	for (i = 0; i < view->groups->len; i++)
	{
		Pack *pack = &g_array_index(view->groups, Pack, i);
		gboolean some = FALSE;

		for (j = pack->first; j < pack->end; j++)
		{
			Cell *cell = &g_array_index(view->cells, Cell, j);

			cell->shown = found == NULL || g_hash_table_contains(found, cell->sticker);
			gtk_widget_set_visible(cell->child, cell->shown);
			some = some || cell->shown;
		}
		gtk_widget_set_visible(pack->grid, some);
		gtk_widget_set_visible(pack->header, some || found == NULL);
		any = any || some;
	}
	store = lattice_app_get_stickers(view->chat->backend->app);
	gtk_label_set_text(GTK_LABEL(view->empty),
	                   found != NULL && view->cells->len > 0 ? "No sticker matches."
	                   : lattice_sticker_store_is_loaded(store)
	                   ? "No sticker packs yet.\nImport one into ~/.local/share/lattice/stickers."
	                   : "Loading sticker packs\xe2\x80\xa6");
	gtk_widget_set_visible(view->empty, !any);
	move_to_end(view, FALSE);
}

static void
on_cell_clicked(
	GtkButton *button,
	gpointer   user_data
){
	StickerView *view = user_data;
	g_autoptr(LatticeSticker) sticker = NULL;
	LatticeGtkChat *chat = view->chat;

	sticker = g_object_ref(g_object_get_data(G_OBJECT(button), "lattice-sticker"));
	if (chat == NULL)
		return;
	adw_dialog_close(view->dialog);
	lattice_gtk_stickers_send(chat, sticker);
}

/*
 * fill:
 *
 * The packs of the room (lattice_app_get_sticker_packs(): the local ones
 * and the account's from the server), a button per sticker; the images
 * are read, fetched (mxc:// only) and decoded off the UI thread.
 */
static void
fill(
	StickerView *view
){
	LatticeGtkChat *chat = view->chat;
	GtkWidget *child;
	guint i;
	guint j;

	view->selected = -1;
	g_array_set_size(view->cells, 0);
	g_array_set_size(view->groups, 0);
	while ((child = gtk_widget_get_first_child(view->content)) != NULL)
		gtk_box_remove(GTK_BOX(view->content), child);
	g_clear_object(&view->packs);
	view->packs = lattice_app_get_sticker_packs(chat->backend->app, chat->room_id, LATTICE_STICKER_USAGE_STICKER);
	for (i = 0; i < g_list_model_get_n_items(view->packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(view->packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
		Pack group;

		group.header = lattice_gtk_emote_pack_header(chat, pack);
		group.first = view->cells->len;
		gtk_box_append(GTK_BOX(view->content), group.header);
		group.grid = gtk_flow_box_new();
		gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(group.grid), GTK_SELECTION_NONE);
		gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(group.grid), TRUE);
		gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(group.grid), 3);
		gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(group.grid), 12);
		gtk_widget_set_valign(group.grid, GTK_ALIGN_START);
		for (j = 0; j < g_list_model_get_n_items(stickers); j++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, j);
			const gchar *name = lattice_sticker_get_shortcode(sticker);
			const gchar *path = lattice_sticker_get_path(sticker);
			Cell cell;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_STICKER) == 0)
				continue;
			cell.button = gtk_button_new();
			gtk_button_set_child(GTK_BUTTON(cell.button),
			                     lattice_gtk_stickers_thumbnail(chat->backend, path != NULL
			                                                    ? path : lattice_sticker_get_url(sticker), CELL_SIZE));
			gtk_widget_add_css_class(cell.button, "flat");
			gtk_widget_add_css_class(cell.button, "lattice-sticker-cell");
			gtk_widget_set_tooltip_text(cell.button, name);
			gtk_accessible_update_property(GTK_ACCESSIBLE(cell.button), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
			g_object_set_data_full(G_OBJECT(cell.button), "lattice-sticker", g_object_ref(sticker), g_object_unref);
			g_signal_connect(cell.button, "clicked", G_CALLBACK(on_cell_clicked), view);
			gtk_flow_box_append(GTK_FLOW_BOX(group.grid), cell.button);
			/* the button takes the keyboard, not the flow box's own wrapper */
			cell.child = gtk_widget_get_parent(cell.button);
			gtk_widget_set_focusable(cell.child, FALSE);
			cell.sticker = g_steal_pointer(&sticker);
			cell.shown = TRUE;
			g_array_append_val(view->cells, cell);
		}
		group.end = view->cells->len;
		gtk_box_append(GTK_BOX(view->content), group.grid);
		g_array_append_val(view->groups, group);
	}
	apply_search(view);
}

/* The local packs were read (again): the open picker shows them. */
static void
on_packs_loaded(
	AdwDialog           *dialog,
	LatticeStickerStore *store
){
	StickerView *view = g_object_get_data(G_OBJECT(dialog), "lattice-sticker-view");

	(void)store;
	if (view != NULL && view->chat != NULL)
		fill(view);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* @text into the search, from wherever the keyboard is. */
static void
type_into_search(
	StickerView *view,
	const gchar *text
){
	gint at = gtk_editable_get_position(GTK_EDITABLE(view->entry));

	gtk_widget_grab_focus(view->entry);
	gtk_editable_insert_text(GTK_EDITABLE(view->entry), text, -1, &at);
	gtk_editable_set_position(GTK_EDITABLE(view->entry), at);
}

/*
 * view_key:
 *
 * One key (its canonical name), as the library says.  Returns whether it
 * was taken; what is not goes on to the widget with the keyboard.
 */
static gboolean
view_key(
	StickerView *view,
	const gchar *key
){
	GtkWidget *focus = view_focus(view);
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(view->scroller));
	gdouble page = gtk_adjustment_get_page_size(adj);
	gboolean typing = !view_is_modal(view) || view_in_entry(view);
	LatticePickerAction action;
	Cell *cell;
	guint i;

	if (view->chat == NULL || view->chat->backend->keymap == NULL || key == NULL)
		return FALSE;
	/* Tab reached another button (a sticker, a pack's Publish): the keys
	 * that press it are its own */
	if (focus != NULL && GTK_IS_BUTTON(focus))
	{
		gboolean is_cell = FALSE;

		for (i = 0; i < view->cells->len; i++)
			if (g_array_index(view->cells, Cell, i).button == focus)
			{
				is_cell = TRUE;
				if ((gint)i != view->selected)
					select_cell(view, (gint)i);
			}
		if (!is_cell && (strcmp(key, "RET") == 0 || strcmp(key, "SPC") == 0))
			return FALSE;
	}
	action = lattice_keymap_feed_picker(view->chat->backend->keymap, key, typing);
	switch (action)
	{
	case LATTICE_PICKER_PENDING:
		return TRUE;
	case LATTICE_PICKER_LEFT:
	case LATTICE_PICKER_RIGHT:
	{
		gint step = action == LATTICE_PICKER_LEFT ? -1 : 1;
		gint next = next_shown(view, view->selected + step, step);

		if (next >= 0)
			select_cell(view, next);
		return TRUE;
	}
	case LATTICE_PICKER_UP:
		move_rows(view, -1, 0);
		return TRUE;
	case LATTICE_PICKER_DOWN:
		move_rows(view, 1, 0);
		return TRUE;
	case LATTICE_PICKER_HALF_PAGE_UP:
		move_rows(view, -1, page / 2);
		return TRUE;
	case LATTICE_PICKER_HALF_PAGE_DOWN:
		move_rows(view, 1, page / 2);
		return TRUE;
	case LATTICE_PICKER_PAGE_UP:
		move_rows(view, -1, page);
		return TRUE;
	case LATTICE_PICKER_PAGE_DOWN:
		move_rows(view, 1, page);
		return TRUE;
	case LATTICE_PICKER_FIRST:
		move_to_end(view, FALSE);
		return TRUE;
	case LATTICE_PICKER_LAST:
		move_to_end(view, TRUE);
		return TRUE;
	case LATTICE_PICKER_CHOOSE:
		cell = cell_at(view, view->selected);
		if (cell != NULL && cell->shown)
			on_cell_clicked(GTK_BUTTON(cell->button), view);
		return TRUE;
	case LATTICE_PICKER_SEARCH:
		gtk_widget_grab_focus(view->entry);
		return TRUE;
	case LATTICE_PICKER_BROWSE:
		cell = cell_at(view, view->selected);
		gtk_widget_grab_focus(cell != NULL ? cell->button : view->scroller);
		return TRUE;
	case LATTICE_PICKER_CLOSE:
		adw_dialog_close(view->dialog);
		return TRUE;
	case LATTICE_PICKER_PASS:
	default:
		break;
	}
	/* none and emacs: a letter typed on a button still searches */
	if (typing && !view_in_entry(view) && g_utf8_strlen(key, -1) == 1)
	{
		type_into_search(view, key);
		return TRUE;
	}
	return FALSE;
}

static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	g_autofree gchar *key = lattice_gtk_key_name(keyval, state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK |
	                                                              GDK_SUPER_MASK));

	(void)controller;
	(void)keycode;
	return view_key(user_data, key);
}

/*
 * lattice_gtk_stickers_feed_name:
 *
 * make gui-smoke's keys (canonical names) while the picker is open: a
 * letter for the search is typed into it, as GTK does with a real one.
 * Returns FALSE when no picker is open.
 */
gboolean
lattice_gtk_stickers_feed_name(
	LatticeGtkChat *chat,
	const gchar    *key
){
	StickerView *view = view_of(chat);

	if (view == NULL)
		return FALSE;
	if (!view_key(view, key) && view_in_entry(view) && g_utf8_strlen(key, -1) == 1)
		type_into_search(view, key);
	return TRUE;
}

/*
 * lattice_gtk_stickers_describe:
 *
 * What the open picker shows, for make gui-smoke, or NULL: how many
 * stickers, which is selected, who has the keyboard, and whether all of
 * it is within the window.
 */
gchar *
lattice_gtk_stickers_describe(
	LatticeGtkChat *chat
){
	StickerView *view = view_of(chat);
	GtkWidget *window;
	Cell *cell;
	graphene_rect_t at;
	gboolean inside;
	guint shown = 0;
	guint i;

	if (view == NULL)
		return NULL;
	for (i = 0; i < view->cells->len; i++)
		shown += g_array_index(view->cells, Cell, i).shown ? 1 : 0;
	cell = cell_at(view, view->selected);
	window = chat->backend->window;
	inside = gtk_widget_compute_bounds(gtk_widget_get_parent(view->scroller), window, &at) && at.size.width > 0 &&
	         at.origin.x >= 0 && at.origin.y >= 0 && at.origin.x + at.size.width <= gtk_widget_get_width(window) &&
	         at.origin.y + at.size.height <= gtk_widget_get_height(window);
	return g_strdup_printf("%u stickers, selected %s, search \"%s\", keyboard in the %s, %s the window", shown,
	                       cell != NULL ? lattice_sticker_get_shortcode(cell->sticker) : "none",
	                       gtk_editable_get_text(GTK_EDITABLE(view->entry)),
	                       view_in_entry(view) ? "search" : "stickers", inside ? "inside" : "outside");
}

/* ── opening and closing ─────────────────────────────────────────────── */

/* The dialog is closing: the composer has the keyboard again. */
static void
on_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	StickerView *view = user_data;
	LatticeGtkChat *chat = view->chat;

	view->chat = NULL;
	if (chat == NULL)
		return;
	if (chat->sticker_dialog == dialog)
		g_clear_weak_pointer(&chat->sticker_dialog);
	if (chat->room_id != NULL && !lattice_gtk_is_locked(chat->backend))
		lattice_gtk_composer_focus(chat);
}

/*
 * lattice_gtk_stickers_close:
 *
 * The chat shows another room, or goes: its picker closes at once, and
 * the widgets that point at the chat with it.
 */
void
lattice_gtk_stickers_close(
	LatticeGtkChat *chat
){
	StickerView *view = view_of(chat);
	AdwDialog *dialog = chat->sticker_dialog;

	g_clear_object(&chat->sticker_pending);
	if (dialog == NULL)
		return;
	g_clear_weak_pointer(&chat->sticker_dialog);
	if (view != NULL)
		view->chat = NULL;
	if (chat->widgets_gone)
		return;
	g_object_ref(dialog);
	adw_dialog_force_close(dialog);
	adw_dialog_set_child(dialog, NULL);
	g_object_unref(dialog);
}

/*
 * lattice_gtk_stickers_open:
 *
 * The picker for @chat's room, over the window.
 */
void
lattice_gtk_stickers_open(
	LatticeGtkChat *chat
){
	StickerView *view;
	GtkWidget *toolbar;
	GtkWidget *header;
	GtkWidget *box;
	GtkEventController *keys;
	GtkEventController *focus;
	Cell *first;

	if (chat->room_id == NULL || chat->sticker_dialog != NULL)
		return;
	view = g_new0(StickerView, 1);
	view->chat = chat;
	view->selected = -1;
	view->cells = g_array_new(FALSE, FALSE, sizeof(Cell));
	g_array_set_clear_func(view->cells, cell_clear);
	view->groups = g_array_new(FALSE, FALSE, sizeof(Pack));
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Stickers");
	adw_dialog_set_content_width(view->dialog, 520);
	adw_dialog_set_content_height(view->dialog, 520);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-sticker-view", view, view_free);
	g_set_weak_pointer(&chat->sticker_dialog, view->dialog);

	/* the search in the header, the packs under it, the keys at the bottom */
	view->entry = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(view->entry), "Search stickers");
	gtk_widget_set_hexpand(view->entry, TRUE);
	/* at once: ::search-changed comes later, over a key pressed since */
	g_signal_connect_swapped(view->entry, "changed", G_CALLBACK(apply_search), view);
	header = adw_header_bar_new();
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), view->entry);
	view->content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_start(view->content, 12);
	gtk_widget_set_margin_end(view->content, 12);
	gtk_widget_set_margin_top(view->content, 6);
	gtk_widget_set_margin_bottom(view->content, 12);
	view->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(view->scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(view->scroller), view->content);
	gtk_widget_set_vexpand(view->scroller, TRUE);
	gtk_widget_set_focusable(view->scroller, TRUE);
	view->empty = gtk_label_new(NULL);
	gtk_label_set_justify(GTK_LABEL(view->empty), GTK_JUSTIFY_CENTER);
	gtk_label_set_wrap(GTK_LABEL(view->empty), TRUE);
	gtk_widget_add_css_class(view->empty, "dim-label");
	gtk_widget_set_margin_top(view->empty, 24);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(box), view->empty);
	gtk_box_append(GTK_BOX(box), view->scroller);
	view->hints = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(view->hints), TRUE);
	gtk_label_set_justify(GTK_LABEL(view->hints), GTK_JUSTIFY_CENTER);
	gtk_widget_add_css_class(view->hints, "dim-label");
	gtk_widget_add_css_class(view->hints, "caption");
	gtk_widget_set_margin_top(view->hints, 6);
	gtk_widget_set_margin_bottom(view->hints, 6);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
	adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(toolbar), view->hints);
	adw_dialog_set_child(view->dialog, toolbar);

	/* before the entry and the buttons see them */
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), view);
	gtk_widget_add_controller(GTK_WIDGET(view->dialog), keys);
	focus = gtk_event_controller_focus_new();
	g_signal_connect_swapped(focus, "enter", G_CALLBACK(draw_hints), view);
	g_signal_connect_swapped(focus, "leave", G_CALLBACK(draw_hints), view);
	gtk_widget_add_controller(view->entry, focus);
	g_signal_connect(view->dialog, "closed", G_CALLBACK(on_closed), view);
	g_signal_connect_object(lattice_app_get_stickers(chat->backend->app), "loaded", G_CALLBACK(on_packs_loaded),
	                        view->dialog, G_CONNECT_SWAPPED);

	if (chat->backend->keymap != NULL)
		lattice_keymap_reset(chat->backend->keymap);
	fill(view);
	draw_hints(view);
	/* doom and vim start on the stickers, the others in the search; a
	 * phone on the stickers, which its keyboard would cover */
	first = cell_at(view, view->selected);
	adw_dialog_set_focus(view->dialog, !view_is_modal(view) && !lattice_gtk_is_touch() ? view->entry
	                                   : first != NULL ? first->button : view->scroller);
	adw_dialog_present(view->dialog, chat->backend->window);
}
