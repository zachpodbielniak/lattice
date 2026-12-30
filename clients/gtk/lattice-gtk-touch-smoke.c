/* lattice-gtk-touch-smoke.c - what a finger did, for make gui-smoke
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With LATTICE_GUI_SMOKE_TOUCH=1 the window says, whenever it changes,
 *
 *   gui-smoke: at NAME X,Y      where things are, for tests/gi/real-touch.py
 *                               to put its finger on ("message", "link",
 *                               "reaction", "picture", "composer", "search",
 *                               "open-room", "square": of a game's board,
 *                               "[Copy_text]": a button of an open menu, of
 *                               the text bar, a prompt or a video's card)
 *   gui-smoke: touch: ...       what is on show: the room list or the room,
 *                               a menu, the text bar, a dialog, what is
 *                               selected, what the composer holds, whether
 *                               the transcript is at its end, a prompt, how
 *                               many windows there are
 *
 * and F9 and F10 make it believe that the on-screen keyboard came and went,
 * so the test drives real touches by name and reads what came of them.
 */

#include "lattice-gtk-private.h"

#include <string.h>

typedef struct
{
	LatticeGtkBackend *backend;
	GString           *places;
	GString           *menu;       /* labels of an open menu */
	GString           *bar;
	GString           *tip;
	GString           *selected;
	GString           *other;
	gchar             *last_places;
	gchar             *last_state;
} Look;

static void (*popover_show)(GtkWidget *widget) = NULL;

/*
 * show_without_grab:
 *
 * A menu asks the compositor for a grab, so that a touch outside closes
 * it.  Asked for with the serial of a touch, the headless mutter crashes
 * (51.2, meta_wayland_xdg_popup_apply_state()), so in this test menus open
 * without; Back and their entries close them.
 */
static void
show_without_grab(
	GtkWidget *widget
){
	gtk_popover_set_autohide(GTK_POPOVER(widget), FALSE);
	popover_show(widget);
}

/* "at NAME X,Y", @x and @y (of @widget) in the window's coordinates */
static void
place(
	Look        *look,
	const gchar *name,
	GtkWidget   *widget,
	gdouble      x,
	gdouble      y
){
	GtkNative *native = gtk_widget_get_native(widget);
	graphene_point_t in = GRAPHENE_POINT_INIT((gfloat)x, (gfloat)y);
	graphene_point_t out;
	gdouble px = 0.0;
	gdouble py = 0.0;
	gdouble nx;
	gdouble ny;

	if (native == NULL || !gtk_widget_compute_point(widget, GTK_WIDGET(native), &in, &out))
		return;
	gtk_native_get_surface_transform(native, &nx, &ny);
	/* a popover is a surface of its own, placed on the window's */
	if (GTK_IS_POPOVER(native))
	{
		GtkNative *window = GTK_NATIVE(look->backend->window);
		gdouble wx;
		gdouble wy;

		px = gdk_popup_get_position_x(GDK_POPUP(gtk_native_get_surface(native)));
		py = gdk_popup_get_position_y(GDK_POPUP(gtk_native_get_surface(native)));
		gtk_native_get_surface_transform(window, &wx, &wy);
		px -= wx;
		py -= wy;
	}
	else
		nx = ny = 0.0;
	g_string_append_printf(look->places, "gui-smoke: at %s %d,%d\n", name, (gint)(out.x + nx + px), (gint)(out.y + ny + py));
}

/* Whether the middle of @widget is in sight in the transcript. */
static gboolean
in_sight(
	Look      *look,
	GtkWidget *widget
){
	GtkWidget *scroller = look->backend->chat->scroller;
	graphene_rect_t at;

	return gtk_widget_compute_bounds(widget, scroller, &at) && at.origin.y > 0 &&
	       at.origin.y + at.size.height < gtk_widget_get_height(scroller) - 60;
}

static void
look_at_label(
	Look      *look,
	GtkWidget *label
){
	gint start;
	gint end;
	gdouble x;
	gdouble y;

	if (gtk_label_get_selection_bounds(GTK_LABEL(label), &start, &end))
	{
		const gchar *text = gtk_label_get_text(GTK_LABEL(label));
		g_autofree gchar *part = g_utf8_substring(text, start, end);

		g_string_append_printf(look->selected, "%s", part);
	}
	if (!gtk_widget_has_css_class(label, "lattice-body") ||
	    !gtk_widget_is_ancestor(label, look->backend->chat->scroller) || !in_sight(look, label))
		return;
	place(look, "message", label, 12, 8);
	/* the first place of the label that has a link */
	for (y = 8; y < gtk_widget_get_height(label); y += 12)
		for (x = 4; x < gtk_widget_get_width(label); x += 8)
		{
			g_autofree gchar *uri = lattice_gtk_touch_link_at(label, x, y);

			if (uri != NULL)
			{
				place(look, "link", label, x + 4, y);
				return;
			}
		}
}

