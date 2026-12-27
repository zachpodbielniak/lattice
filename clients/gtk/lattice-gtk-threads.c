/* lattice-gtk-threads.c - the threads pane beside the conversation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The conversation sits in an AdwOverlaySplitView whose sidebar (at the
 * end) is the threads pane: a stack with
 *
 *   "info"    the room info sidebar (lattice-gtk-room-info.c);
 *   "list"    the open room's threads (lattice_app_get_threads(), a
 *             GListModel of LatticeThread, newest activity first) in a
 *             GtkListView: who started it, the root's first line, the
 *             summary (lattice_thread_describe()) and an unread badge;
 *   "thread"  one thread in a second LatticeGtkChat made by
 *             lattice_gtk_chat_new_thread(): the thread view as its
 *             transcript and a composer whose messages are thread
 *             replies (lattice_app_get_thread_controller()).
 *
 * Everything drawn is plain text from the library (labels, never
 * markup); the decisions (order, counts, what a reply is) are the
 * library's.
 */

#include "lattice-gtk-private.h"

typedef struct _LatticeGtkThreads LatticeGtkThreads;

struct _LatticeGtkThreads
{
	LatticeGtkBackend   *backend;
	AdwOverlaySplitView *split;
	GtkWidget           *stack;      /* "list" | "thread" */
	GtkWidget           *list_page;  /* AdwToolbarView */
	GtkWidget           *list_stack; /* "threads" | "none" */
	GtkListView         *view;
	LatticeGtkChat      *thread_chat;
	gchar               *room_id;
};

/* ── one row of the list ─────────────────────────────────────────────── */

static void
on_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	GtkWidget *row;

	(void)factory;
	(void)user_data;
	row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_add_css_class(row, "lattice-thread-row");
	gtk_widget_set_margin_start(row, 12);
	gtk_widget_set_margin_end(row, 12);
	gtk_widget_set_margin_top(row, 8);
	gtk_widget_set_margin_bottom(row, 8);
	gtk_list_item_set_child(list_item, row);
}

/* A plain-text label: untrusted text never goes through markup. */
static GtkWidget *
plain_label(
	const gchar *text,
	const gchar *css,
	gint         lines
){
	GtkWidget *label;

	label = gtk_label_new(text != NULL ? text : "");
	gtk_label_set_use_markup(GTK_LABEL(label), FALSE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), lines > 1);
	gtk_label_set_lines(GTK_LABEL(label), lines);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	if (css != NULL)
		gtk_widget_add_css_class(label, css);
	return label;
}

/* Fills a row from its thread (rebuilt whenever the thread changes). */
static void
fill_row(
	GtkWidget     *row,
	LatticeThread *thread
){
	GtkWidget *child;
	GtkWidget *top;
	GtkWidget *who;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *when = NULL;

	while ((child = gtk_widget_get_first_child(row)) != NULL)
		gtk_box_remove(GTK_BOX(row), child);

	top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	who = plain_label(lattice_thread_get_root_sender(thread) != NULL ? lattice_thread_get_root_sender(thread)
	                                                                 : "Thread", "heading", 1);
	gtk_widget_set_hexpand(who, TRUE);
	gtk_box_append(GTK_BOX(top), who);
	if (lattice_thread_get_activity(thread) > 0)
	{
		when = lattice_text_day_label(lattice_thread_get_activity(thread), 0);
		gtk_box_append(GTK_BOX(top), plain_label(when, "lattice-time", 1));
	}
	if (lattice_thread_get_unread_count(thread) > 0)
	{
		g_autofree gchar *n = g_strdup_printf("%u", lattice_thread_get_unread_count(thread));
		GtkWidget *badge = gtk_label_new(n);

		gtk_widget_add_css_class(badge, "lattice-unread-badge");
		if (lattice_thread_get_highlight_count(thread) > 0)
			gtk_widget_add_css_class(badge, "highlight");
		gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(top), badge);
	}
	gtk_box_append(GTK_BOX(row), top);
	gtk_box_append(GTK_BOX(row), plain_label(lattice_thread_get_root_preview(thread), NULL, 2));
	summary = lattice_thread_describe(thread);
	gtk_box_append(GTK_BOX(row), plain_label(summary, "dim-label", 1));
}

static void
on_thread_changed(
	LatticeThread *thread,
	gpointer       user_data
){
	fill_row(GTK_WIDGET(user_data), thread);
}

