/* lattice-gtk-media-picker.c - a plugin's media picker (a GIF search) as a dialog
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp::plugin-media-picker hands the frontend a LatticeMediaPicker
 * (/gif-search penguins); this file draws it: an AdwDialog with a tab per
 * group (a provider each) and, in each, a GtkGridView of the group's
 * pictures (recycled cells, so only what is on screen is fetched and
 * played), the group's status line and a "More" button.  A click on a
 * picture sends it (lattice_media_picker_choose_async()); the picker
 * closes itself then, and the dialog with it.
 *
 * Nothing here fetches or decodes on its own: previews come from
 * lattice_media_picker_load_preview_async() (the plugin's approved sites,
 * checked bytes) and are decoded by lattice_media_decode_animation_async()
 * on a worker, at cell size; they play as ui.gif_autoplay says (a picker
 * in `click` mode shows still previews: the click there sends).  Titles
 * are already one clean line; they go into tooltips and accessible
 * labels as plain text, never markup.
 */

#include "lattice-gtk-private.h"

/* a cell's picture, at most */
#define CELL_W (160)
#define CELL_H (120)
#define CELL_MIN_W (110)

typedef struct
{
	LatticeGtkBackend  *backend;
	LatticeMediaPicker *picker;      /* ref */
	AdwDialog          *dialog;      /* weak */
	AdwViewStack       *stack;
	GHashTable         *pages;       /* group -> Page */
	gboolean            sending;
	gulong              closed_id;
	gulong              group_id;
} PickerView;

typedef struct
{
	PickerView *view;
	gchar      *group;
	GtkWidget  *status;
	GtkWidget  *more;
} Page;

static void
page_free(
	gpointer data
){
	Page *page = data;

	g_free(page->group);
	g_free(page);
}

static void
picker_view_free(
	PickerView *view
){
	if (view->closed_id != 0)
		g_signal_handler_disconnect(view->picker, view->closed_id);
	if (view->group_id != 0)
		g_signal_handler_disconnect(view->picker, view->group_id);
	/* the dialog going closes the picker (its fetches stop) */
	g_object_set_data(G_OBJECT(view->picker), "lattice-gtk-view", NULL);
	lattice_media_picker_close(view->picker);
	g_object_unref(view->picker);
	g_hash_table_unref(view->pages);
	g_free(view);
}

/* ── a cell ──────────────────────────────────────────────────────────── */

typedef struct
{
	GWeakRef            picture;
	LatticeGifAutoplay  mode;
	gboolean            animate; /* the room lets animations play */
	GBytes             *bytes;   /* kept for the still fallback */
} CellLoad;

static void
cell_load_free(
	CellLoad *load
){
	g_weak_ref_clear(&load->picture);
	g_clear_pointer(&load->bytes, g_bytes_unref);
	g_free(load);
}

static void
on_still(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CellLoad *load = user_data;
	g_autoptr(GtkWidget) picture = g_weak_ref_get(&load->picture);
	g_autoptr(GBytes) rgba = NULL;
	guint w = 0;
	guint h = 0;

	(void)source;
	rgba = lattice_media_decode_image_finish(result, &w, &h, NULL);
	if (rgba != NULL && picture != NULL)
	{
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, rgba,
		                                                       (gsize)w * 4);

		gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(texture));
	}
	cell_load_free(load);
}

static void
on_frames(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CellLoad *load = user_data;
	g_autoptr(GtkWidget) picture = g_weak_ref_get(&load->picture);
	g_autoptr(LatticeAnimation) frames = NULL;
	g_autoptr(LatticeGtkAnimation) anim = NULL;

	(void)source;
	frames = lattice_media_decode_animation_finish(result, NULL);
	if (frames == NULL)
	{
		GBytes *bytes = g_steal_pointer(&load->bytes);

		/* no glycin, or a format only gdk-pixbuf reads: the first frame */
		lattice_media_decode_image_async(bytes, CELL_W * 2, CELL_H * 2, NULL, on_still, load);
		g_bytes_unref(bytes);
		return;
	}
	if (picture != NULL)
	{
		anim = lattice_gtk_animation_new(frames);
		gtk_picture_set_paintable(GTK_PICTURE(picture), GDK_PAINTABLE(anim));
		lattice_gtk_animation_watch(picture, anim, load->mode, NULL,
		                            gtk_widget_get_tooltip_text(picture) != NULL
		                            ? gtk_widget_get_tooltip_text(picture) : "Animated image");
	}
	cell_load_free(load);
}

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CellLoad *load = user_data;
	g_autoptr(GError) error = NULL;

	load->bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, NULL, &error);
	if (load->bytes == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug("media picker preview: %s", error->message);
		cell_load_free(load);
		return;
	}
	if (!load->animate)
	{
		GBytes *bytes = g_steal_pointer(&load->bytes);

		lattice_media_decode_image_async(bytes, CELL_W * 2, CELL_H * 2, NULL, on_still, load);
		g_bytes_unref(bytes);
		return;
	}
	lattice_media_decode_animation_async(load->bytes, CELL_W * 2, CELL_H * 2, NULL, on_frames, load);
}