static void
look_at(
	Look      *look,
	GtkWidget *widget,
	GString   *labels
){
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget) || !gtk_widget_get_child_visible(widget))
		return;
	if (GTK_IS_POPOVER(widget))
		labels = gtk_widget_has_css_class(widget, "lattice-text-bar") ? look->bar
		         : gtk_widget_has_css_class(widget, "lattice-touch-tip") ? look->tip : look->menu;
	/* it has icons only: named here, so that it is seen */
	if (GTK_IS_POPOVER(widget) && gtk_widget_has_css_class(widget, "touch-selection"))
		g_string_append(look->menu, "[GTK's own]");
	/* their buttons are places too, and what they say is no state */
	if (widget == look->backend->mb_buttons || widget == look->backend->chat->pill ||
	    gtk_widget_has_css_class(widget, "lattice-video-card"))
		labels = look->other;
	if (GTK_IS_LABEL(widget))
	{
		if (labels != NULL)
			g_string_append_printf(labels, "[%s]", gtk_label_get_text(GTK_LABEL(widget)));
		look_at_label(look, widget);
	}
	else if (GTK_IS_TEXT(widget) && gtk_editable_get_selection_bounds(GTK_EDITABLE(widget), NULL, NULL))
	{
		gint start;
		gint end;
		g_autofree gchar *part = NULL;

		gtk_editable_get_selection_bounds(GTK_EDITABLE(widget), &start, &end);
		part = gtk_editable_get_chars(GTK_EDITABLE(widget), start, end);
		g_string_append(look->selected, part);
	}
	else if (GTK_IS_TEXT_VIEW(widget))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(widget));
		GtkTextIter start;
		GtkTextIter end;

		if (gtk_text_buffer_get_selection_bounds(buffer, &start, &end))
		{
			g_autofree gchar *part = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);

			g_string_append(look->selected, part);
		}
		if (widget != GTK_WIDGET(look->backend->chat->text))
			place(look, "text", widget, 40, 24);
	}
	else if (GTK_IS_BUTTON(widget) && labels != NULL)
	{
		/* by its words, for the driver: "[Copy text]" is one name */
		GString *mine = g_string_new(NULL);
		gchar *p;

		for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
			look_at(look, child, mine);
		g_string_append(labels, mine->str);
		for (p = mine->str; *p != '\0'; p++)
			if (*p == ' ')
				*p = '_';
		if (mine->len > 0)
			place(look, mine->str, widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
		g_string_free(mine, TRUE);
		return;
	}
	if (gtk_widget_has_css_class(widget, "lattice-reaction") && in_sight(look, widget) && GTK_IS_BUTTON(widget) &&
	    g_object_get_data(G_OBJECT(widget), "lattice-key") != NULL)
		place(look, "reaction", widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
	if (GTK_IS_PICTURE(widget) && gtk_widget_is_ancestor(widget, look->backend->chat->scroller) &&
	    in_sight(look, widget))
		place(look, "picture", widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
	if ((gtk_widget_has_css_class(widget, "lattice-sea-cell") || gtk_widget_has_css_class(widget, "lattice-chess-square")) &&
	    GTK_IS_BUTTON(widget) && in_sight(look, widget))
		place(look, "square", widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
	if (gtk_widget_has_css_class(widget, "lattice-room-row") &&
	    g_strcmp0(g_object_get_data(G_OBJECT(widget), "lattice-room-id"), look->backend->chat->room_id) == 0)
		place(look, "open-room", widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
	if (gtk_widget_has_css_class(widget, "lattice-room-row") &&
	    g_strcmp0(g_object_get_data(G_OBJECT(widget), "lattice-room-id"), look->backend->chat->room_id) != 0)
		place(look, "other-room", widget, gtk_widget_get_width(widget) / 2, gtk_widget_get_height(widget) / 2);
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		look_at(look, child, labels);
}

static gboolean
on_look(
	gpointer user_data
){
	Look *look = user_data;
	LatticeGtkBackend *self = look->backend;
	GtkAdjustment *adj;
	AdwDialog *dialog;
	GtkWidget *focus;
	g_autofree gchar *composer = NULL;
	g_autofree gchar *state = NULL;
	gint from_end;

	if (self->closing || self->window == NULL || self->chat == NULL)
	{
		g_string_free(look->places, TRUE);
		g_string_free(look->menu, TRUE);
		g_string_free(look->bar, TRUE);
		g_string_free(look->tip, TRUE);
		g_string_free(look->selected, TRUE);
		g_string_free(look->other, TRUE);
		g_free(look->last_places);
		g_free(look->last_state);
		g_free(look);
		return G_SOURCE_REMOVE;
	}
	g_string_truncate(look->places, 0);
	g_string_truncate(look->menu, 0);
	g_string_truncate(look->bar, 0);
	g_string_truncate(look->tip, 0);
	g_string_truncate(look->selected, 0);
	g_string_truncate(look->other, 0);
	look_at(look, self->window, NULL);
	if (gtk_widget_get_mapped(GTK_WIDGET(self->chat->text)))
		place(look, "composer", GTK_WIDGET(self->chat->text), 14, gtk_widget_get_height(GTK_WIDGET(self->chat->text)) / 2);
	if (gtk_widget_get_mapped(GTK_WIDGET(self->chat->text)))
	{
		GtkTextIter cursor;
		GdkRectangle at;
		gint x;
		gint y;

		/* the drop that hangs under it, for a finger */
		gtk_text_buffer_get_iter_at_mark(self->chat->buffer, &cursor, gtk_text_buffer_get_insert(self->chat->buffer));
		gtk_text_view_get_iter_location(self->chat->text, &cursor, &at);
		gtk_text_view_buffer_to_window_coords(self->chat->text, GTK_TEXT_WINDOW_WIDGET, at.x, at.y + at.height, &x, &y);
		place(look, "handle", GTK_WIDGET(self->chat->text), x, y + 6);
	}
	if (gtk_widget_get_mapped(self->room_search))
		place(look, "search", self->room_search, gtk_widget_get_width(self->room_search) / 2,
		      gtk_widget_get_height(self->room_search) / 2);
	if (gtk_widget_get_mapped(self->chat->sidebar_button))
		place(look, "rooms", self->chat->sidebar_button, gtk_widget_get_width(self->chat->sidebar_button) / 2,
		      gtk_widget_get_height(self->chat->sidebar_button) / 2);
	adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller));
	from_end = (gint)(gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) - gtk_adjustment_get_value(adj));
	dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	focus = gtk_root_get_focus(GTK_ROOT(self->window));
	composer = lattice_gtk_composer_get_text(self->chat);
	state = g_strdup_printf("gui-smoke: touch: %s, transcript %s, menu %s, bar %s, tip %s, selected \"%s\", composer \"%s\","
	                        " typing %s, dialog \"%s\", prompt \"%s\", side pane %s, windows %u",
	                        adw_overlay_split_view_get_collapsed(self->split) &&
	                        adw_overlay_split_view_get_show_sidebar(self->split) ? "room list" : "room",
	                        from_end < 40 ? "at its end" : "scrolled up",
	                        look->menu->len > 0 ? look->menu->str : "none", look->bar->len > 0 ? look->bar->str : "none",
	                        look->tip->len > 0 ? look->tip->str : "none", look->selected->str, composer,
	                        focus == GTK_WIDGET(self->chat->text) ? "in the composer"
	                        : focus != NULL && (GTK_IS_TEXT(focus) || GTK_IS_TEXT_VIEW(focus)) ? "elsewhere" : "nowhere",
	                        dialog != NULL ? adw_dialog_get_title(dialog) : "",
	                        self->minibuffer != NULL &&
	                        lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT
	                        ? lattice_minibuffer_get_prompt(self->minibuffer) : "",
	                        lattice_gtk_threads_showing(self) ? "open" : "closed",
	                        g_list_model_get_n_items(gtk_window_get_toplevels()));
	if (g_strcmp0(look->places->str, look->last_places) != 0)
	{
		g_free(look->last_places);
		look->last_places = g_strdup(look->places->str);
		g_print("gui-smoke: places\n%sgui-smoke: placed\n", look->places->str);
	}
	if (g_strcmp0(state, look->last_state) != 0)
	{
		g_free(look->last_state);
		look->last_state = g_steal_pointer(&state);
		g_print("%s\n", look->last_state);
	}
	return G_SOURCE_CONTINUE;
}

/* F9: the on-screen keyboard comes; F10: it goes. */
static gboolean
on_smoke_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	(void)controller;
	(void)keycode;
	(void)state;
	if (keyval != GDK_KEY_F9 && keyval != GDK_KEY_F10)
		return GDK_EVENT_PROPAGATE;
	lattice_gtk_touch_pretend_keyboard(user_data, keyval == GDK_KEY_F9 ? 300 : 0);
	return GDK_EVENT_STOP;
}

/**
 * lattice_gtk_touch_smoke:
 * @self: the backend, its window on show
 *
 * Starts saying what is where and what a touch did (see the top of this
 * file), with LATTICE_GUI_SMOKE_TOUCH=1.
 */
void
lattice_gtk_touch_smoke(
	LatticeGtkBackend *self
){
	Look *look;
	GtkEventController *keys;

	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TOUCH"), "1") != 0)
		return;
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_smoke_key), self);
	gtk_widget_add_controller(self->window, keys);
	{
		GtkWidgetClass *popovers = GTK_WIDGET_CLASS(g_type_class_ref(GTK_TYPE_POPOVER));

		popover_show = popovers->show;
		popovers->show = show_without_grab;
		g_type_class_unref(popovers);
	}
	look = g_new0(Look, 1);
	look->backend = self;
	look->places = g_string_new(NULL);
	look->menu = g_string_new(NULL);
	look->bar = g_string_new(NULL);
	look->tip = g_string_new(NULL);
	look->selected = g_string_new(NULL);
	look->other = g_string_new(NULL);
	g_timeout_add(200, on_look, look);
}