static void
on_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	LatticeThread *thread;
	GtkWidget *row;
	gulong id;

	(void)factory;
	(void)user_data;
	thread = gtk_list_item_get_item(list_item);
	row = gtk_list_item_get_child(list_item);
	fill_row(row, thread);
	id = g_signal_connect(thread, "changed", G_CALLBACK(on_thread_changed), row);
	g_object_set_data(G_OBJECT(list_item), "lattice-changed-id", GSIZE_TO_POINTER(id));
}

static void
on_unbind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *list_item,
	gpointer                  user_data
){
	LatticeThread *thread;
	gulong id;

	(void)factory;
	(void)user_data;
	thread = gtk_list_item_get_item(list_item);
	id = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(list_item), "lattice-changed-id"));
	if (thread != NULL && id != 0)
		g_signal_handler_disconnect(thread, id);
	g_object_set_data(G_OBJECT(list_item), "lattice-changed-id", NULL);
}

static void
on_activate(
	GtkListView *view,
	guint        position,
	gpointer     user_data
){
	LatticeGtkThreads *threads;
	g_autoptr(LatticeThread) thread = NULL;

	threads = user_data;
	thread = g_list_model_get_item(G_LIST_MODEL(gtk_list_view_get_model(view)), position);
	if (thread != NULL)
		lattice_gtk_threads_open(threads->backend, lattice_thread_get_room_id(thread),
		                         lattice_thread_get_root_id(thread));
}

/* ── the pane ────────────────────────────────────────────────────────── */

static void
on_list_close(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_threads_close(((LatticeGtkThreads *)user_data)->backend);
}

/* the list's back button: to the room info */
static void
on_list_back(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_room_info_show(((LatticeGtkThreads *)user_data)->backend);
}

/* The list's model: the room's threads, or nothing. */
static void
bind_list(
	LatticeGtkThreads *threads
){
	GListModel *model;
	g_autoptr(GtkSelectionModel) selection = NULL;

	model = (threads->room_id != NULL) ? lattice_app_get_threads(threads->backend->app, threads->room_id) : NULL;
	if (model == NULL)
	{
		gtk_list_view_set_model(threads->view, NULL);
		gtk_stack_set_visible_child_name(GTK_STACK(threads->list_stack), "none");
		return;
	}
	selection = GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(model)));
	gtk_list_view_set_model(threads->view, selection);
	gtk_stack_set_visible_child_name(GTK_STACK(threads->list_stack),
	                                 g_list_model_get_n_items(model) > 0 ? "threads" : "none");
}

/*
 * lattice_gtk_threads_get_split:
 *
 * The split view holding the conversation and the threads pane, for the
 * window's breakpoints (narrow windows overlay the pane on the
 * conversation instead of squeezing both).  %NULL before
 * lattice_gtk_threads_wrap().
 *
 * Returns: (transfer none) (nullable): the #AdwOverlaySplitView
 */
GObject *
lattice_gtk_threads_get_split(
	LatticeGtkBackend *self
){
	if (self->threads == NULL)
		return NULL;
	return G_OBJECT(self->threads->split);
}

/*
 * lattice_gtk_threads_wrap:
 *
 * Puts @content (the conversation) in a split view with the threads pane
 * as its end sidebar, hidden until asked for.
 */