static void on_cell_clicked(GtkButton *button, gpointer user_data);

/* a cell: a flat button (keyboard, screen readers) holding the picture */
static void
on_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	GtkWidget *button;
	GtkWidget *picture;

	(void)factory;
	picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
	gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);
	gtk_widget_add_css_class(picture, "lattice-media");
	gtk_widget_set_overflow(picture, GTK_OVERFLOW_HIDDEN);
	button = gtk_button_new();
	gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
	/* two of them side by side fit a phone */
	gtk_button_set_child(GTK_BUTTON(button),
	                     lattice_gtk_size_bin_new(picture, CELL_MIN_W, CELL_W, (gdouble)CELL_H / CELL_W));
	g_signal_connect(button, "clicked", G_CALLBACK(on_cell_clicked), user_data);
	gtk_list_item_set_child(list_item, button);
	gtk_list_item_set_activatable(list_item, FALSE);
}

/* The picture in a cell's button (in the bin that shapes it). */
static GtkWidget *
cell_picture(
	GtkWidget *button
){
	return gtk_widget_get_first_child(gtk_button_get_child(GTK_BUTTON(button)));
}

static void
on_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	PickerView *view = user_data;
	GtkWidget *button = gtk_list_item_get_child(list_item);
	GtkWidget *picture = cell_picture(button);
	LatticeMediaPickerItem *item = gtk_list_item_get_item(list_item);
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	const gchar *title;
	CellLoad *load;
	LatticeGifAutoplay mode;

	(void)factory;
	title = lattice_media_picker_item_get_title(item);
	gtk_picture_set_paintable(GTK_PICTURE(picture), NULL);
	gtk_widget_set_tooltip_text(picture, (title != NULL && *title != '\0') ? title : NULL);
	gtk_widget_set_tooltip_text(button, (title != NULL && *title != '\0') ? title : NULL);
	gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               (title != NULL && *title != '\0') ? title : "GIF", -1);
	/* the store keeps the item alive while the cell shows it */
	g_object_set_data(G_OBJECT(button), "lattice-pick-item", item);

	/* the picker plays as the timeline does; `click` there means still here
	 * (a click on a cell sends it), `never` the first frame */
	mode = lattice_gtk_media_gif_autoplay(view->backend);
	if (mode == LATTICE_GIF_AUTOPLAY_CLICK)
		mode = LATTICE_GIF_AUTOPLAY_NEVER;

	load = g_new0(CellLoad, 1);
	g_weak_ref_init(&load->picture, picture);
	load->mode = mode;
	load->animate = lattice_gtk_media_can_animate(view->backend, lattice_media_picker_get_room_id(view->picker));
	g_object_set_data_full(G_OBJECT(picture), "lattice-pick-cancel", g_object_ref(cancel), g_object_unref);
	lattice_media_picker_load_preview_async(view->picker, item, cancel, on_preview, load);
}

static void
on_unbind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	GtkWidget *button = gtk_list_item_get_child(list_item);
	GtkWidget *picture = cell_picture(button);
	GCancellable *cancel = g_object_get_data(G_OBJECT(picture), "lattice-pick-cancel");

	(void)factory;
	(void)user_data;
	if (cancel != NULL)
		g_cancellable_cancel(cancel);
	g_object_set_data(G_OBJECT(picture), "lattice-pick-cancel", NULL);
	g_object_set_data(G_OBJECT(button), "lattice-pick-item", NULL);
	gtk_picture_set_paintable(GTK_PICTURE(picture), NULL);
}

/* ── sending ─────────────────────────────────────────────────────────── */

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *backend = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_autofree gchar *text = g_strdup_printf("Could not send it: %s", error->message);

		lattice_gtk_toast(backend, text);
		/* the dialog stays: pick another */
		if (!lattice_media_picker_get_closed(LATTICE_MEDIA_PICKER(source)))
		{
			PickerView *view = g_object_get_data(source, "lattice-gtk-view");

			if (view != NULL)
				view->sending = FALSE;
		}
	}
}

/* a click on a cell sends its picture */
static void
on_cell_clicked(
	GtkButton *button,
	gpointer   user_data
){
	PickerView *view = user_data;
	LatticeMediaPickerItem *item = g_object_get_data(G_OBJECT(button), "lattice-pick-item");

	if (view->sending || item == NULL || lattice_media_picker_get_closed(view->picker))
		return;
	view->sending = TRUE;
	lattice_gtk_toast(view->backend, "Sending\xe2\x80\xa6");
	lattice_media_picker_choose_async(view->picker, item, NULL, on_chosen, view->backend);
}

/* ── pages ───────────────────────────────────────────────────────────── */

static void
on_more(
	GtkButton *button,
	gpointer   user_data
){
	Page *page = user_data;
	g_autoptr(GError) error = NULL;

	(void)button;
	if (!lattice_media_picker_load_more(page->view->picker, page->group, &error))
		lattice_gtk_toast(page->view->backend, error->message);
}