GtkWidget *
lattice_gtk_threads_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *content
){
	LatticeGtkThreads *threads;
	GtkWidget *header;
	GtkWidget *close;
	GtkWidget *scroller;
	GtkWidget *empty;
	g_autoptr(GtkListItemFactory) factory = NULL;

	threads = g_new0(LatticeGtkThreads, 1);
	threads->backend = self;
	self->threads = threads;

	/* the list page */
	threads->list_page = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), adw_window_title_new("Threads", NULL));
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	close = gtk_button_new_from_icon_name("window-close-symbolic");
	gtk_widget_set_tooltip_text(close, "Close threads");
	g_signal_connect(close, "clicked", G_CALLBACK(on_list_close), threads);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), close);
	{
		GtkWidget *back = gtk_button_new_from_icon_name("go-previous-symbolic");

		gtk_widget_set_tooltip_text(back, "Room info");
		g_signal_connect(back, "clicked", G_CALLBACK(on_list_back), threads);
		adw_header_bar_pack_start(ADW_HEADER_BAR(header), back);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(threads->list_page), header);

	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), threads);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), threads);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), threads);
	threads->view = GTK_LIST_VIEW(gtk_list_view_new(NULL, g_object_ref(factory)));
	gtk_list_view_set_single_click_activate(threads->view, TRUE);
	gtk_widget_add_css_class(GTK_WIDGET(threads->view), "navigation-sidebar");
	g_signal_connect(threads->view, "activate", G_CALLBACK(on_activate), threads);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(threads->view));
	gtk_widget_set_vexpand(scroller, TRUE);
	empty = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty), "mail-reply-all-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(empty), "No threads");
	adw_status_page_set_description(ADW_STATUS_PAGE(empty), "Use \xe2\x80\x9cReply in thread\xe2\x80\x9d on a message "
	                                                        "to start one.");
	gtk_widget_add_css_class(empty, "compact");
	threads->list_stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(threads->list_stack), scroller, "threads");
	gtk_stack_add_named(GTK_STACK(threads->list_stack), empty, "none");
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(threads->list_page), threads->list_stack);

	/* the thread page */
	threads->thread_chat = lattice_gtk_chat_new_thread(self);

	threads->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(threads->stack), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
	gtk_stack_add_named(GTK_STACK(threads->stack), lattice_gtk_room_info_new(self), "info");
	gtk_stack_add_named(GTK_STACK(threads->stack), threads->list_page, "list");
	gtk_stack_add_named(GTK_STACK(threads->stack), threads->thread_chat->root, "thread");
	/* AI answers (lattice-gtk-ai.c) */
	gtk_stack_add_named(GTK_STACK(threads->stack), lattice_gtk_ai_pane_new(self), "ai");
	gtk_stack_set_visible_child_name(GTK_STACK(threads->stack), "list");
	gtk_widget_add_css_class(threads->stack, "lattice-threads-pane");

	threads->split = ADW_OVERLAY_SPLIT_VIEW(adw_overlay_split_view_new());
	adw_overlay_split_view_set_sidebar_position(threads->split, GTK_PACK_END);
	adw_overlay_split_view_set_content(threads->split, content);
	adw_overlay_split_view_set_sidebar(threads->split, threads->stack);
	adw_overlay_split_view_set_min_sidebar_width(threads->split, 300);
	adw_overlay_split_view_set_max_sidebar_width(threads->split, 420);
	adw_overlay_split_view_set_sidebar_width_fraction(threads->split, 0.4);
	adw_overlay_split_view_set_show_sidebar(threads->split, FALSE);
	/* only the user opens or closes the pane: unpinned, the split view shows
	 * its sidebar by itself whenever it stops being collapsed (a window that
	 * starts narrow and grows, or a scaled display around the breakpoint),
	 * and the pane was open on start */
	adw_overlay_split_view_set_pin_sidebar(threads->split, TRUE);
	return GTK_WIDGET(threads->split);
}

/**
 * lattice_gtk_threads_show_page:
 * @self: the backend
 * @name: "info", "list", "thread" or "ai"
 *
 * Opens the side pane on @name.
 */
void
lattice_gtk_threads_show_page(
	LatticeGtkBackend *self,
	const gchar       *name
){
	if (self->threads == NULL)
		return;
	gtk_stack_set_visible_child_name(GTK_STACK(self->threads->stack), name);
	adw_overlay_split_view_set_show_sidebar(self->threads->split, TRUE);
}

/**
 * lattice_gtk_threads_uncover:
 * @self: the backend
 *
 * On a phone the side pane covers the conversation: what was chosen in it
 * (a pinned message, a file, a search result) is shown there, so the pane
 * makes way.  Beside the conversation it stays.
 */
void
lattice_gtk_threads_uncover(
	LatticeGtkBackend *self
){
	if (lattice_gtk_is_touch() && lattice_gtk_threads_showing(self) &&
	    adw_overlay_split_view_get_collapsed(self->threads->split))
		adw_overlay_split_view_set_show_sidebar(self->threads->split, FALSE);
}

/**
 * lattice_gtk_threads_showing:
 * @self: the backend
 *
 * Returns: whether the side pane is open, on any page
 */
gboolean
lattice_gtk_threads_showing(
	LatticeGtkBackend *self
){
	return self->threads != NULL && !self->threads->thread_chat->widgets_gone &&
	       adw_overlay_split_view_get_show_sidebar(self->threads->split);
}

/**
 * lattice_gtk_threads_page_showing:
 * @self: the backend
 * @name: a page name
 *
 * Returns: whether the side pane is open on @name
 */
gboolean
lattice_gtk_threads_page_showing(
	LatticeGtkBackend *self,
	const gchar       *name
){
	return self->threads != NULL && adw_overlay_split_view_get_show_sidebar(self->threads->split) &&
	       g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->threads->stack)), name) == 0;
}

/* Lets go of the pane's room and thread (the widgets are the window's). */
void
lattice_gtk_threads_free(
	LatticeGtkBackend *self
){
	LatticeGtkThreads *threads;

	threads = self->threads;
	if (threads == NULL)
		return;
	self->threads = NULL;
	lattice_gtk_room_info_free(self);
	lattice_gtk_ai_free(self);
	lattice_gtk_chat_free(threads->thread_chat);
	g_free(threads->room_id);
	g_free(threads);
}

/*
 * lattice_gtk_threads_room_changed:
 *
 * The conversation opened @room_id: the list shows its threads; a thread
 * of another room closes.
 */
void
lattice_gtk_threads_room_changed(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeGtkThreads *threads;

	threads = self->threads;
	if (threads == NULL || g_strcmp0(threads->room_id, room_id) == 0)
		return;
	g_free(threads->room_id);
	threads->room_id = g_strdup(room_id);
	lattice_gtk_room_info_room_changed(self, room_id);
	bind_list(threads);
	/* the page the pane was on stays (room info follows the room) */
	if (g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(threads->stack)), "info") != 0)
		lattice_gtk_threads_show_list(self);
	if (room_id == NULL)
		adw_overlay_split_view_set_show_sidebar(threads->split, FALSE);
}

/* The list page (asking the server for threads the history misses). */
void
lattice_gtk_threads_show_list(
	LatticeGtkBackend *self
){
	LatticeGtkThreads *threads;

	threads = self->threads;
	if (threads == NULL)
		return;
	bind_list(threads);
	gtk_stack_set_visible_child_name(GTK_STACK(threads->stack), "list");
}

/* /threads: the pane, with the list. */
void
lattice_gtk_threads_open_list(
	LatticeGtkBackend *self
){
	if (self->threads == NULL)
		return;
	lattice_app_refresh_threads(self->app, self->threads->room_id);
	lattice_gtk_threads_show_list(self);
	adw_overlay_split_view_set_show_sidebar(self->threads->split, TRUE);
}

/* The header's threads button: show the list, or hide the pane. */
void
lattice_gtk_threads_toggle(
	LatticeGtkBackend *self
){
	LatticeGtkThreads *threads;
	gboolean show;

	threads = self->threads;
	if (threads == NULL)
		return;
	show = !adw_overlay_split_view_get_show_sidebar(threads->split) ||
	       g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(threads->stack)), "info") == 0;
	if (show)
		lattice_gtk_threads_open_list(self);
	else
		adw_overlay_split_view_set_show_sidebar(threads->split, FALSE);
}

/*
 * lattice_gtk_threads_get_chat:
 *
 * Returns: (transfer none) (nullable): the thread the pane shows, while
 *   it shows one
 */
LatticeGtkChat *
lattice_gtk_threads_get_chat(
	LatticeGtkBackend *self
){
	LatticeGtkThreads *threads = self->threads;

	/* the window closed: the pane went with it, before the backend asks
	 * for the thread to clean it up */
	if (!lattice_gtk_threads_showing(self) ||
	    g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(threads->stack)), "thread") != 0 ||
	    threads->thread_chat->thread_root == NULL)
		return NULL;
	return threads->thread_chat;
}

/*
 * lattice_gtk_threads_set_narrow:
 *
 * The thread view, shown or not, in a narrow window or a wide one
 * (lattice_gtk_chat_set_narrow()).
 */
void
lattice_gtk_threads_set_narrow(
	LatticeGtkBackend *self,
	gboolean           narrow
){
	if (self->threads != NULL)
		lattice_gtk_chat_set_narrow(self->threads->thread_chat, narrow);
}

/**
 * lattice_gtk_threads_get_pane:
 * @self: the backend
 *
 * Returns: (transfer none) (nullable): the pane threads open in, whatever
 *   it shows now
 */
LatticeGtkChat *
lattice_gtk_threads_get_pane(
	LatticeGtkBackend *self
){
	return self->threads != NULL ? self->threads->thread_chat : NULL;
}

/**
 * lattice_gtk_threads_reset:
 * @self: the backend
 *
 * The rooms are another account's: the thread closes, and the list and the
 * room info let go of the room.
 */
void
lattice_gtk_threads_reset(
	LatticeGtkBackend *self
){
	if (self->threads == NULL)
		return;
	lattice_gtk_chat_close_room(self->threads->thread_chat);
	lattice_gtk_threads_room_changed(self, NULL);
}