/* a group's status line and More button, as the picker says now */
static void
page_update(
	Page *page
){
	LatticeMediaPicker *picker = page->view->picker;
	const gchar *status = lattice_media_picker_get_group_status(picker, page->group);
	gboolean loading = lattice_media_picker_get_group_loading(picker, page->group);

	gtk_label_set_text(GTK_LABEL(page->status), loading ? "Searching…" : status != NULL ? status : "");
	gtk_widget_set_visible(page->status, loading || status != NULL);
	gtk_widget_set_visible(page->more, lattice_media_picker_get_group_has_more(picker, page->group));
	gtk_widget_set_sensitive(page->more, !loading);
}

static Page *
page_add(
	PickerView  *view,
	const gchar *group
){
	g_autoptr(GtkListItemFactory) factory = NULL;
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *grid;
	GListModel *items;
	Page *page;

	page = g_new0(Page, 1);
	page->view = view;
	page->group = g_strdup(group);
	g_hash_table_replace(view->pages, g_strdup(group), page);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	page->status = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(page->status), TRUE);
	gtk_widget_add_css_class(page->status, "dim-label");
	gtk_widget_set_margin_top(page->status, 6);
	gtk_box_append(GTK_BOX(box), page->status);

	/* the pictures: a recycled grid over the group's own model */
	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), view);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), view);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), view);
	items = lattice_media_picker_get_items(view->picker, group);
	grid = gtk_grid_view_new(GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(items))),
	                         g_steal_pointer(&factory));
	gtk_grid_view_set_max_columns(GTK_GRID_VIEW(grid), 4);
	gtk_grid_view_set_min_columns(GTK_GRID_VIEW(grid), 2);
	gtk_accessible_update_property(GTK_ACCESSIBLE(grid), GTK_ACCESSIBLE_PROPERTY_LABEL, group, -1);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), grid);
	gtk_widget_set_vexpand(scroller, TRUE);
	gtk_box_append(GTK_BOX(box), scroller);

	page->more = gtk_button_new_with_label("More");
	gtk_widget_set_halign(page->more, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_bottom(page->more, 6);
	g_signal_connect(page->more, "clicked", G_CALLBACK(on_more), page);
	gtk_box_append(GTK_BOX(box), page->more);

	adw_view_stack_add_titled_with_icon(view->stack, box, group, group, "image-x-generic-symbolic");
	page_update(page);
	return page;
}

static void
on_group_changed(
	LatticeMediaPicker *picker,
	const gchar        *group,
	gpointer            user_data
){
	PickerView *view = user_data;
	Page *page;

	(void)picker;
	page = g_hash_table_lookup(view->pages, group);
	if (page == NULL)
		page = page_add(view, group);
	page_update(page);
}

static void
on_picker_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	PickerView *view = user_data;

	(void)picker;
	if (view->dialog != NULL)
		adw_dialog_force_close(view->dialog);
}

/**
 * lattice_gtk_media_picker_present:
 * @self: the backend
 * @picker: a picker a plugin opened (or the demo's)
 *
 * Shows @picker as a dialog over the window.  Closing the dialog closes
 * the picker; the picker closing (a picture sent, the plugin opened
 * another) closes the dialog.
 *
 * Returns: (transfer none): the dialog
 */
AdwDialog *
lattice_gtk_media_picker_present(
	LatticeGtkBackend  *self,
	LatticeMediaPicker *picker
){
	g_auto(GStrv) groups = NULL;
	GtkWidget *view_widget;
	GtkWidget *header;
	GtkWidget *switcher;
	AdwDialog *dialog;
	PickerView *view;
	guint i;

	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, lattice_media_picker_get_title(picker));
	adw_dialog_set_content_width(dialog, 720);
	adw_dialog_set_content_height(dialog, 560);

	view = g_new0(PickerView, 1);
	view->backend = self;
	view->picker = g_object_ref(picker);
	view->dialog = dialog;
	g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&view->dialog);
	view->pages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, page_free);
	view->stack = ADW_VIEW_STACK(adw_view_stack_new());
	g_object_set_data(G_OBJECT(picker), "lattice-gtk-view", view);
	/* the view lives as long as the dialog */
	g_object_set_data_full(G_OBJECT(dialog), "lattice-gtk-view", view, (GDestroyNotify)picker_view_free);

	view_widget = adw_toolbar_view_new();
	header = adw_header_bar_new();
	switcher = adw_view_switcher_new();
	adw_view_switcher_set_stack(ADW_VIEW_SWITCHER(switcher), view->stack);
	adw_view_switcher_set_policy(ADW_VIEW_SWITCHER(switcher), ADW_VIEW_SWITCHER_POLICY_WIDE);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), switcher);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view_widget), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view_widget), GTK_WIDGET(view->stack));
	adw_dialog_set_child(dialog, view_widget);

	groups = lattice_media_picker_dup_groups(picker);
	for (i = 0; groups[i] != NULL; i++)
		(void)page_add(view, groups[i]);
	view->group_id = g_signal_connect(picker, "group-changed", G_CALLBACK(on_group_changed), view);
	view->closed_id = g_signal_connect(picker, "closed", G_CALLBACK(on_picker_closed), view);
	adw_dialog_present(dialog, self->window);
	return dialog;
}