void
lattice_gtk_threads_close(
	LatticeGtkBackend *self
){
	if (self->threads != NULL)
		adw_overlay_split_view_set_show_sidebar(self->threads->split, FALSE);
}

/*
 * lattice_gtk_threads_open:
 *
 * Opens the thread of @root_id (an existing thread, or a new one from
 * "Reply in thread") in the pane and focuses its composer.
 */
void
lattice_gtk_threads_open(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	LatticeGtkThreads *threads;

	threads = self->threads;
	if (threads == NULL || room_id == NULL || root_id == NULL)
		return;
	if (lattice_app_get_thread_timeline(self->app, room_id, root_id) == NULL)
	{
		lattice_gtk_toast(self, "This message cannot start a thread yet");
		return;
	}
	lattice_gtk_chat_open_thread(threads->thread_chat, room_id, root_id);
	gtk_stack_set_visible_child_name(GTK_STACK(threads->stack), "thread");
	adw_overlay_split_view_set_show_sidebar(threads->split, TRUE);
	lattice_gtk_composer_focus(threads->thread_chat);
}

/* Screenshots: the main transcript scrolled to a thread summary. */
static gboolean
screenshot_scroll(
	gpointer user_data
){
	LatticeGtkBackend *self;
	LatticeGtkChat *chat;
	guint position;

	self = user_data;
	chat = self->chat;
	if (chat == NULL || chat->timeline == NULL ||
	    lattice_timeline_model_lookup(chat->timeline, "$dev-11", &position) == NULL)
		return G_SOURCE_REMOVE;
	/* as if the reader scrolled: following the bottom stops */
	chat->user_scroll_until = G_MAXINT64;
	gtk_list_view_scroll_to(chat->view, position + 1 < g_list_model_get_n_items(G_LIST_MODEL(chat->timeline))
	                                    ? position + 1 : position, GTK_LIST_SCROLL_NONE, NULL);
	return G_SOURCE_REMOVE;
}/* LATTICE_SCREENSHOT_THREADS: the review thread, then its scroll position. */
static gboolean
screenshot_open(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_threads_open(self, self->chat->room_id, "$dev-02");
	g_timeout_add(600, screenshot_scroll, self);
	return G_SOURCE_REMOVE;
}



/*
 * lattice_gtk_threads_screenshot:
 *
 * LATTICE_SCREENSHOT_THREADS=1 (headless only): the demo's review thread
 * in the pane, the room scrolled to today's thread summary.
 */
void
lattice_gtk_threads_screenshot(
	LatticeGtkBackend *self
){
	if (self->chat == NULL || self->chat->room_id == NULL)
		return;
	/* after the window's first layout, as a user would: opened before
	 * the window has a size, the split view lays its panes out at width
	 * 0 and GTK warns about negative allocations */
	g_timeout_add(300, screenshot_open, self);
}

/*
 * lattice_gtk_threads_follow_pane:
 *
 * Another pane took the focus (lattice-gtk-tiles.c): the threads pane
 * shows the threads of its room.
 */
void
lattice_gtk_threads_follow_pane(
	LatticeGtkBackend *self
){
	lattice_gtk_threads_room_changed(self, self->chat != NULL ? self->chat->room_id : NULL);
}

/*
 * lattice_gtk_room_info_show:
 *
 * The pane on its room info page.
 */
void
lattice_gtk_room_info_show(
	LatticeGtkBackend *self
){
	if (self->threads == NULL)
		return;
	gtk_stack_set_visible_child_name(GTK_STACK(self->threads->stack), "info");
	adw_overlay_split_view_set_show_sidebar(self->threads->split, TRUE);
}

/*
 * lattice_gtk_room_info_showing:
 *
 * Returns: whether the pane is open on the room info
 */
gboolean
lattice_gtk_room_info_showing(
	LatticeGtkBackend *self
){
	return self->threads != NULL && adw_overlay_split_view_get_show_sidebar(self->threads->split) &&
	       g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->threads->stack)), "info") == 0;
}

/*
 * lattice_gtk_room_info_toggle:
 *
 * The header's room info button: open the pane on the room info, or
 * close it when that is what it shows.
 */
void
lattice_gtk_room_info_toggle(
	LatticeGtkBackend *self
){
	if (lattice_gtk_room_info_showing(self))
		lattice_gtk_threads_close(self);
	else
		lattice_gtk_room_info_show(self);
}
