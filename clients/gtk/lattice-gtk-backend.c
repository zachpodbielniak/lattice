/* lattice-gtk-backend.c - the GTK4/libadwaita frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  Every value shown comes from LatticeApp and every
 * action calls into liblattice; this file decides layout and pixels.
 *
 * Theming uses three display-wide CSS providers, each created once and
 * reloaded in place:
 *   structure  - lattice_theme_get_structure_css(): widget layout in named
 *                colours (PRIORITY_APPLICATION)
 *   palette    - the active theme's @define-color lines
 *                (PRIORITY_APPLICATION + 1)
 *   user       - ~/.config/lattice/style.css if present (PRIORITY_USER)
 * plus AdwStyleManager's colour scheme from the theme's variant.
 *
 * LATTICE_SCREENSHOT=/path.png renders the main window to a PNG once it
 * is drawn and quits: for docs and visual regression checks.  With the
 * demo account the first room is open; LATTICE_SCREENSHOT_SIZE=WxH sets
 * the window size; LATTICE_SCREENSHOT_PREFS=1 opens the preferences
 * (LATTICE_SCREENSHOT_PREFS_PAGE=<section> picks the page;
 * LATTICE_SCREENSHOT_NOTIFICATIONS=1 scrolls to the push-rule groups),
 * LATTICE_SCREENSHOT_LOGIN=1 the sign-in dialog,
 * LATTICE_SCREENSHOT_STICKERS=1 the sticker picker,
 * LATTICE_SCREENSHOT_GIF_PICKER=1 the demo's media picker (generated GIFs; =cards
 * its cards, films and shows to ask for) and
 * LATTICE_SCREENSHOT_ROOM_SETTINGS=1 the open room's settings,
 * LATTICE_SCREENSHOT_SECURITY=1 Security & Privacy (=restore: with the
 * demo's key backup restore in progress),
 * LATTICE_SCREENSHOT_APP_LOCK=1 the app lock's page (the demo is not locked),
 * LATTICE_GUI_SMOKE_START_LOCKED=1 (with LATTICE_SCREENSHOT, --demo) locks
 * before the window exists, with an in-memory PIN, and reports what the
 * window first showed,
 * LATTICE_GUI_SMOKE=1 (make gui-smoke) signs in to a scripted mock
 * homeserver (LATTICE_GUI_SMOKE_SERVER, _USER, _PASSWORD; secrets kept in
 * memory only), waits for the room list, takes the screenshot and exits
 * 0, or 1 when no room appeared in time;
 * LATTICE_SCREENSHOT_ROOM=<room id> opens that room first,
 * LATTICE_SCREENSHOT_CALL=video|incoming joins the open room's demo call
 * with video, or makes the demo's direct chat ring (lattice-gtk-call.c;
 * "proxy" is the question before a call goes around matrix.proxy),
 * LATTICE_SCREENSHOT_HELD=banner|1|send the messages an earlier run did
 * not send (lattice-gtk-held.c), LATTICE_SCREENSHOT_SECURITY=key a recovery
 * key with what failed after it was made,
 * LATTICE_SCREENSHOT_VERIFICATION=1 a verification at the emoji step,
 * LATTICE_SCREENSHOT_QR_LOGIN=1 "Link a new device" with the demo's stand-in code,
 * LATTICE_SCREENSHOT_UNVERIFIED=1 the unverified-session send dialog (in
 * the demo's direct chat with Bob), LATTICE_SCREENSHOT_EXPORT=1 the open
 * room's "Export chat" dialog, LATTICE_SCREENSHOT_THREADS=1 the demo's
 * review thread in the threads pane, LATTICE_SCREENSHOT_SPACE=<room id>
 * a space chosen in the rail (LATTICE_SCREENSHOT_SPACE_BROWSE=1 also its
 * browser), LATTICE_SCREENSHOT_SCROLL=top the open room's transcript
 * scrolled to its oldest loaded message (the demo's reactions),
 * LATTICE_SCREENSHOT_VIDEO=1 the open room's first video link playing in
 * the chat (with LATTICE_SCREENSHOT_ROOM='!weekend:lattice.demo'), =upload
 * the first video file sent to it (the demo's clip, in
 * '!dm-alice:lattice.demo'); LATTICE_SCREENSHOT_GAME=chess
 * (or battleship, blackjack, poker) pops out the open room's game of that
 * kind and captures its window instead.  Only ever under
 * tools/lattice-headless.sh.
 *
 * The window, its shortcuts and the preferences live here; the room list,
 * the conversation, its rows and the composer have files of their own
 * (lattice-gtk-private.h lists them).
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__
#include <fontconfig/fontconfig.h>
#endif

#ifdef LATTICE_HAVE_LIBSPELLING
#include <libspelling.h>
#endif

#include <stdio.h>
#include <math.h>
#include <string.h>
#ifdef GDK_WINDOWING_MACOS
#include <Security/AuthSession.h>
#endif

#include "../clients.h"

#define LATTICE_GTK_APP_ID "org.lattice.Client"

G_DEFINE_FINAL_TYPE(LatticeGtkBackend, lattice_gtk_backend, LATTICE_TYPE_BACKEND)

static const gchar * const gtk_aliases[] = { "gtk", NULL };

/* ── theming ─────────────────────────────────────────────────────────── */

/*
 * load_structure_css:
 *
 * The structural CSS plus ui.font and ui.monospace_font (no rule for an
 * empty option), reloaded in place on the one structure provider.
 */
static void
load_structure_css(
	LatticeGtkBackend *self
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autofree gchar *font = lattice_config_get_string(config, "ui.font");
	g_autofree gchar *mono = lattice_config_get_string(config, "ui.monospace_font");
	g_autofree gchar *fonts = lattice_theme_get_font_css(font, mono);
	g_autofree gchar *css = g_strconcat(lattice_theme_get_structure_css(), "\n", fonts, NULL);

	gtk_css_provider_load_from_string(self->structure_css, css);
}

static void
on_font_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	load_structure_css(LATTICE_GTK_BACKEND(user_data));
}

/* style.css is in (or there is none): it goes on top of the theme */
static void
on_user_css_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeGtkBackend) self = user_data;
	g_autofree gchar *text = NULL;
	gsize len = 0;

	if (!g_file_load_contents_finish(G_FILE(source), result, &text, &len, NULL, NULL) ||
	    !g_utf8_validate(text, (gssize)len, NULL))
		g_clear_pointer(&text, g_free);
	if (self->user_css != NULL)
		gtk_css_provider_load_from_string(self->user_css, text != NULL ? text : "");
}

/*
 * apply_theme:
 *
 * Pushes the app's active theme into the CSS providers and the style
 * manager.  Called at start-up and whenever LatticeApp:theme notifies.
 */
static void
apply_theme(
	LatticeGtkBackend *self
){
	LatticeTheme *theme;
	AdwStyleManager *style;
	g_autofree gchar *user_path = NULL;
	g_autoptr(GFile) user_file = NULL;

	theme = lattice_app_get_theme(self->app);
	style = adw_style_manager_get_default();
	switch (lattice_theme_get_variant(theme))
	{
	case LATTICE_THEME_VARIANT_SYSTEM:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_DEFAULT);
		break;
	case LATTICE_THEME_VARIANT_LIGHT:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_LIGHT);
		break;
	case LATTICE_THEME_VARIANT_DARK:
		adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_DARK);
		break;
	}

	gtk_css_provider_load_from_string(self->palette_css, lattice_theme_get_css(theme));

	/* the user's own style.css, read off the UI thread */
	user_path = g_build_filename(g_get_user_config_dir(), "lattice", "style.css", NULL);
	user_file = g_file_new_for_path(user_path);
	g_file_load_contents_async(user_file, NULL, on_user_css_read, g_object_ref(self));
}

static void
on_theme_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	apply_theme(LATTICE_GTK_BACKEND(user_data));
}

/* a plugin's answer of more than a line (lattice.show()) */
static void
on_plugin_show(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	(void)app;
	(void)plugin_id;
	lattice_gtk_show_text(user_data, title, text);
}

/* a plugin's media picker (/gif-search): a dialog over the window */
static void
on_plugin_media_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	(void)app;
	(void)lattice_gtk_media_picker_present(user_data, picker);
}

static void
install_css(
	LatticeGtkBackend *self
){
	GdkDisplay *display;

	display = gdk_display_get_default();
	self->structure_css = gtk_css_provider_new();
	self->palette_css = gtk_css_provider_new();
	self->user_css = gtk_css_provider_new();
	load_structure_css(self);
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->structure_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->palette_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
	gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(self->user_css),
	                                           GTK_STYLE_PROVIDER_PRIORITY_USER);
	apply_theme(self);
	g_signal_connect_object(self->app, "notify::theme", G_CALLBACK(on_theme_notify), self, 0);
	g_signal_connect_object(self->app, "plugin-show", G_CALLBACK(on_plugin_show), self, 0);
	g_signal_connect_object(self->app, "plugin-media-picker", G_CALLBACK(on_plugin_media_picker), self, 0);
}

/* ── toasts and errors ───────────────────────────────────────────────── */

/**
 * lattice_gtk_toast_new:
 * @text: plain text
 *
 * A toast that says @text.  A toast is one line; on a phone that is a few
 * words, so there the text wraps instead of ending in dots.
 *
 * Returns: (transfer full): the toast
 */
AdwToast *
lattice_gtk_toast_new(
	const gchar *text
){
	g_autofree gchar *escaped = g_markup_escape_text(text != NULL ? text : "", -1);
	AdwToast *toast = adw_toast_new(escaped);

	if (lattice_gtk_is_touch())
	{
		GtkWidget *label = gtk_label_new(text);
		glong length = g_utf8_strlen(text != NULL ? text : "", -1);

		/* a label that wraps asks for almost no width: "Saved" on two lines */
		gtk_label_set_width_chars(GTK_LABEL(label), (gint)CLAMP(length, 1, 14));
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_lines(GTK_LABEL(label), 5);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_widget_add_css_class(label, "heading");
		adw_toast_set_custom_title(toast, label);
	}
	return toast;
}

/*
 * lattice_gtk_toast:
 *
 * A transient message over the window.  @text is plain text from
 * liblattice (an error, a command's output) and is shown as such: a toast
 * title is markup unless told otherwise.
 */
void
lattice_gtk_toast(
	LatticeGtkBackend *self,
	const gchar       *text
){
	/* the editor-close smoke run reports what the user would have read */
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_EDITOR_CLOSE"), "1") == 0)
		g_print("gui-smoke: toast: %s\n", text != NULL ? text : "");
	adw_toast_overlay_add_toast(self->toasts, lattice_gtk_toast_new(text));
}

/*
 * lattice_gtk_group_set_title_plain:
 *
 * A preferences group's title is Pango markup and the widget has no
 * switch for that, so text that did not come from lattice's own source (a
 * room or display name, a user id, a plugin's name) is escaped here: a
 * name of `<a href="...">` stays those characters instead of becoming a
 * link, and "Tom & Jerry" no longer leaves the title empty.
 */
void
lattice_gtk_group_set_title_plain(
	GtkWidget   *group,
	const gchar *text
){
	g_autofree gchar *escaped = NULL;

	escaped = g_markup_escape_text(text != NULL ? text : "", -1);
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), escaped);
}

/*
 * lattice_gtk_group_set_description_plain:
 *
 * The same for a group's description (also markup, also without a
 * switch).
 */
void
lattice_gtk_group_set_description_plain(
	GtkWidget   *group,
	const gchar *text
){
	g_autofree gchar *escaped = NULL;

	escaped = g_markup_escape_text(text != NULL ? text : "", -1);
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group), escaped);
}

/*
 * lattice_gtk_status_page_set_description_plain:
 *
 * The same for a status page's description.  What a server says (an error's
 * text, a name) goes through one of these, never to the widget itself.
 */
void
lattice_gtk_status_page_set_description_plain(
	GtkWidget   *page,
	const gchar *text
){
	g_autofree gchar *escaped = NULL;

	escaped = g_markup_escape_text(text != NULL ? text : "", -1);
	adw_status_page_set_description(ADW_STATUS_PAGE(page), escaped);
}

static void
on_config_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;
	LatticeGtkBackend *self = g_task_get_source_object(task);
	const gchar *done = g_task_get_task_data(task);

	if (!lattice_config_save_finish(LATTICE_CONFIG(source), result, &error))
		lattice_gtk_toast(self, error->message);
	else if (done != NULL)
		lattice_gtk_toast(self, done);
}

/* A save nobody waited for (the zoom, a theme): the change is in force. */
static void
on_save_failed(
	LatticeConfig *config,
	const gchar   *message,
	gpointer       user_data
){
	(void)config;
	lattice_gtk_toast(LATTICE_GTK_BACKEND(user_data), message);
}

/*
 * lattice_gtk_save_config:
 *
 * Saves the configuration on lattice's I/O thread (never the UI thread);
 * a failure is a toast, and so is @done (nullable) on success.
 */
void
lattice_gtk_save_config(
	LatticeGtkBackend *self,
	const gchar       *done
){
	GTask *task;

	/* the task only carries the backend and the text to the callback */
	task = g_task_new(self, NULL, NULL, NULL);
	g_task_set_task_data(task, g_strdup(done), g_free);
	lattice_config_save_async(lattice_app_get_config(self->app), NULL, on_config_saved, task);
}

/* ── window ──────────────────────────────────────────────────────────── */

static void
on_action_preferences(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	(void)action;
	(void)param;
	lattice_gtk_show_preferences(LATTICE_GTK_BACKEND(user_data));
}

static void
on_action_security(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	lattice_gtk_security_show(LATTICE_GTK_BACKEND(user_data));
}

/* Screenshot only: a demo verification at the emoji step. */
static void
screenshot_verification(
	LatticeGtkBackend *self
){
	LatticeSecurityCenter *security;
	g_autoptr(LatticeVerificationSession) session = NULL;

	security = lattice_app_get_security(self->app);
	if (security == NULL)
		return;
	session = lattice_security_center_verify_device(security, "@alice:lattice.demo", "ALICEPHONE", NULL);
	if (session != NULL)
		lattice_gtk_verification_show(self, session);
}

/* Screenshot only: try to send in the demo's direct chat with Bob. */
static void
screenshot_unverified(
	LatticeGtkBackend *self
){
	if (!lattice_gtk_sidebar_select_room(self, "!dm-bob:lattice.demo"))
		return;
	lattice_gtk_composer_set_text(self->chat, "Are we still on for Saturday?");
	lattice_gtk_composer_send(self->chat);
}

static void
on_action_about(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	AdwDialog *about;

	(void)action;
	(void)param;
	self = LATTICE_GTK_BACKEND(user_data);
	about = adw_about_dialog_new();
	adw_about_dialog_set_application_name(ADW_ABOUT_DIALOG(about), "lattice");
	adw_about_dialog_set_version(ADW_ABOUT_DIALOG(about), lattice_get_version());
	adw_about_dialog_set_developer_name(ADW_ABOUT_DIALOG(about), "Zach Podbielniak");
	adw_about_dialog_set_license_type(ADW_ABOUT_DIALOG(about), GTK_LICENSE_AGPL_3_0);
	adw_about_dialog_set_comments(ADW_ABOUT_DIALOG(about), "A Matrix client, library first.");
	lattice_gtk_dialog_allow_narrow(about);
	adw_dialog_present(about, self->window);
}

/* Counts the labels under @widget whose text is @text. */
static guint
count_labels(
	GtkWidget   *widget,
	const gchar *text
){
	GtkWidget *child;
	guint n;

	n = (GTK_IS_LABEL(widget) && g_strcmp0(gtk_label_get_text(GTK_LABEL(widget)), text) == 0) ? 1 : 0;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_labels(child, text);
	return n;
}

/* Counts the widgets under @widget of @type. */
static guint
count_type(
	GtkWidget *widget,
	GType      type
){
	GtkWidget *child;
	guint n;

	n = G_TYPE_CHECK_INSTANCE_TYPE(widget, type) ? 1 : 0;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_type(child, type);
	return n;
}

/* Counts the widgets under @widget that carry the CSS class @name. */
static guint
count_class(
	GtkWidget   *widget,
	const gchar *name
){
	GtkWidget *child;
	guint n;

	n = gtk_widget_has_css_class(widget, name) ? 1 : 0;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_class(child, name);
	return n;
}

/* The most a row with read receipts gives its receipts column: the
 * row's width less its message content's (the first child). */
static gint
widest_receipt_slot(
	GtkWidget *widget
){
	GtkWidget *child;
	gint widest = 0;

	/* the content's margins (an own message's indent) are its too */
	if (gtk_widget_has_css_class(widget, "lattice-receipts-line") && gtk_widget_get_first_child(widget) != NULL)
	{
		GtkWidget *content = gtk_widget_get_first_child(widget);

		return gtk_widget_get_width(widget) - gtk_widget_get_width(content) - gtk_widget_get_margin_start(content) -
		       gtk_widget_get_margin_end(content);
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		widest = MAX(widest, widest_receipt_slot(child));
	return widest;
}

/*
 * smoke_send:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_SEND=1, --demo, headless): sends a
 * message from the open room's composer path.  The demo plays the server
 * and confirms it after LATTICE_DEMO_ACK_DELAY_MS, which turns the local
 * echo SENT in place; send_report() then says whether the row still
 * reads "Sending…" (GtkListView keeps a row's widgets when the same item
 * comes back, so a row that did not follow its item stayed stale).
 */
static void
smoke_send(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;

	if (self->chat == NULL || self->chat->controller == NULL)
		return;
	lattice_chat_controller_accept_unverified(self->chat->controller);
	if (!lattice_chat_controller_send_text(self->chat->controller, "gui-smoke: a sent message", &feedback, &error))
		g_print("gui-smoke: send failed: %s\n", error->message);

	/* Ctrl+V with an image on the clipboard (a screenshot tool's copy):
	 * the composer's own paste handler, as a key press reaches it */
	{
		static const guint8 pixels[4 * 4 * 4] = { 0x40, 0x80, 0xc0, 0xff };
		g_autoptr(GBytes) bytes = g_bytes_new_static(pixels, sizeof pixels);
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new(4, 4, GDK_MEMORY_R8G8B8A8, bytes, 16);

		gdk_clipboard_set_texture(gtk_widget_get_clipboard(GTK_WIDGET(self->chat->text)), texture);
		g_signal_emit_by_name(self->chat->text, "paste-clipboard");
	}
	/* C-c ' (doom): the draft to $VISUAL (the smoke's stand-in editor)
	 * and back, typed through the window's key path */
	{
		gboolean handled;

		lattice_gtk_composer_set_text(self->chat, "before the editor");
		lattice_gtk_composer_focus(self->chat);
		handled = lattice_gtk_keys_feed_name(self, "C-c", TRUE) && lattice_gtk_keys_feed_name(self, "'", TRUE);
		g_print("gui-smoke: C-c ' %s\n", handled ? "handled" : "not handled");
	}
}

/* The room list's vertical adjustment, or NULL. */
static GtkAdjustment *
rooms_adjustment(
	LatticeGtkBackend *self
){
	GtkWidget *scroller;

	if (self->room_view == NULL)
		return NULL;
	scroller = gtk_widget_get_ancestor(GTK_WIDGET(self->room_view), GTK_TYPE_SCROLLED_WINDOW);
	return (scroller != NULL) ? gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)) : NULL;
}

/*
 * rooms_scroll_then_move:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_ROOMS=1, a short window): scrolls the
 * room list to its end, then gives the bottom room the newest activity,
 * the way a sync with a new message in it does, so it moves to the top.
 * rooms_report() then says whether the list kept its place.  (Reported as
 * one span over the rows on screen, such a move made GtkListView lose its
 * anchor and jump back on every busy sync.)
 */
static gboolean
rooms_scroll_then_move(
	gpointer user_data
){
	LatticeGtkBackend *self;
	GtkAdjustment *adj;
	GListModel *rooms;
	guint n;

	self = LATTICE_GTK_BACKEND(user_data);
	adj = rooms_adjustment(self);
	rooms = G_LIST_MODEL(self->rooms);
	n = (rooms != NULL) ? g_list_model_get_n_items(rooms) : 0;
	if (adj == NULL || n < 2)
		return G_SOURCE_REMOVE;
	lattice_gtk_sidebar_user_scrolled(self);
	gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
	g_object_set_data(G_OBJECT(self->window), "lattice-smoke-rooms-before",
	                  GINT_TO_POINTER((gint)gtk_adjustment_get_value(adj)));
	{
		g_autoptr(LatticeRoomListItem) last = g_list_model_get_item(rooms, n - 1);
		g_autoptr(LatticeRoomData) data = lattice_room_data_new(lattice_room_list_item_get_room_id(last),
		                                                        lattice_room_list_item_get_name(last));

		lattice_room_data_set_activity(data, g_get_real_time() / 1000, "gui-smoke: new activity");
		lattice_room_data_set_flags(data, lattice_room_list_item_get_flags(last) & ~LATTICE_ROOM_FLAGS_LOW_PRIORITY);
		lattice_room_data_set_counts(data, 1, 0);
		lattice_room_list_model_update_room(self->rooms, data);
	}
	return G_SOURCE_REMOVE;
}

/* In how many batches rooms_stream_in() brings its rooms */
#define SMOKE_ROOM_BATCHES (10)

/*
 * rooms_stream_in:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_ROOMS=start): rooms arriving the way
 * a first sync lists them, a batch at a time, each newer than the last
 * (so each lands above the ones already shown).  Nobody scrolled, so the
 * list must still show its top: rooms_report() prints where it is.
 */
static gboolean
rooms_stream_in(
	gpointer user_data
){
	LatticeGtkBackend *self = LATTICE_GTK_BACKEND(user_data);
	gint batch = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self->window), "lattice-smoke-batch"));
	gint64 now = g_get_real_time() / 1000;
	gint i;

	/* a signed-in start: an empty list, nothing selected */
	if (batch == 0)
	{
		g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);

		for (i = 0; i < (gint)g_list_model_get_n_items(G_LIST_MODEL(self->rooms)); i++)
		{
			g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->rooms), (guint)i);

			g_ptr_array_add(ids, g_strdup(lattice_room_list_item_get_room_id(room)));
		}
		lattice_gtk_chat_open_room(self->chat, NULL);
		gtk_single_selection_set_selected(self->room_selection, GTK_INVALID_LIST_POSITION);
		for (i = 0; i < (gint)ids->len; i++)
			lattice_room_list_model_remove_room(self->rooms, g_ptr_array_index(ids, i));
	}
	/* a batch: new rooms with activity anywhere in the last weeks, and
	 * rooms already listed getting newer messages (they move up) */
	for (i = 0; i < 12; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!smoke-%d-%d:lattice.demo", batch, i);
		g_autofree gchar *name = g_strdup_printf("Streamed room %d.%d", batch, i);
		g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, name);

		lattice_room_data_set_activity(data, now - (gint64)g_random_int_range(0, 30 * 24 * 3600) * 1000,
		                               "arrived in a sync");
		lattice_room_list_model_update_room(self->rooms, data);
	}
	for (i = 0; batch > 0 && i < 4; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!smoke-%d-%d:lattice.demo", g_random_int_range(0, batch),
		                                       g_random_int_range(0, 12));
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, id);
		g_autoptr(LatticeRoomData) data = NULL;

		if (room == NULL)
			continue;
		data = lattice_room_data_new(id, lattice_room_list_item_get_name(room));
		lattice_room_data_set_activity(data, now + batch * 10 + i, "a new message");
		lattice_room_list_model_update_room(self->rooms, data);
	}
	/* a room is picked while the others still arrive: "near", one on screen,
	 * which is no scrolling, or "far", the last, where the list has to go */
	if (batch == 4 && g_getenv("LATTICE_GUI_SMOKE_PICK") != NULL && g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PICK"), "none") != 0)
	{
		gboolean far = g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PICK"), "far") == 0;
		guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->rooms), far ? n - 1 : 1);

		(void)lattice_gtk_sidebar_select_room(self, lattice_room_list_item_get_room_id(room));
	}
	g_object_set_data(G_OBJECT(self->window), "lattice-smoke-batch", GINT_TO_POINTER(batch + 1));
	return batch + 1 < SMOKE_ROOM_BATCHES ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* The texts of the labels with CSS class @name under @widget, in order. */
static void
collect_class_texts(
	GtkWidget   *widget,
	const gchar *name,
	GString     *out
){
	GtkWidget *child;

	if (GTK_IS_LABEL(widget) && gtk_widget_has_css_class(widget, name) && gtk_widget_get_mapped(widget))
		g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", gtk_label_get_text(GTK_LABEL(widget)));
	if (GTK_IS_BUTTON(widget) && g_strcmp0(name, "button") == 0)
		g_string_append_printf(out, "%s%s", out->len > 0 ? ", " : "", gtk_button_get_label(GTK_BUTTON(widget)));
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		collect_class_texts(child, name, out);
}

static gboolean on_window_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
                              GdkModifierType state, gpointer user_data);

/*
 * smoke_feed:
 *
 * One smoke key the way a real one goes: a "C-<letter>" first through
 * the window-wide shortcuts (on_window_key(), which would take Ctrl+K
 * for the room search), then the key system.
 */
static void
smoke_feed(
	LatticeGtkBackend *self,
	const gchar       *key,
	gboolean           typing
){
	if (lattice_gtk_stickers_feed_name(self->chat, key))
		return;
	if (strlen(key) == 3 && key[0] == 'C' && key[1] == '-' && g_ascii_isalpha(key[2]) &&
	    on_window_key(NULL, gdk_unicode_to_keyval((guint)key[2]), 0, GDK_CONTROL_MASK, self))
		return;
	lattice_gtk_keys_feed_name(self, key, typing);
}

/* The first message label (.lattice-body, selectable) under @widget with text. */
static GtkWidget *
smoke_find_body(
	GtkWidget *widget
){
	GtkWidget *child;

	if (GTK_IS_LABEL(widget) && gtk_widget_has_css_class(widget, "lattice-body") &&
	    gtk_label_get_selectable(GTK_LABEL(widget)) && g_utf8_strlen(gtk_label_get_text(GTK_LABEL(widget)), -1) > 8)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = smoke_find_body(child);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/* What the clipboard holds, for the copy check. */
static void
smoke_clipboard_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);

	(void)user_data;
	g_print("gui-smoke: clipboard \"%s\"\n", text != NULL ? text : "");
}

/*
 * smoke_keys_typed:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_KEYS="C-x" or "C-x C-f l a t", with
 * LATTICE_GUI_SMOKE_TYPING=0 for the normal state, LATTICE_GUI_SMOKE_SELECT=N
 * to select a message's first N characters first): the keys go through
 * the same path as real ones (lattice_gtk_keys_feed_name()); it reports
 * what the minibuffer shows: its state, the prompt, the input, the
 * matches and the hints.
 */
static gboolean smoke_keys_report(gpointer user_data);
static gboolean screenshot_tick(gpointer user_data);

/* How long the keys run waits for a search's or a query's results. */
#define SMOKE_SETTLE_DEADLINE_US (10 * G_USEC_PER_SEC)

/* LATTICE_GUI_SMOKE_FETCH_S=N: how long to wait for a search to finish
 * fetching older messages (0: not at all, for a picture of it running). */
static guint
smoke_fetch_s(void)
{
	const gchar *text = g_getenv("LATTICE_GUI_SMOKE_FETCH_S");
	guint64 s;

	return text != NULL && g_ascii_string_to_unsigned(text, 10, 0, 3600, &s, NULL) ? (guint)s : 0;
}

/* Nothing owed any more: no search prompt waiting for its results or for
 * how far back they reach, no query pane running its query. */
static gboolean
smoke_keys_settled(
	LatticeGtkBackend *self
){
	LatticeSearchReach *reach = self->commands != NULL ? lattice_commands_get_search_reach(self->commands) : NULL;

	if (self->commands != NULL && lattice_commands_get_searching(self->commands))
		return FALSE;
	if (reach != NULL && (lattice_search_reach_get_state(reach) == LATTICE_SEARCH_REACH_UNKNOWN ||
	                      (smoke_fetch_s() > 0 && lattice_search_reach_get_fetching(reach))))
		return FALSE;
	return !lattice_gtk_query_running(self);
}

/* Polls on the main loop until smoke_keys_settled() (or the deadline,
 * said in the log), then runs the waiting step. */
static gboolean
smoke_keys_settle(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GSourceFunc next;

	if (!smoke_keys_settled(self))
	{
		gint64 limit = MAX(SMOKE_SETTLE_DEADLINE_US, (gint64)smoke_fetch_s() * G_USEC_PER_SEC);

		if (g_get_monotonic_time() - self->smoke_settle_since < limit)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: keys: results still pending after %d s\n", (gint)(limit / G_USEC_PER_SEC));
	}
	next = self->smoke_settle_next;
	self->smoke_settle_next = NULL;
	if (next != NULL)
		next(self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_glide_layout:
 *
 * LATTICE_GUI_SMOKE_GLIDE_LAYOUT=1: the transcript's first move after the
 * keys meets a layout that changes, as a row measured just then does.
 */
static void
smoke_glide_layout(
	GtkAdjustment *adj,
	gpointer       user_data
){
	g_signal_handlers_disconnect_by_func(adj, smoke_glide_layout, user_data);
	g_print("gui-smoke: layout changed %.0f px above the bottom\n",
	        gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) - gtk_adjustment_get_value(adj));
	g_object_notify(G_OBJECT(adj), "upper");
}

/* LATTICE_GUI_SMOKE_WAIT_MS passed (the least wait): now until settled. */
static gboolean
smoke_keys_settle_start(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	self->smoke_settle_since = g_get_monotonic_time();
	g_timeout_add(50, smoke_keys_settle, self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_keys_wait:
 *
 * Runs @next once LATTICE_GUI_SMOKE_WAIT_MS has passed and a search's or a
 * query's results have arrived (up to SMOKE_SETTLE_DEADLINE_US more): the
 * results come from the query engine's thread, later on a loaded machine,
 * so a fixed delay alone sampled them too early.
 */
static void
smoke_keys_wait(
	LatticeGtkBackend *self,
	GSourceFunc        next
){
	self->smoke_settle_next = next;
	g_timeout_add((guint)g_ascii_strtoull(g_getenv("LATTICE_GUI_SMOKE_WAIT_MS"), NULL, 10), smoke_keys_settle_start,
	              self);
}

/* After LATTICE_GUI_SMOKE_WAIT_MS and the results: more keys, the query
 * pane, then (once that is done too) the report. */
static gboolean
smoke_keys_after(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	const gchar *after = g_getenv("LATTICE_GUI_SMOKE_KEYS_AFTER");
	const gchar *query = g_getenv("LATTICE_GUI_SMOKE_QUERY");
	guint i;

	if (after != NULL)
	{
		g_auto(GStrv) keys = g_strsplit(after, " ", -1);

		for (i = 0; keys[i] != NULL; i++)
			if (*keys[i] != '\0')
				smoke_feed(self, keys[i], g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TYPING"), "0") != 0);
	}
	if (query != NULL)
		lattice_gtk_query_open(self, query);
	smoke_keys_wait(self, smoke_keys_report);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_keys_typed:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_KEYS="C-x" or "C-x C-f l a t", with
 * LATTICE_GUI_SMOKE_TYPING=0 for the normal state, LATTICE_GUI_SMOKE_SELECT=N
 * to select a message's first N characters first): the keys go through
 * the same path as real ones (lattice_gtk_keys_feed_name()); it reports
 * what the minibuffer shows: its state, the prompt, the input, the
 * matches and the hints.  With LATTICE_GUI_SMOKE_WAIT_MS (a search, whose
 * results come later) it waits, feeds LATTICE_GUI_SMOKE_KEYS_AFTER, opens
 * the query pane with LATTICE_GUI_SMOKE_QUERY, waits again, then reports.
 * LATTICE_GUI_SMOKE_FOLDER="NAME=QUERY" first makes a smart folder and
 * chooses its row in the room list.  In the signed-in run
 * (LATTICE_GUI_SMOKE=1) the keys come once the rooms are there, and the
 * picture after them.
 */
static gboolean
smoke_keys_typed(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_auto(GStrv) keys = g_strsplit(g_getenv("LATTICE_GUI_SMOKE_KEYS"), " ", -1);
	gboolean typing = g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TYPING"), "0") != 0;
	guint i;

	if (typing && self->chat != NULL)
		lattice_gtk_composer_focus(self->chat);
	/* LATTICE_GUI_SMOKE_SELECT=N: the first N characters of a message selected */
	if (g_getenv("LATTICE_GUI_SMOKE_SELECT") != NULL && self->chat != NULL)
	{
		GtkWidget *label = smoke_find_body(GTK_WIDGET(self->chat->view));

		if (label != NULL)
		{
			gtk_widget_grab_focus(label);
			gtk_label_select_region(GTK_LABEL(label), 0, (gint)g_ascii_strtoll(g_getenv("LATTICE_GUI_SMOKE_SELECT"), NULL, 10));
			g_print("gui-smoke: selected in \"%s\"\n", gtk_label_get_text(GTK_LABEL(label)));
		}
	}
	/* LATTICE_GUI_SMOKE_FOLDER="NAME=QUERY": a smart folder, then its row
	 * chosen in the room list, as a click does (the query pane opens) */
	if (g_getenv("LATTICE_GUI_SMOKE_FOLDER") != NULL && strchr(g_getenv("LATTICE_GUI_SMOKE_FOLDER"), '=') != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(g_getenv("LATTICE_GUI_SMOKE_FOLDER"), "=", 2);
		g_autoptr(GError) error = NULL;
		LatticeSmartFolder *folder;
		GListModel *list = G_LIST_MODEL(self->room_selection);
		guint n = list != NULL ? g_list_model_get_n_items(list) : 0;
		guint at;

		folder = lattice_smart_folders_add(lattice_app_get_smart_folders(self->app), parts[0], parts[1], &error);
		if (folder == NULL)
			g_print("gui-smoke: smart folder refused: %s\n", error->message);
		for (at = 0; folder != NULL && at < n; at++)
		{
			g_autoptr(LatticeRoomListItem) row = g_list_model_get_item(list, at);

			if (g_strcmp0(lattice_room_list_item_get_smart_folder_id(row), lattice_smart_folder_get_id(folder)) == 0)
			{
				g_print("gui-smoke: smart folder \"%s\" is row %u of the room list\n",
				        lattice_room_list_item_get_name(row), at);
				gtk_single_selection_set_selected(self->room_selection, at);
				break;
			}
		}
	}
	if (g_getenv("LATTICE_GUI_SMOKE_GLIDE_LAYOUT") != NULL && self->chat != NULL)
		g_signal_connect_after(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller)),
		                       "value-changed", G_CALLBACK(smoke_glide_layout), self);
	for (i = 0; keys[i] != NULL; i++)
		if (*keys[i] != '\0')
			smoke_feed(self, keys[i], typing);
	if (g_getenv("LATTICE_GUI_SMOKE_WAIT_MS") != NULL)
	{
		smoke_keys_wait(self, smoke_keys_after);
		return G_SOURCE_REMOVE;
	}
	return smoke_keys_report(self);
}

/* What the minibuffer (and the query pane) shows now. */
static gboolean
smoke_keys_report(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeMinibuffer *mb = self->minibuffer;
	GPtrArray *hints;
	g_autoptr(GString) first = g_string_new(NULL);
	guint i;

	hints = lattice_minibuffer_get_hints(mb);
	for (i = 0; i < lattice_minibuffer_get_n_matches(mb) && i < 3; i++)
		g_string_append_printf(first, "%s%s", i > 0 ? ", " : "",
		                       lattice_candidate_get_label(lattice_minibuffer_get_match(mb, i)));
	g_print("gui-smoke: room %s\n", self->chat != NULL && self->chat->room_id != NULL ? self->chat->room_id : "-");
	if (self->chat != NULL)
		lattice_gtk_composer_completion_smoke(self->chat);
	g_print("gui-smoke: room list %d px wide, ui.sidebar_width %d\n",
	        gtk_widget_get_width(adw_overlay_split_view_get_sidebar(self->split)),
	        (gint)lattice_config_get_int(lattice_app_get_config(self->app), "ui.sidebar_width"));
	if (self->chat != NULL && self->chat->scroller != NULL)
	{
		GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller));

		g_print("gui-smoke: transcript scrolled to %.0f of %.0f\n", gtk_adjustment_get_value(adj),
		        gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
	}
	{
		LatticeTimelineItem *selected = lattice_gtk_cursor_item(self);
		LatticeGtkChat *pane = lattice_gtk_cursor_pane(self);
		GtkWidget *row = pane != NULL ? lattice_gtk_cursor_row(pane) : NULL;

		g_print("gui-smoke: selected %s in the %s, row %s\n",
		        selected != NULL ? lattice_timeline_item_get_event_id(selected) : "nothing",
		        self->cursor_in_thread ? "thread" : "room",
		        row == NULL ? "not shown" : gtk_widget_has_css_class(row, "lattice-row-cursor") ? "marked" : "unmarked");
		if (pane != NULL && pane->buffer != NULL)
		{
			GtkTextIter a;
			GtkTextIter b;
			g_autofree gchar *typed = NULL;
			GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self->window));

			gtk_text_buffer_get_bounds(pane->buffer, &a, &b);
			typed = gtk_text_buffer_get_text(pane->buffer, &a, &b, FALSE);
			g_print("gui-smoke: composer \"%s\", keyboard in %s\n", typed,
			        focus == NULL ? "nothing" : GTK_IS_TEXT_VIEW(focus) ? "a composer"
			        : focus == GTK_WIDGET(pane->view) ? "the transcript" : G_OBJECT_TYPE_NAME(focus));
		}
		if (pane != NULL && pane->controller != NULL)
			g_print("gui-smoke: replying to %s, editing %s, menu %s\n",
			        lattice_chat_controller_get_reply_to(pane->controller) != NULL
			        ? lattice_chat_controller_get_reply_to(pane->controller) : "nothing",
			        lattice_chat_controller_get_editing(pane->controller) != NULL
			        ? lattice_chat_controller_get_editing(pane->controller) : "nothing",
			        pane->menu != NULL && gtk_widget_get_visible(pane->menu) ? "open" : "closed");
	}
	g_print("gui-smoke: minibuffer %s, prompt \"%s\", input \"%s\", %u matches (%s), %u hints, sequence %s\n",
	        lattice_minibuffer_get_state(mb) == LATTICE_MINIBUFFER_PROMPT ? "prompt"
	        : lattice_minibuffer_get_state(mb) == LATTICE_MINIBUFFER_ECHO ? "echo"
	        : lattice_minibuffer_get_state(mb) == LATTICE_MINIBUFFER_MESSAGE ? "message" : "hidden",
	        lattice_minibuffer_get_prompt(mb) != NULL ? lattice_minibuffer_get_prompt(mb) : "",
	        lattice_minibuffer_get_input(mb), lattice_minibuffer_get_n_matches(mb), first->str,
	        hints != NULL ? hints->len : 0u,
	        lattice_minibuffer_get_sequence(mb) != NULL ? lattice_minibuffer_get_sequence(mb) : "-");
	{
		g_autofree gchar *stickers = lattice_gtk_stickers_describe(self->chat);

		g_print("gui-smoke: sticker picker: %s\n", stickers != NULL ? stickers : "closed");
	}
	g_print("gui-smoke: minibuffer selected %d\n", (gint)lattice_minibuffer_get_selected(mb));
	if (lattice_minibuffer_get_note(mb) != NULL)
		g_print("gui-smoke: minibuffer note \"%s\"\n", lattice_minibuffer_get_note(mb));
	if (lattice_minibuffer_get_message(mb) != NULL)
		g_print("gui-smoke: message \"%s\"\n", lattice_minibuffer_get_message(mb));
	if (self->query_status != NULL)
		g_print("gui-smoke: query pane \"%s\"\n", gtk_label_get_text(GTK_LABEL(self->query_status)));
	if (g_getenv("LATTICE_GUI_SMOKE_SELECT") != NULL)
		gdk_clipboard_read_text_async(gtk_widget_get_clipboard(self->window), NULL, smoke_clipboard_read, NULL);
	/* the signed-in run waits for this with its picture (smoke_tick()) */
	if (self->smoke)
		g_timeout_add(400, screenshot_tick, self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_player:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_PLAYER=1, --demo): a video player
 * (the demo has no video to fetch, so a stream is handed to it): the
 * fullscreen button, fullscreen moves the stream into the fullscreen
 * window, leaving it brings the stream back; the volume control is
 * GtkVideo's (GtkMediaControls).  One step per timeout, for the window
 * manager.
 */
static gboolean
smoke_player(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static AdwDialog *dialog = NULL;
	static guint step = 0;
	g_autofree gchar *state = NULL;

	if (dialog == NULL)
	{
		g_autoptr(GtkMediaStream) stream = gtk_media_file_new();

		dialog = lattice_gtk_player_open(self, NULL, "clip.webm", FALSE);
		lattice_gtk_player_play_stream(dialog, stream);
		g_timeout_add(200, smoke_player, self);
		return G_SOURCE_REMOVE;
	}
	state = lattice_gtk_player_describe(dialog);
	if (step == 0)
	{
		g_print("gui-smoke: player opened: %s, volume control %s\n", state,
		        count_type(GTK_WIDGET(dialog), GTK_TYPE_MEDIA_CONTROLS) > 0 ? "yes" : "no");
		lattice_gtk_player_fullscreen(dialog);
	}
	else if (step == 1)
	{
		g_print("gui-smoke: player fullscreen: %s\n", state);
		lattice_gtk_player_fullscreen(dialog);
	}
	else
	{
		g_print("gui-smoke: player back: %s\n", state);
		return G_SOURCE_REMOVE;
	}
	step++;
	g_timeout_add(300, smoke_player, self);
	return G_SOURCE_REMOVE;
}

/* The second step of smoke_focus(): after the idle that hands over focus. */
static gboolean
smoke_focus_check(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	GtkWidget *focus = gtk_root_get_focus(gtk_widget_get_root(GTK_WIDGET(self->chat->text)));

	/* the window's focus widget (has-focus also wants an active window,
	 * which a headless one need not be) */
	g_print("gui-smoke: room chosen: %s, composer focused: %s (%s)\n",
	        self->chat->room_id != NULL ? self->chat->room_id : "(none)",
	        focus == GTK_WIDGET(self->chat->text) ? "yes" : "no",
	        focus != NULL ? G_OBJECT_TYPE_NAME(focus) : "nothing");
	return G_SOURCE_REMOVE;
}

/*
 * smoke_focus:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_FOCUS=1, --demo): the keyboard is in
 * the room search; Enter on the "Weekend plans" row of the list (its
 * ::activate) opens it and puts the cursor in its composer.  (A pointer
 * click takes the same path from the list's capture controller; a real
 * pointer cannot be sent headless.)
 */
static gboolean
smoke_focus(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GListModel *rows = G_LIST_MODEL(self->room_selection);
	guint i;

	gtk_widget_grab_focus(self->room_search);
	for (i = 0; i < g_list_model_get_n_items(rows); i++)
	{
		g_autoptr(GObject) row = g_list_model_get_item(rows, i);

		if (LATTICE_IS_ROOM_LIST_ITEM(row) &&
		    g_strcmp0(lattice_room_list_item_get_room_id(LATTICE_ROOM_LIST_ITEM(row)), "!weekend:lattice.demo") == 0)
		{
			gtk_single_selection_set_selected(self->room_selection, i);
			g_signal_emit_by_name(self->room_view, "activate", i);
			break;
		}
	}
	g_timeout_add(200, smoke_focus_check, self);
	return G_SOURCE_REMOVE;
}

/*
 * apply_window_buttons:
 *
 * ui.window_buttons on this display: whether header bars draw minimize,
 * maximize and close (lattice_window_buttons_shown(): auto hides them
 * under a tiling window manager).  Through `gtk-decoration-layout`, as
 * clawtilla's GTK client does: every header bar's window controls read
 * it (the panes', dialogs', the preferences'), so one write reaches all,
 * and it is the setting a tiling user would have put in settings.ini by
 * hand.  ":" draws nothing on either side.  Shown is a reset, not a
 * write: the desktop's own layout (GNOME's "appmenu:close", a
 * left-handed one) applies then.
 */
static void
apply_window_buttons(
	LatticeGtkBackend *self
){
	GtkSettings *settings = gtk_settings_get_default();
	g_autofree gchar *value = lattice_config_get_string(lattice_app_get_config(self->app), "ui.window_buttons");

	if (settings == NULL)
		return;
	if (lattice_window_buttons_shown(lattice_window_buttons_from_string(value), NULL))
		gtk_settings_reset_property(settings, "gtk-decoration-layout");
	else
		g_object_set(settings, "gtk-decoration-layout", ":", NULL);
}

#if defined(GDK_WINDOWING_MACOS) && GTK_CHECK_VERSION(4, 22, 0)
/*
 * A dialog grows while it fades in and shrinks while it closes, and every
 * letter on it is drawn anew for each size: 35 ms or so a frame for the
 * preferences on a Retina screen, twice what a frame has.  With "reduced
 * motion" libadwaita only fades, which costs next to nothing.  Set for
 * this process only.
 */
static void
apply_reduced_motion(void)
{
	GtkSettings *settings = gtk_settings_get_default();

	if (settings != NULL)
		g_object_set(settings, "gtk-interface-reduced-motion", GTK_REDUCED_MOTION_REDUCE, NULL);
}
#endif

static void
on_window_buttons_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	apply_window_buttons(user_data);
}

/* gui-smoke: what the clipboard holds after Copy image */
static void
on_smoke_viewer_clipboard(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result, &error);

	(void)user_data;
	if (texture == NULL)
		g_print("gui-smoke: viewer copied: nothing (%s)\n", error != NULL ? error->message : "empty");
	else
		g_print("gui-smoke: viewer copied: an image %dx%d\n", gdk_texture_get_width(texture),
		        gdk_texture_get_height(texture));
}

/* gui-smoke: still running well after the viewer closed */
static gboolean
smoke_viewer_closed(
	gpointer user_data
){
	(void)user_data;
	g_print("gui-smoke: viewer closed\n");
	return G_SOURCE_REMOVE;
}

/* gui-smoke: the first widget under @widget with the CSS class, or NULL */
static GtkWidget *
smoke_find_class(
	GtkWidget   *widget,
	const gchar *cls
){
	GtkWidget *child;

	if (gtk_widget_has_css_class(widget, cls))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = smoke_find_class(child, cls);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/*
 * smoke_send_later:
 *
 * make gui-smoke, signed in to the mock homeserver: types a message,
 * lists the Send later menu's presets, presses "In 30 minutes", and
 * returns TRUE once the composer shows "Scheduled (1)" (or after 10 s,
 * saying it did not).  FALSE while it waits.
 */
static gboolean
smoke_send_later(
	LatticeGtkBackend *self
){
	static gint64 started;
	GtkWidget *menu;
	GtkWidget *box;
	GtkWidget *b;
	GString *presets;
	GtkWidget *first = NULL;

	if (started == 0)
	{
		started = g_get_monotonic_time();
		menu = smoke_find_class(GTK_WIDGET(self->window), "lattice-send-later");
		box = menu != NULL && gtk_menu_button_get_popover(GTK_MENU_BUTTON(menu)) != NULL
		      ? gtk_popover_get_child(gtk_menu_button_get_popover(GTK_MENU_BUTTON(menu))) : NULL;
		presets = g_string_new(NULL);
		for (b = box != NULL ? gtk_widget_get_first_child(box) : NULL; b != NULL; b = gtk_widget_get_next_sibling(b))
			if (GTK_IS_BUTTON(b) && g_object_get_data(G_OBJECT(b), "lattice-when") != NULL)
			{
				g_string_append_printf(presets, "%s%s", presets->len > 0 ? ", " : "",
				                       gtk_button_get_label(GTK_BUTTON(b)));
				if (first == NULL)
					first = b;
			}
		g_print("gui-smoke: send later menu: %s\n", presets->str);
		g_string_free(presets, TRUE);
		if (first == NULL)
			return TRUE;
		lattice_gtk_composer_set_text(self->chat, "see you at standup");
		g_signal_emit_by_name(first, "clicked");
		return FALSE;
	}
	if (self->chat->scheduled_button != NULL && gtk_widget_get_visible(self->chat->scheduled_button))
	{
		g_print("gui-smoke: scheduled button: %s\n", gtk_button_get_label(GTK_BUTTON(self->chat->scheduled_button)));
		return TRUE;
	}
	if (g_get_monotonic_time() - started < 10 * G_USEC_PER_SEC)
		return FALSE;
	g_print("gui-smoke: scheduled button: not shown\n");
	return TRUE;
}

/*
 * smoke_status:
 *
 * make gui-smoke, signed in: the Profile dialog's Status row.  With
 * security.send_presence off its apply is refused and nothing is set;
 * with it on, the status is set.  Prints both, closes the dialog.
 */
static void
smoke_status(
	LatticeGtkBackend *self
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	GtkWidget *row;
	GtkWidget *dialog;

	lattice_gtk_profile_dialog(self);
	row = smoke_find_class(GTK_WIDGET(self->window), "lattice-status-row");
	if (row == NULL || account == NULL)
	{
		g_print("gui-smoke: status row: not shown\n");
		return;
	}
	gtk_editable_set_text(GTK_EDITABLE(row), "at lunch");
	g_signal_emit_by_name(row, "apply");
	g_print("gui-smoke: status row: sharing off: %s\n",
	        lattice_account_get_status_message(account) == NULL ? "refused" : "set");
	(void)lattice_config_set_boolean(config, "security.send_presence", TRUE, NULL);
	g_signal_emit_by_name(row, "apply");
	g_print("gui-smoke: status row: sharing on: %s\n",
	        lattice_account_get_status_message(account) != NULL ? lattice_account_get_status_message(account) : "-");
	(void)lattice_config_set_boolean(config, "security.send_presence", FALSE, NULL);
	dialog = gtk_widget_get_ancestor(row, ADW_TYPE_DIALOG);
	if (dialog != NULL)
		adw_dialog_force_close(ADW_DIALOG(dialog));
}

static void smoke_find_rows(GtkWidget *w, GPtrArray *out);

/* gui-smoke: whether a visible widget under @widget has every class */
static gboolean
smoke_has_visible_class(
	GtkWidget   *widget,
	const gchar *cls,
	const gchar *cls2
){
	GtkWidget *child;

	if (!gtk_widget_get_visible(widget))
		return FALSE;
	if (gtk_widget_has_css_class(widget, cls) && (cls2 == NULL || gtk_widget_has_css_class(widget, cls2)))
		return TRUE;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (smoke_has_visible_class(child, cls, cls2))
			return TRUE;
	return FALSE;
}

/* gui-smoke: the row of @event_id in the open room, or NULL */
static GtkWidget *
smoke_row_for(
	LatticeGtkBackend *self,
	const gchar       *event_id
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	guint i;

	smoke_find_rows(GTK_WIDGET(self->chat->view), rows);
	for (i = 0; i < rows->len; i++)
	{
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(g_ptr_array_index(rows, i)), "lattice-item");

		if (item != NULL && g_strcmp0(lattice_timeline_item_get_event_id(item), event_id) == 0)
			return g_ptr_array_index(rows, i);
	}
	return NULL;
}

/* gui-smoke: whether a mapped (on screen) widget under @widget has the class */
static gboolean
smoke_has_mapped_class(
	GtkWidget   *widget,
	const gchar *cls
){
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget))
		return FALSE;
	if (gtk_widget_has_css_class(widget, cls))
		return TRUE;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (smoke_has_mapped_class(child, cls))
			return TRUE;
	return FALSE;
}

/* gui-smoke (presence run): the stand-in pop-out (a game's, a video's) */
static GtkWidget *
smoke_popout(
	LatticeGtkBackend *self
){
	return g_object_get_data(G_OBJECT(self->window), "lattice-smoke-popout");
}

/* gui-smoke (presence run): unlocked again, the pop-out is back and the
 * recovery key that arrived while locked is shown now */
static gboolean
smoke_unlocked_check(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));

	/* the stack's page, not mapped-ness: its crossfade maps both a while */
	g_print("gui-smoke: unlocked: pop-out shown %s, recovery key shown %s, lock page shown %s\n",
	        smoke_popout(self) != NULL && gtk_widget_get_visible(smoke_popout(self)) ? "yes" : "no",
	        dialog != NULL && g_object_get_data(G_OBJECT(dialog), "lattice-key-view") != NULL ? "yes" : "no",
	        self->lock_stack != NULL &&
	        g_strcmp0(gtk_stack_get_visible_child_name(GTK_STACK(self->lock_stack)), "locked") == 0 ? "yes" : "no");
	return G_SOURCE_REMOVE;
}

static gboolean smoke_unlock(gpointer user_data);

static void
on_smoke_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	static guint tries;

	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
	{
		/* the lock may still be reading what it keeps: try again a few
		 * times before calling it a failure */
		if (++tries < 10)
		{
			g_timeout_add(300, smoke_unlock, self);
			return;
		}
		g_print("gui-smoke: unlocked: could not unlock: %s\n", error->message);
		return;
	}
	g_timeout_add(300, smoke_unlocked_check, self);
}

/* gui-smoke (presence run): the PIN smoke_presence() set */
static gboolean
smoke_unlock(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	lattice_app_lock_unlock_async(lattice_app_get_app_lock(self->app), "2468", NULL, on_smoke_unlocked, self);
	return G_SOURCE_REMOVE;
}

/* gui-smoke (presence run): dialogs that async results presented behind
 * the lock page are not over it; the recovery key waits; then unlock */
static gboolean
smoke_locked_dialogs(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	g_print("gui-smoke: locked: late dialog shown %s, recovery keys waiting %u\n",
	        adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) != NULL ? "yes" : "no",
	        self->lock_keys != NULL ? self->lock_keys->len : 0);
	return smoke_unlock(self);
}

/* gui-smoke (presence run): locked, nothing of a person's presence or
 * status may be on screen; the lock page is; the pop-out is hidden */
static gboolean
smoke_locked_check(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	AdwDialog *late;
	static guint fading;

	/* the lock page fades in over the window: on a busy computer that takes
	 * longer than it should.  What shows once it has is what counts */
	if (self->lock_stack != NULL && gtk_stack_get_transition_running(GTK_STACK(self->lock_stack)) && fading++ < 30)
		return G_SOURCE_CONTINUE;
	g_print("gui-smoke: locked: presence dots shown %s, header shown %s, lock page shown %s\n",
	        smoke_has_mapped_class(GTK_WIDGET(self->window), "lattice-presence-dot") ? "yes" : "no",
	        gtk_widget_get_mapped(GTK_WIDGET(self->chat->title)) ? "yes" : "no",
	        self->lock_page != NULL && gtk_widget_get_mapped(self->lock_page) ? "yes" : "no");
	g_print("gui-smoke: locked: pop-out shown %s\n",
	        smoke_popout(self) != NULL && gtk_widget_get_visible(smoke_popout(self)) ? "yes" : "no");
	/* what async completions do behind the lock page: present a dialog,
	 * or (a recovery set-up finishing) show the recovery key */
	late = adw_alert_dialog_new("gui-smoke", "a dialog presented while locked");
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(late), "ok", "OK");
	adw_dialog_present(late, self->window);
	lattice_gtk_recovery_key_show(self, g_strdup("EsTs moke reco very key0"), NULL);
	g_timeout_add(300, smoke_locked_dialogs, self);
	return G_SOURCE_REMOVE;
}

static void
on_smoke_lock_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	GtkWidget *popout;

	if (!lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error))
	{
		g_print("gui-smoke: locked: could not lock: %s\n", error->message);
		return;
	}
	/* a window of the app's own beside the main one, as a game's or a
	 * video's pop-out is: the lock must hide it */
	popout = gtk_window_new();
	gtk_window_set_application(GTK_WINDOW(popout), GTK_APPLICATION(self->adw_app));
	gtk_window_set_title(GTK_WINDOW(popout), "gui-smoke pop-out");
	gtk_window_set_child(GTK_WINDOW(popout), gtk_label_new("a pop-out"));
	gtk_window_present(GTK_WINDOW(popout));
	g_object_set_data(G_OBJECT(self->window), "lattice-smoke-popout", popout);
	if (!lattice_app_lock_lock(LATTICE_APP_LOCK(source), &error))
	{
		g_print("gui-smoke: locked: could not lock: %s\n", error->message);
		return;
	}
	g_timeout_add(300, smoke_locked_check, self);
}

static void
on_smoke_start_secret(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	gint *state = user_data;
	g_autoptr(GError) error = NULL;

	*state = lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error) ? 1 : -1;
	if (error != NULL)
		g_print("gui-smoke: start locked: could not set the PIN: %s\n", error->message);
}

/*
 * smoke_lock_before_window:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_START_LOCKED=1, --demo): the lock is
 * closed before the window exists, as security.app_lock with a stored
 * PIN does at start-up.  The demo has no secret store across runs, so
 * an in-memory one takes the PIN here; the main loop turns (the hash
 * runs on a worker) until it is set.  Test knob only.
 */
static void
smoke_lock_before_window(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;
	gint state = 0;

	if (lattice_account_manager_get_secret_store(lattice_app_get_accounts(self->app)) == NULL)
		lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(self->app));
	lattice_app_lock_set_secret_async(lattice_app_get_app_lock(self->app), "2468", NULL, on_smoke_start_secret,
	                                  &state);
	while (state == 0)
		g_main_context_iteration(NULL, TRUE);
	if (state > 0 && !lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
		g_print("gui-smoke: start locked: could not lock: %s\n", error->message);
}

/* gui-smoke (start-locked run): what the window showed when it first appeared */
static void
on_smoke_first_map(
	GtkWidget *window,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	g_print("gui-smoke: start locked: first shown page %s\n",
	        self->lock_stack != NULL ? gtk_stack_get_visible_child_name(GTK_STACK(self->lock_stack)) : "-");
	g_signal_handlers_disconnect_by_func(window, on_smoke_first_map, user_data);
}

/* gui-smoke (start-locked run): the lock page is up, no room is, the
 * keyboard is in the PIN entry */
static gboolean
smoke_start_locked_check(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(self->window));

	g_print("gui-smoke: start locked: lock page shown %s, room list shown %s, entry focused %s\n",
	        self->lock_page != NULL && gtk_widget_get_mapped(self->lock_page) ? "yes" : "no",
	        self->room_view != NULL && gtk_widget_get_mapped(GTK_WIDGET(self->room_view)) ? "yes" : "no",
	        focus != NULL && self->lock_entry != NULL &&
	        (focus == self->lock_entry || gtk_widget_is_ancestor(focus, self->lock_entry)) ? "yes" : "no");
	return G_SOURCE_REMOVE;
}

/* The label of class @cls in the first room row that is unread, or read. */
static GtkWidget *
smoke_room_label(
	GtkWidget   *widget,
	gboolean     unread,
	const gchar *cls
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (gtk_widget_has_css_class(widget, "lattice-room-row"))
		return gtk_widget_get_mapped(widget) && !gtk_widget_has_css_class(widget, "invite") &&
		       gtk_widget_has_css_class(widget, "unread") == unread ? smoke_find_class(widget, cls) : NULL;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL; child = gtk_widget_get_next_sibling(child))
		found = smoke_room_label(child, unread, cls);
	return found;
}

/* How much @label's text stands out from the window: its lightness in a
 * dark one, its darkness in a light one (0 to 1). */
static gdouble
smoke_contrast(
	GtkWidget *label,
	gboolean   dark
){
	GdkRGBA c;
	gdouble light;

	gtk_widget_get_color(label, &c);
	light = 0.2126 * c.red + 0.7152 * c.green + 0.0722 * c.blue;
	/* the window shows through what is not opaque */
	return c.alpha * (dark ? light : 1.0 - light);
}

/* gui-smoke (LATTICE_GUI_SMOKE_UNREAD=1, --demo): the name and the last
 * message of an unread room are heavier than a read one's, and stand out
 * more, whether the theme is light or dark. */
static gboolean
smoke_unread_text(
	gpointer user_data
){
	static const gchar *const parts[] = { "lattice-room-name", "lattice-room-preview" };
	LatticeGtkBackend *self = user_data;
	gboolean dark = adw_style_manager_get_dark(adw_style_manager_get_default());
	guint i;

	for (i = 0; i < G_N_ELEMENTS(parts); i++)
	{
		GtkWidget *unread = smoke_room_label(self->window, TRUE, parts[i]);
		GtkWidget *read = smoke_room_label(self->window, FALSE, "lattice-room-name");

		if (unread == NULL || read == NULL)
			g_print("gui-smoke: unread text: no %s room to look at\n", unread == NULL ? "unread" : "read");
		else
			g_print("gui-smoke: unread text (%s, %s): weight %d of %d, stands out %s\n", dark ? "dark" : "light",
			        i == 0 ? "name" : "last message",
			        (gint)pango_font_description_get_weight(pango_context_get_font_description(
			                gtk_widget_get_pango_context(unread))),
			        (gint)pango_font_description_get_weight(pango_context_get_font_description(
			                gtk_widget_get_pango_context(read))),
			        smoke_contrast(unread, dark) > smoke_contrast(read, dark) ? "more" : "NOT MORE");
	}
	return G_SOURCE_REMOVE;
}

/* gui-smoke (presence run): a room with something unread that does not
 * notify gets a dot, which is round, and a bold name */
static void
smoke_unread_dot(
	LatticeGtkBackend *self
){
	g_autoptr(LatticeRoomData) data = lattice_room_data_new("!weekend:lattice.demo", "Weekend plans");
	GtkWidget *dot;
	gint w = 0;
	gint h = 0;

	lattice_room_data_set_activity(data, g_get_real_time() / 1000, "Dana Kim: In!");
	lattice_room_data_set_flags(data, LATTICE_ROOM_FLAGS_UNREAD);
	lattice_room_list_model_update_room(lattice_app_get_rooms(self->app), data);
	dot = smoke_find_class(GTK_WIDGET(self->window), "lattice-unread-dot");
	if (dot != NULL)
	{
		gtk_widget_measure(dot, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &w, NULL, NULL);
		gtk_widget_measure(dot, GTK_ORIENTATION_VERTICAL, -1, NULL, &h, NULL, NULL);
	}
	g_print("gui-smoke: unread dot: %s, %d x %d\n", dot == NULL ? "none" : w == h ? "round" : "NOT ROUND", w, h);
}

/*
 * smoke_presence:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_PRESENCE=1, --demo, Bob's direct
 * chat): the room list's presence dots (Alice online, Bob away), the
 * header's line for Bob, the menu of Bob's undecryptable message (it must
 * offer Retry decryption), and the composer's Send later button; also the
 * dot of a room that is unread without notifying.
 */
static gboolean
smoke_presence(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static guint tries;
	GtkWidget *row;
	GtkWidget *menu;
	g_autofree gchar *items = NULL;
	LatticeTimelineItem *item;

	row = self->chat != NULL && self->chat->view != NULL ? smoke_row_for(self, "$b-3") : NULL;
	if (row == NULL)
	{
		if (tries++ < 30)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: presence: the undecryptable row is not shown\n");
		return G_SOURCE_REMOVE;
	}
	g_print("gui-smoke: presence dots: online %s, away %s\n",
	        smoke_has_visible_class(GTK_WIDGET(self->window), "lattice-presence-dot", "online") ? "yes" : "no",
	        smoke_has_visible_class(GTK_WIDGET(self->window), "lattice-presence-dot", "away") ? "yes" : "no");
	g_print("gui-smoke: presence header: %s\n", adw_window_title_get_subtitle(self->chat->title));
	smoke_unread_dot(self);
	item = g_object_get_data(G_OBJECT(row), "lattice-item");
	menu = lattice_gtk_chat_show_menu(self->chat, item, row, 60, 10);
	items = lattice_gtk_message_menu_describe(menu);
	g_print("gui-smoke: undecryptable menu: %s\n", items);
	gtk_popover_popdown(GTK_POPOVER(menu));
	g_print("gui-smoke: send later button: %s\n",
	        smoke_has_visible_class(GTK_WIDGET(self->window), "lattice-send-later", NULL) ? "yes" : "no");
	/* then the app lock: nothing of anyone's presence or status shows
	 * (the offline demo opens no secret store: an in-memory one holds
	 * the smoke PIN, never the keyring) */
	if (lattice_account_manager_get_secret_store(lattice_app_get_accounts(self->app)) == NULL)
		lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(self->app));
	lattice_app_lock_set_secret_async(lattice_app_get_app_lock(self->app), "2468", NULL, on_smoke_lock_set, self);
	return G_SOURCE_REMOVE;
}

/* the first viewable avatar (lattice_gtk_avatar_make_viewable()) under @widget */
static GtkWidget *
find_viewable_avatar(
	GtkWidget *widget
){
	GtkWidget *child;

	if (ADW_IS_AVATAR(widget) && g_object_get_data(G_OBJECT(widget), "lattice-avatar-mxc") != NULL)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_viewable_avatar(child);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/*
 * smoke_viewer:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_VIEWER=1, --demo, Alice's room): the
 * room's image opens in the viewer; once the original is in, it reports
 * the fit, a 4x zoom (which must scroll) and the fit again, then zooms in
 * once more for the screenshot.  The steps wait for the image and for
 * the layout between zooms (a timeout each).  LATTICE_GUI_SMOKE_VIEWER=avatar
 * clicks a sender's avatar in the transcript instead (its click gesture,
 * as a press would) and runs the same steps on the profile picture.
 */
static gboolean
smoke_viewer(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static AdwDialog *dialog = NULL;
	static guint step = 0;
	static guint waited = 0;
	g_autofree gchar *state = NULL;

	if (dialog == NULL && g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_VIEWER"), "avatar") == 0)
	{
		GtkWidget *avatar = find_viewable_avatar(GTK_WIDGET(self->window));
		GtkEventController *click = avatar != NULL ? g_object_get_data(G_OBJECT(avatar), "lattice-avatar-click")
		                                           : NULL;

		if (click == NULL)
		{
			g_print("gui-smoke: viewer: no viewable avatar in the room\n");
			return G_SOURCE_REMOVE;
		}
		g_print("gui-smoke: viewer: avatar tooltip \"%s\"\n", gtk_widget_get_tooltip_text(avatar));
		g_signal_emit_by_name(click, "pressed", 1, 0.0, 0.0);
		dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
		if (dialog == NULL)
		{
			g_print("gui-smoke: viewer: the avatar click opened nothing\n");
			return G_SOURCE_REMOVE;
		}
		g_print("gui-smoke: viewer: avatar opened \"%s\"\n", adw_dialog_get_title(dialog));
		g_timeout_add(100, smoke_viewer, self);
		return G_SOURCE_REMOVE;
	}
	if (dialog == NULL)
	{
		GListModel *items = G_LIST_MODEL(self->chat->timeline);
		guint i;

		for (i = 0; items != NULL && i < g_list_model_get_n_items(items) && dialog == NULL; i++)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i);

			if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE)
				dialog = lattice_gtk_media_view(self, self->chat->room_id, item);
		}
		if (dialog == NULL)
		{
			g_print("gui-smoke: viewer: no image in the room\n");
			return G_SOURCE_REMOVE;
		}
		g_timeout_add(100, smoke_viewer, self);
		return G_SOURCE_REMOVE;
	}
	state = lattice_gtk_viewer_describe(dialog);
	if (step == 0)
	{
		/* the original is being decoded */
		if (g_str_has_prefix(state, "not loaded") && ++waited < 30)
		{
			g_timeout_add(100, smoke_viewer, self);
			return G_SOURCE_REMOVE;
		}
		g_print("gui-smoke: viewer opened: %s\n", state);
		/* most of the window, not a fixed small box */
		g_print("gui-smoke: viewer size %dx%d in a %dx%d window\n", adw_dialog_get_content_width(dialog),
		        adw_dialog_get_content_height(dialog), gtk_widget_get_width(GTK_WIDGET(self->window)),
		        gtk_widget_get_height(GTK_WIDGET(self->window)));
		/* Ctrl+scroll: a wheel notch and a long touchpad flick zoom one
		 * step each (a flick once went from the fit to the limit) */
		g_print("gui-smoke: viewer ctrl+scroll: wheel notch x%.2f, 400 px flick x%.2f, 20 px x%.2f\n",
		        lattice_gtk_viewer_scroll_factor(GDK_SCROLL_UNIT_WHEEL, -1.0),
		        lattice_gtk_viewer_scroll_factor(GDK_SCROLL_UNIT_SURFACE, -400.0),
		        lattice_gtk_viewer_scroll_factor(GDK_SCROLL_UNIT_SURFACE, -20.0));
		lattice_gtk_viewer_zoom(dialog, 4.0);
	}
	else if (step == 1)
	{
		g_print("gui-smoke: viewer zoomed: %s\n", state);
		lattice_gtk_viewer_zoom(dialog, 0.0);
	}
	else
	{
		g_print("gui-smoke: viewer fitted again: %s\n", state);
		lattice_gtk_viewer_zoom(dialog, 2.0);
		/* Copy image (the right-click menu, Ctrl+C): the original on the clipboard */
		lattice_gtk_viewer_copy(dialog);
		gdk_clipboard_read_texture_async(gtk_widget_get_clipboard(GTK_WIDGET(self->window)), NULL,
		                                 on_smoke_viewer_clipboard, NULL);
		if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_VIEWER"), "close") == 0)
		{
			/* the right-click menu, then close: the dialog goes before
			 * its sheet, and the scroller's destroy handler must not
			 * read a freed viewer (the 0.40.6 crash) */
			lattice_gtk_viewer_open_menu(dialog);
			adw_dialog_force_close(dialog);
			dialog = NULL;
			g_timeout_add(1500, smoke_viewer_closed, NULL);
		}
		return G_SOURCE_REMOVE;
	}
	step++;
	g_timeout_add(250, smoke_viewer, self);
	return G_SOURCE_REMOVE;
}

/* "room, room" of the panes in order, the focused one marked with *. */
static gchar *
describe_panes(
	LatticeGtkBackend *self
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < self->panes->len; i++)
	{
		LatticeGtkChat *chat = g_ptr_array_index(self->panes, i);

		g_string_append_printf(out, "%s%s%s", i > 0 ? ", " : "", chat == self->chat ? "*" : "",
		                       chat->room_id != NULL ? chat->room_id : "(empty)");
	}
	return g_string_free(out, FALSE);
}

/*
 * smoke_tiles:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_TILES=1, --demo): Alice and Matrix HQ
 * open beside the showcase (as a drop or "Open in new pane" does), Alice
 * again only takes the focus, the grid layout, then Matrix HQ's pane
 * closes.  rooms_report() says what is left.
 */
static gboolean
smoke_tiles(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *three = NULL;
	guint i;
	gint end_buttons = -1;

	lattice_gtk_tiles_open(self, "!dm-alice:lattice.demo", self->chat);
	lattice_gtk_tiles_open(self, "!hq:matrix.org", NULL);
	lattice_gtk_tiles_open(self, "!dm-alice:lattice.demo", NULL);
	g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "tile-layout", g_variant_new_string("grid"));
	three = describe_panes(self);
	for (i = 0; i < self->panes->len; i++)
		if (adw_header_bar_get_show_end_title_buttons(
		        ADW_HEADER_BAR(((LatticeGtkChat *)g_ptr_array_index(self->panes, i))->header)))
			end_buttons = (gint)i;
	g_print("gui-smoke: panes %s; window buttons on pane %d\n", three, end_buttons);
	lattice_gtk_tiles_close(self, lattice_gtk_tiles_find(self, "!hq:matrix.org"));
	return G_SOURCE_REMOVE;
}

/*
 * smoke_tiles_call_close / smoke_tiles_call:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_TILES=call, --demo): the design room
 * opens in a second pane and joins its call there; then the pane closes
 * while the call goes on, and the call changes once more.  Nothing of the
 * closed pane may be touched (0.78.0 went on using its call page).
 */
static gboolean
smoke_tiles_call_done(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *left = describe_panes(self);

	g_print("gui-smoke: after closing a pane with a call, panes %s\n", left);
	return G_SOURCE_REMOVE;
}

static gboolean
smoke_tiles_call_close(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkChat *pane = lattice_gtk_tiles_find(self, "!design:lattice.demo");

	g_print("gui-smoke: the second pane shows %s\n",
	        pane != NULL ? gtk_stack_get_visible_child_name(GTK_STACK(pane->stack)) : "nothing");
	if (pane != NULL)
		lattice_gtk_tiles_close(self, pane);
	lattice_gtk_tiles_foreach(self, lattice_gtk_call_update);
	g_timeout_add(300, smoke_tiles_call_done, self);
	return G_SOURCE_REMOVE;
}

static gboolean
smoke_tiles_call(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	lattice_gtk_tiles_open(self, "!design:lattice.demo", self->chat);
	lattice_gtk_call_screenshot(self, "video");
	g_timeout_add(900, smoke_tiles_call_close, self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_editor_close_check / smoke_editor_close:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_EDITOR_CLOSE=1, --demo): a second pane
 * (Alice) opens the external editor (composer.editor: a shell that waits a
 * second, then writes the text), and the pane closes while the editor
 * runs, as does a paste whose clipboard read has not finished.  When they
 * finish the pane's chat is gone: nothing of it may be touched (0.46.19
 * read freed memory here), and the edited text is kept as Alice's draft.
 */
static gint64 smoke_editor_deadline;

/*
 * smoke_emoji_with_link:
 *
 * A message with a custom emoji and a link: its body is the emoji label
 * (the image laid over the text), not the plain fallback (0.46.19 fell
 * back whenever a link was there, as the markup check refused <a>).
 */
static void
smoke_emoji_with_link(
	LatticeGtkBackend *self
){
	g_autoptr(LatticeTimelineModel) model = lattice_timeline_model_new("@you:lattice.demo");
	g_autoptr(LatticeEventData) data = NULL;
	LatticeTimelineItem *item;
	GtkWidget *body;

	data = lattice_event_data_new("$smoke-emoji", "@alice:lattice.demo", 1000, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_body(data, ":party: see https://example.org",
	                            "<img data-mx-emoticon src=\"mxc://lattice.demo/party\" alt=\":party:\" "
	                            "height=\"32\"> see <a href=\"https://example.org\">example</a>");
	lattice_timeline_model_append_event(model, data);
	item = lattice_timeline_model_lookup(model, "$smoke-emoji", NULL);
	if (item == NULL || self->chat == NULL)
	{
		g_print("gui-smoke: emoji with a link: no item\n");
		return;
	}
	body = g_object_ref_sink(lattice_gtk_emote_text(self->chat, item));
	g_print("gui-smoke: emoji with a link: emoji label %s\n",
	        g_strcmp0(G_OBJECT_TYPE_NAME(body), "LatticeGtkEmoteLabel") == 0 ? "yes" : "no");
	g_object_unref(body);
}

static gboolean
smoke_editor_close_check(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	const gchar *draft = lattice_draft_store_get(lattice_app_get_drafts(self->app), LATTICE_DEMO_OWN_USER_ID, "!dm-alice:lattice.demo");

	/* the editor takes a second, the read-back a moment more: wait for it */
	if (g_strcmp0(draft, "edited after close") != 0 && g_get_monotonic_time() < smoke_editor_deadline)
		return G_SOURCE_CONTINUE;

	g_print("gui-smoke: editor after its pane closed: draft %s, panes %u\n",
	        g_strcmp0(draft, "edited after close") == 0 ? "kept" : "missing", self->panes->len);
	if (g_strcmp0(draft, "edited after close") != 0)
	{
		g_autofree gchar *editor = lattice_config_get_string(lattice_app_get_config(self->app), "composer.editor");

		g_print("gui-smoke: editor: the draft is \"%s\", locked %s, drafts loaded %s, editor %s\n",
		        draft != NULL ? draft : "(none)",
		        lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)) ? "yes" : "no",
		        lattice_draft_store_get_loaded(lattice_app_get_drafts(self->app)) ? "yes" : "no",
		        editor != NULL ? editor : "(none)");
	}
	return G_SOURCE_REMOVE;
}

static gboolean
smoke_editor_close(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkChat *alice;
	g_autoptr(GError) error = NULL;

	if (!lattice_config_set_string(lattice_app_get_config(self->app), "composer.editor",
	                               "sh -c 'sleep 1; printf \"edited after close\" > \"$0\"'", &error))
	{
		g_print("gui-smoke: editor: %s\n", error->message);
		return G_SOURCE_REMOVE;
	}
	lattice_gtk_tiles_open(self, "!dm-alice:lattice.demo", self->chat);
	alice = lattice_gtk_tiles_find(self, "!dm-alice:lattice.demo");
	/* a pane of its own, or there is nothing to close (a small window
	 * opens the room in the one pane) */
	if (alice == NULL || self->panes->len < 2)
	{
		g_print("gui-smoke: editor: no second pane for Alice (%u panes)\n", self->panes->len);
		return G_SOURCE_REMOVE;
	}
	lattice_gtk_composer_edit_externally(alice);
	/* and a paste whose clipboard read is still under way (an image, read
	 * asynchronously) when the pane closes */
	{
		static const guint8 pixel[4] = { 0x20, 0x40, 0x80, 0xff };
		g_autoptr(GBytes) bytes = g_bytes_new_static(pixel, sizeof pixel);
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8A8, bytes, 4);

		gdk_clipboard_set_texture(gtk_widget_get_clipboard(GTK_WIDGET(alice->text)), texture);
		g_signal_emit_by_name(alice->text, "paste-clipboard");
	}
	lattice_gtk_tiles_close(self, alice);
	g_print("gui-smoke: editor running and a paste reading, their pane closed\n");
	smoke_emoji_with_link(self);
	smoke_editor_deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
	g_timeout_add(200, smoke_editor_close_check, self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_groups:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_GROUPS=1, --demo): Matrix HQ goes to a
 * new group of the user's, "Work", as the room menu's New group… does
 * (lattice_app_add_room_group(), lattice_app_set_room_group()).
 */
static void
smoke_groups(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = lattice_app_add_room_group(self->app, "Work", &error);

	if (id == NULL || !lattice_app_set_room_group(self->app, "!hq:matrix.org", id, &error))
		g_print("gui-smoke: making a group failed: %s\n", error != NULL ? error->message : "?");
	/* collapsing: People (stacked over the next header), Low priority
	 * (last: the footer) */
	lattice_app_set_room_group_collapsed(self->app, LATTICE_ROOM_GROUP_PEOPLE, TRUE, NULL);
	lattice_app_set_room_group_collapsed(self->app, LATTICE_ROOM_GROUP_LOW_PRIORITY, TRUE, NULL);
	/* dropping, as a drag ends: Design sync on Favourites moves; Weekend
	 * plans (no direct chat) on People is refused */
	lattice_gtk_room_groups_drop(self, LATTICE_DEMO_CALL_ROOM_ID, LATTICE_ROOM_GROUP_FAVOURITES);
	lattice_gtk_room_groups_drop(self, "!weekend:lattice.demo", LATTICE_ROOM_GROUP_PEOPLE);
}

static void
rooms_report(
	LatticeGtkBackend *self
){
	GtkAdjustment *adj;

	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TILES"), "1") == 0)
	{
		g_autofree gchar *panes = describe_panes(self);

		g_print("gui-smoke: after closing one, panes %s\n", panes);
	}
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ZOOM"), "1") == 0)
	{
		gint dpi = 0;
		gchar ratio[G_ASCII_DTOSTR_BUF_SIZE];

		g_object_get(gtk_settings_get_default(), "gtk-xft-dpi", &dpi, NULL);
		g_print("gui-smoke: zoom %d %%, text at %s times the desktop's, room avatars %d px\n", self->zoom,
		        g_ascii_formatd(ratio, sizeof ratio, "%.2f", (gdouble)dpi / self->base_dpi),
		        lattice_gtk_zoom_px(self, 40));
		lattice_gtk_emote_smoke_report(self);
		g_print("gui-smoke: zoom toast: %s\n", self->zoom_toast != NULL ? adw_toast_get_title(self->zoom_toast) : "none");
	}
	/* the headers the list draws, and what a room's menu offers */
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_GROUPS"), "1") == 0)
	{
		GString *headers = g_string_new(NULL);
		GString *menu = g_string_new(NULL);
		GtkWidget *box = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));

		collect_class_texts(GTK_WIDGET(self->room_view), "lattice-room-group-header", headers);
		lattice_gtk_room_groups_fill_room_menu(self, box, "!hq:matrix.org");
		collect_class_texts(box, "button", menu);
		g_print("gui-smoke: group headers: %s\n", headers->str);
		g_print("gui-smoke: Matrix HQ's menu moves it to: %s\n", menu->str);
		{
			GString *footer = g_string_new(NULL);
			LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
			gboolean alice = FALSE;
			guint i;

			collect_class_texts(self->group_footer, "lattice-room-group-header", footer);
			for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(rooms)); i++)
			{
				g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(rooms), i);

				alice |= g_strcmp0(lattice_room_list_item_get_room_id(room), "!dm-alice:lattice.demo") == 0;
			}
			g_print("gui-smoke: footer: %s; Alice listed: %s\n", footer->str, alice ? "yes" : "no");
			g_print("gui-smoke: after the drops, Design sync is in %s and Weekend plans in %s\n",
			        lattice_room_list_model_get_group_id(rooms, LATTICE_DEMO_CALL_ROOM_ID),
			        lattice_room_list_model_get_group_id(rooms, "!weekend:lattice.demo"));
			g_string_free(footer, TRUE);
		}
		g_string_free(headers, TRUE);
		g_string_free(menu, TRUE);
		g_object_unref(box);
	}
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ROOMS"), "start") == 0)
	{
		adj = rooms_adjustment(self);
		g_print("gui-smoke: after rooms streamed in, the room list is scrolled to %.0f of %.0f, strayed %.0f\n",
		        adj != NULL ? gtk_adjustment_get_value(adj) : -1.0,
		        adj != NULL ? gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) : -1.0, self->rooms_strayed);
		return;
	}
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ROOMS"), "1") != 0)
		return;
	adj = rooms_adjustment(self);
	if (adj == NULL)
	{
		g_print("gui-smoke: room list has no scroller\n");
		return;
	}
	{
		GString *order = g_string_new(NULL);
		guint i;

		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->room_selection)); i++)
		{
			g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->room_selection), i);

			g_string_append_printf(order, "%s%s", i > 0 ? " " : "", lattice_room_list_item_get_room_id(room));
		}
		g_print("gui-smoke: room list range %.0f, page %.0f; scrolled to %d, after the move %.0f; order %s\n",
		        gtk_adjustment_get_upper(adj), gtk_adjustment_get_page_size(adj),
		        GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self->window), "lattice-smoke-rooms-before")),
		        gtk_adjustment_get_value(adj), order->str);
		g_string_free(order, TRUE);
	}
}

/* A pasted image's private directory: wiped (zeros, then removed) on the
 * I/O thread, and freed. */
static void
pasted_dir_free(
	gpointer data
){
	lattice_file_wipe_dir_async(data, NULL, NULL, NULL);
	g_free(data);
}

/*
 * lattice_gtk_keep_pasted_dir:
 * @self: the backend
 * @dir: (transfer full): a pasted image's private directory
 *
 * Keeps @dir until the frontend closes.  It used to go with the pane the
 * image was pasted in, and closing a thread or a split pane right after
 * sending wiped (zeroed) the file while its upload still read it: the
 * image went out blank.
 */
void
lattice_gtk_keep_pasted_dir(
	LatticeGtkBackend *self,
	gchar             *dir
){
	if (self->pasted_dirs == NULL)
		self->pasted_dirs = g_ptr_array_new_with_free_func(pasted_dir_free);
	g_ptr_array_add(self->pasted_dirs, dir);
}

static void
send_report(
	LatticeGtkBackend *self
){
	rooms_report(self);
	/* captions (spec v1.10) drawn under their media in the open room,
	 * and the read receipts' avatars on the right of the rows */
	if (self->chat != NULL && self->chat->view != NULL)
	{
		g_print("gui-smoke: captions shown: %u\n", count_class(GTK_WIDGET(self->chat->view), "lattice-media-caption"));
		{
			g_autofree gchar *layout = NULL;

			/* ui.window_buttons, as GTK reads it */
			g_object_get(gtk_settings_get_default(), "gtk-decoration-layout", &layout, NULL);
			g_print("gui-smoke: window buttons %s (decoration layout \"%s\")\n",
			        g_strcmp0(layout, ":") == 0 ? "hidden" : "shown", layout != NULL ? layout : "");
		}
		{
			/* ui.tab_width: a message label's first tab stop, against
			 * four spaces of the code font */
			GtkWidget *label = g_object_ref_sink(lattice_gtk_markup_label("<tt>a\tb</tt>", NULL));
			PangoTabArray *tabs = gtk_label_get_tabs(GTK_LABEL(label));
			g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(label, "    ");
			PangoFontDescription *desc = pango_font_description_from_string("monospace");
			gint stop = 0;
			gint four = 0;

			pango_layout_set_font_description(layout, desc);
			pango_font_description_free(desc);
			pango_layout_get_pixel_size(layout, &four, NULL);
			if (tabs != NULL)
				pango_tab_array_get_tab(tabs, 0, NULL, &stop);
			g_print("gui-smoke: tab stop %d px, four code spaces %d px\n", stop, four);
			if (tabs != NULL)
				pango_tab_array_free(tabs);
			g_object_unref(label);
		}
		g_print("gui-smoke: receipt avatars: %u\n",
		        count_class(GTK_WIDGET(self->chat->view), "lattice-receipt-avatar"));
		/* the receipts column keeps its own width: when it expanded it
		 * took half the row and pushed an own message off the right */
		g_print("gui-smoke: receipt column width: %d of %d\n",
		        widest_receipt_slot(GTK_WIDGET(self->chat->view)),
		        lattice_gtk_zoom_px(self, LATTICE_GTK_RECEIPT_COLUMN) + 6);
	}
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_SEND"), "1") != 0 || self->chat == NULL)
		return;
	/* the pasted image is an attachment, and the text is its caption */
	{
		const gchar *path = self->chat->attachments->len == 1 ? g_ptr_array_index(self->chat->attachments, 0) : NULL;

		g_print("gui-smoke: pasted image attached: %s (%u attachment(s), placeholder \"%s\")\n",
		        path != NULL && g_str_has_suffix(path, ".png") && g_file_test(path, G_FILE_TEST_IS_REGULAR)
		        ? "yes" : "no", self->chat->attachments->len, gtk_label_get_text(GTK_LABEL(self->chat->placeholder)));
	}
	{
		g_autofree gchar *text = NULL;
		GtkTextIter start;
		GtkTextIter end;

		gtk_text_buffer_get_bounds(self->chat->buffer, &start, &end);
		text = gtk_text_buffer_get_text(self->chat->buffer, &start, &end, FALSE);
		g_print("gui-smoke: after C-c ' the composer reads: %s\n", text);
	}
	g_print("gui-smoke: after the echo, %u row(s) still read Sending\xe2\x80\xa6\n",
	        count_labels(GTK_WIDGET(self->chat->view), "Sending\xe2\x80\xa6"));

	/* the composer's placeholder for a very long room name must fit in
	 * the composer: an overlay is never narrower than its minimum width */
	{
		g_autofree gchar *saved = g_strdup(gtk_label_get_text(GTK_LABEL(self->chat->placeholder)));
		GtkWidget *overlay = gtk_widget_get_parent(self->chat->placeholder);
		gboolean shown = gtk_widget_get_visible(self->chat->placeholder);
		gint minimum = 0;

		/* a hidden widget measures 0: measure it as it is when shown */
		gtk_widget_set_visible(self->chat->placeholder, TRUE);
		gtk_label_set_text(GTK_LABEL(self->chat->placeholder),
		                   "Message A Room Whose Name Goes On And On \"With A Nickname\" "
		                   "That Is Far Too Long For Any Composer To Show In One Line");
		gtk_widget_measure(self->chat->placeholder, GTK_ORIENTATION_HORIZONTAL, -1, &minimum, NULL, NULL, NULL);
		g_print("gui-smoke: a long room name fits the composer: %s (minimum %d, composer %d)\n",
		        minimum <= gtk_widget_get_width(overlay) ? "yes" : "no", minimum, gtk_widget_get_width(overlay));
		gtk_label_set_text(GTK_LABEL(self->chat->placeholder), saved);
		gtk_widget_set_visible(self->chat->placeholder, shown);
	}
}

/*
 * make gui-smoke (LATTICE_GUI_SMOKE_SEND=1): what waits in @chat's composer
 * belongs to its room.  Another room is opened in the pane: the attached
 * file, a text too long for the drafts and an edit must not be there, and
 * all of them must be back with the room.
 */
static void
smoke_waits_in_its_room(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
){
	g_autofree gchar *home = g_strdup(chat->room_id);
	g_autofree gchar *away = NULL;
	g_autofree gchar *lengthy = g_strnfill(4096, 'x');
	g_autofree gchar *there = NULL;
	g_autofree gchar *back = NULL;
	g_autofree gchar *edited_there = NULL;
	g_autofree gchar *edited = NULL;
	g_autofree gchar *own = NULL;
	guint files_there;
	guint i;

	for (i = 0; away == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(self->room_selection)); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->room_selection), i);
		const gchar *id = lattice_room_list_item_get_room_id(room);

		if (id != NULL && lattice_gtk_tiles_find(self, id) == NULL)
			away = g_strdup(id);
	}
	g_object_set(lattice_app_get_drafts(self->app), "max-bytes", 1024u, NULL);
	lattice_gtk_composer_set_text(chat, lengthy);
	lattice_gtk_chat_open_room(chat, away);
	files_there = chat->attachments->len;
	there = lattice_gtk_composer_get_text(chat);
	lattice_gtk_chat_open_room(chat, home);
	back = lattice_gtk_composer_get_text(chat);
	g_print("gui-smoke: files wait in their room: %s (%u there, %u back)\n",
	        files_there == 0 && chat->attachments->len == 1 ? "yes" : "no", files_there, chat->attachments->len);
	g_print("gui-smoke: a text too long for the drafts waits in its room: %s\n",
	        strcmp(there, lengthy) != 0 && strcmp(back, lengthy) == 0 ? "yes" : "no");
	g_object_set(lattice_app_get_drafts(self->app), "max-bytes", (guint)LATTICE_DRAFT_MAX_BYTES, NULL);

	lattice_gtk_composer_set_text(chat, "the draft before");
	if (lattice_chat_controller_start_edit_last(chat->controller, &own))
	{
		lattice_gtk_composer_begin_edit(chat, own);
		lattice_gtk_composer_set_text(chat, "half an edit");
		lattice_gtk_chat_open_room(chat, away);
		edited_there = g_strdup(lattice_draft_store_get(lattice_app_get_drafts(self->app), LATTICE_DEMO_OWN_USER_ID, home));
		lattice_gtk_chat_open_room(chat, home);
		edited = lattice_gtk_composer_get_text(chat);
	}
	g_print("gui-smoke: an edit waits in its room, and the draft is what was there before: %s\n",
	        g_strcmp0(edited_there, "the draft before") == 0 && g_strcmp0(edited, "half an edit") == 0 &&
	        lattice_chat_controller_get_editing(chat->controller) != NULL ? "yes" : "no");
	lattice_chat_controller_cancel(chat->controller);
	lattice_gtk_composer_set_text(chat, "");
}

/*
 * make gui-smoke (LATTICE_GUI_SMOKE_SEND=1), after the screenshot: the pane
 * an image was pasted in closes (another room opened beside it first, as
 * the last pane never closes) and the pasted file must still be there,
 * whole, once the I/O thread has run what the close queued.  It used to be
 * wiped with its pane while its upload could still be reading it.
 */
static gboolean
paste_outlives_pane_report(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	gsize before_len = 0;
	gsize after_len = 0;
	LatticeGtkChat *pasted_in;
	LatticeGtkChat *other = NULL;
	gboolean whole;
	guint i;

	pasted_in = self->chat;
	path = g_strdup(g_ptr_array_index(pasted_in->attachments, 0));
	smoke_waits_in_its_room(self, pasted_in);
	/* test-only and at exit: reading a small file here blocks nothing */
	if (!g_file_get_contents(path, &before, &before_len, NULL))
	{
		g_print("gui-smoke: a paste outlives its pane: untested (the pasted file is unreadable)\n");
		g_application_quit(G_APPLICATION(self->adw_app));
		return G_SOURCE_REMOVE;
	}
	for (i = 0; other == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(self->room_selection)); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(self->room_selection), i);
		const gchar *id = lattice_room_list_item_get_room_id(room);

		if (id != NULL && lattice_gtk_tiles_find(self, id) == NULL)
			other = lattice_gtk_tiles_open(self, id, pasted_in);
	}
	if (other == NULL || other == pasted_in)
	{
		g_print("gui-smoke: a paste outlives its pane: untested (no second pane)\n");
		g_application_quit(G_APPLICATION(self->adw_app));
		return G_SOURCE_REMOVE;
	}
	lattice_gtk_tiles_close(self, pasted_in);
	/* whatever the close queued on the I/O thread (a wipe) has run */
	lattice_io_flush();
	whole = g_file_get_contents(path, &after, &after_len, NULL) && after_len == before_len &&
	        memcmp(before, after, before_len) == 0;
	g_print("gui-smoke: a paste outlives its pane: %s (%" G_GSIZE_FORMAT " bytes before, %" G_GSIZE_FORMAT " after)\n",
	        whole ? "yes" : "no", before_len, after_len);
	g_application_quit(G_APPLICATION(self->adw_app));
	return G_SOURCE_REMOVE;
}

/* FALSE (nothing started) unless this is the send run with one pasted
 * attachment; then the window widens for a second pane, and the check
 * runs once it is laid out, and quits */
static gboolean
paste_outlives_pane_start(
	LatticeGtkBackend *self
){
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_SEND"), "1") != 0 || self->chat == NULL ||
	    self->chat->attachments->len != 1 || self->room_selection == NULL || self->window == NULL)
		return FALSE;
	gtk_window_set_default_size(GTK_WINDOW(self->window), 2400, 900);
	g_timeout_add(500, paste_outlives_pane_report, self);
	return TRUE;
}

/* LATTICE_SCREENSHOT_SCROLL=top: the transcript at its oldest loaded message. */
static gboolean
screenshot_scroll_top(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GtkAdjustment *adjustment;

	if (self->chat == NULL || self->chat->scroller == NULL)
		return G_SOURCE_REMOVE;
	adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller));
	gtk_adjustment_set_value(adjustment, gtk_adjustment_get_lower(adjustment));
	return G_SOURCE_REMOVE;
}

/*
 * screenshot_tick:
 *
 * Renders the window into a texture with the window's own renderer and
 * writes it as PNG, then quits.  Runs on an idle after the first frame so
 * the layout has been allocated.
 */
/* the screenshot of a video playing in the chat: the first card plays */
/* once it plays: jumps to LATTICE_GUI_SMOKE_VIDEO_SEEK seconds (a comma
 * list: "300,30,620"), one every LATTICE_GUI_SMOKE_VIDEO_SEEK_GAP_MS
 * (4000), where the video is reported before each next one */
static gboolean
screenshot_video_seek(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static gchar **times;
	static guint next;
	static guint tries;
	const gchar *gap = g_getenv("LATTICE_GUI_SMOKE_VIDEO_SEEK_GAP_MS");
	gdouble to;

	if (times == NULL)
		times = g_strsplit(g_getenv("LATTICE_GUI_SMOKE_VIDEO_SEEK"), ",", -1);
	if (next > 0)
	{
		g_autofree gchar *state = lattice_gtk_video_describe(self);

		g_print("gui-smoke: after the jump to %s s: %s\n", times[next - 1], state);
	}
	if (times[next] == NULL)
		return G_SOURCE_REMOVE;
	to = g_ascii_strtod(times[next], NULL);
	if (!lattice_gtk_video_seek_first(self, to))
	{
		/* not playing yet */
		if (++tries < 60)
			g_timeout_add(500, screenshot_video_seek, self);
		return G_SOURCE_REMOVE;
	}
	g_print("gui-smoke: seeked to %.0f s\n", to);
	next++;
	g_timeout_add(gap != NULL ? (guint)CLAMP(g_ascii_strtoull(gap, NULL, 10), 100, 60000) : 4000, screenshot_video_seek,
	              self);
	return G_SOURCE_REMOVE;
}

/*
 * screenshot_video_fullscreen:
 *
 * Once it plays: the steps of LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN (a comma
 * list of lattice_gtk_video_smoke_step() steps), one every 1.5 s, where
 * the video is reported after each (playing or not, its position, where).
 */
static gboolean
screenshot_video_fullscreen(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static gchar **steps;
	static guint next;
	static guint tries;

	if (steps == NULL)
		steps = g_strsplit(g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN"), ",", -1);
	if (next > 0)
	{
		g_autofree gchar *state = lattice_gtk_video_describe(self);

		g_print("gui-smoke: after %s: %s\n", steps[next - 1], state);
	}
	if (steps[next] == NULL)
		return G_SOURCE_REMOVE;
	if (!lattice_gtk_video_smoke_step(self, steps[next]))
	{
		/* not playing yet */
		if (++tries < 60)
			g_timeout_add(500, screenshot_video_fullscreen, self);
		return G_SOURCE_REMOVE;
	}
	next++;
	g_timeout_add(1500, screenshot_video_fullscreen, self);
	return G_SOURCE_REMOVE;
}

/*
 * smoke_pinned:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_PINNED=1, --demo, the showcase): the
 * banner shows the newest of its two pins; a click on it jumps there and
 * shows the next; the list opens with both (left open for the
 * screenshot).
 */
static gboolean
smoke_pinned(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static guint step;
	g_autofree gchar *state = NULL;

	if (self->chat == NULL)
		return G_SOURCE_REMOVE;
	switch (step++)
	{
	case 0:
		state = lattice_gtk_pinned_describe(self->chat);
		g_print("gui-smoke: pinned %s\n", state);
		g_signal_emit_by_name(self->chat->pinned_show, "clicked");
		return G_SOURCE_CONTINUE;
	case 1:
		state = lattice_gtk_pinned_describe(self->chat);
		g_print("gui-smoke: after a click, pinned %s\n", state);
		lattice_gtk_pinned_list_show(self->chat);
		g_print("gui-smoke: pinned list: %u\n",
		        g_list_model_get_n_items(lattice_pinned_messages_get_items(self->chat->pinned)));
		return G_SOURCE_REMOVE;
	default:
		return G_SOURCE_REMOVE;
	}
}

/*
 * smoke_audio:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_AUDIO=1, --demo, Alice's direct
 * chat): the demo's audio file plays in its card, a seek moves it, pop
 * out moves it into a window where it keeps playing.  One step a second.
 */
static gboolean
smoke_audio(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static guint step;
	static const gchar *const steps[] = { "play", "", "seek 12", "", "pop-out", "" };
	g_autofree gchar *state = NULL;

	if (step >= G_N_ELEMENTS(steps))
		return G_SOURCE_REMOVE;
	state = lattice_gtk_audio_smoke(self, steps[step]);
	g_print("gui-smoke: audio %s: %s\n", steps[step][0] != '\0' ? steps[step] : "then",
	        state != NULL ? state : "no audio card");
	step++;
	return state != NULL ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}



/* @widget's minimum width (0 when hidden) */
static gint
smoke_min_width(
	GtkWidget *widget
){
	gint min = 0;

	if (!gtk_widget_get_visible(widget))
		return 0;
	gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, &min, NULL, NULL, NULL);
	return min;
}

/* the chain of widest children under @widget: what holds its width up */
static void
smoke_width_chain(
	GtkWidget *widget,
	guint      depth
){
	GtkWidget *child;
	GtkWidget *widest = NULL;
	gint widest_min = -1;
	g_autofree gchar *classes = NULL;
	g_auto(GStrv) list = gtk_widget_get_css_classes(widget);

	classes = g_strjoinv(".", list);
	g_print("gui-smoke: width %*s%s%s%s min %d\n", (gint)depth * 2, "", G_OBJECT_TYPE_NAME(widget),
	        classes[0] != '\0' ? "." : "", classes, smoke_min_width(widget));
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		gint min = smoke_min_width(child);

		if (min > widest_min)
		{
			widest_min = min;
			widest = child;
		}
	}
	if (widest != NULL && depth < 60 && widest_min > 0)
		smoke_width_chain(widest, depth + 1);
}

/*
 * smoke_widths:
 *
 * LATTICE_GUI_SMOKE_WIDTHS=1 (headless): the window's panes and their
 * minimum widths, then the chain of widest children under the window's
 * content: which widget makes a layout need more than the screen.
 */
static gboolean
smoke_widths(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkChat *thread = lattice_gtk_threads_get_chat(self);

	{
		GtkWidget *content = adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window));
		gint min_h = 0;

		gtk_widget_measure(content, GTK_ORIENTATION_VERTICAL, -1, &min_h, NULL, NULL, NULL);
		g_print("gui-smoke: heights: window %d, content min %d\n", gtk_widget_get_height(self->window), min_h);
	}
	g_print("gui-smoke: widths: window %d, content min %d, room list min %d, chat min %d, thread min %d\n",
	        gtk_widget_get_width(self->window),
	        smoke_min_width(adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window))),
	        smoke_min_width(adw_overlay_split_view_get_sidebar(self->split)),
	        self->chat != NULL ? smoke_min_width(self->chat->root) : -1,
	        thread != NULL ? smoke_min_width(thread->root) : -1);
	smoke_width_chain(adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window)), 0);
	if (thread != NULL)
	{
		g_print("gui-smoke: width (the thread)\n");
		smoke_width_chain(thread->root, 0);
	}
	return G_SOURCE_REMOVE;
}

/*
 * smoke_toolbar_place:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_TOOLBAR_PLACE=1, --demo): every
 * message row in view is hovered in turn; the toolbar must sit on that
 * row's top edge ("toolbar on row: yes" for each).
 */
static gboolean
smoke_toolbar_place(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	guint i;
	guint good = 0;
	guint tried = 0;

	if (self->chat == NULL)
		return G_SOURCE_REMOVE;
	smoke_find_rows(GTK_WIDGET(self->chat->view), rows);
	for (i = 0; i < rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");
		graphene_rect_t r;
		graphene_rect_t t;
		gboolean on;

		if (!gtk_widget_get_mapped(row) || lattice_timeline_item_is_virtual(item) ||
		    lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_STATE ||
		    !gtk_widget_compute_bounds(row, self->chat->overlay, &r) || r.origin.y < 0 ||
		    r.origin.y + r.size.height > gtk_widget_get_height(self->chat->overlay))
			continue;
		lattice_gtk_message_toolbar_clear(self->chat);
		lattice_gtk_chat_hover_row(self->chat, row);
		/* where it was put (its margins: the overlay lays it out later) */
		t.origin.y = (gfloat)gtk_widget_get_margin_top(self->chat->msg_toolbar);
		on = fabsf(t.origin.y - MAX(2.0f, r.origin.y - 19.0f)) < 20.0f;
		tried++;
		good += on ? 1 : 0;
		g_print("gui-smoke: row %s at y %.0f..%.0f, toolbar at y %.0f: %s\n", lattice_timeline_item_get_event_id(item),
		        r.origin.y, r.origin.y + r.size.height, t.origin.y, on ? "on it" : "OFF");
	}
	g_print("gui-smoke: toolbar on its row: %u of %u\n", good, tried);
	return G_SOURCE_REMOVE;
}

/* ── make gui-smoke: a message's actions ─────────────────────────────── */

/* every transcript row under @w (rows carry their item) */
static void
smoke_find_rows(
	GtkWidget *w,
	GPtrArray *out
){
	GtkWidget *child;

	if (g_object_get_data(G_OBJECT(w), "lattice-item") != NULL)
		g_ptr_array_add(out, w);
	for (child = gtk_widget_get_first_child(w); child != NULL; child = gtk_widget_get_next_sibling(child))
		smoke_find_rows(child, out);
}

/* the newest row of your own sent text message, or NULL */
static GtkWidget *
smoke_own_row(
	LatticeGtkBackend *self
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	gint i;

	smoke_find_rows(GTK_WIDGET(self->chat->view), rows);
	for (i = (gint)rows->len - 1; i >= 0; i--)
	{
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(g_ptr_array_index(rows, i)), "lattice-item");
		const gchar *id = lattice_timeline_item_get_event_id(item);

		if (lattice_timeline_item_get_is_own(item) && lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_TEXT &&
		    id != NULL && id[0] == '$')
			return g_ptr_array_index(rows, i);
	}
	return NULL;
}

/* the newest sent message wholly in view, or NULL */
static GtkWidget *
smoke_visible_row(
	LatticeGtkBackend *self
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	gint height = gtk_widget_get_height(self->chat->overlay);
	gint i;

	smoke_find_rows(GTK_WIDGET(self->chat->view), rows);
	for (i = (gint)rows->len - 1; i >= 0; i--)
	{
		GtkWidget *row = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");
		const gchar *id = lattice_timeline_item_get_event_id(item);
		graphene_rect_t b;

		if (id != NULL && id[0] == '$' && !lattice_timeline_item_is_virtual(item) &&
		    lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_TEXT &&
		    gtk_widget_compute_bounds(row, self->chat->overlay, &b) && b.origin.y >= 40 &&
		    b.origin.y + b.size.height <= height)
			return row;
	}
	return NULL;
}

/* a popover as it draws, to a PNG beside the screenshot */
static void
smoke_save_popover(
	GtkWidget   *popover,
	const gchar *suffix
){
	const gchar *shot = g_getenv("LATTICE_SCREENSHOT");
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GdkPaintable) paintable = NULL;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GtkSnapshot *snapshot;
	GskRenderer *renderer;
	gint w = gtk_widget_get_width(popover);
	gint h = gtk_widget_get_height(popover);

	if (shot == NULL || w <= 0 || h <= 0)
		return;
	base = g_str_has_suffix(shot, ".png") ? g_strndup(shot, strlen(shot) - 4) : g_strdup(shot);
	path = g_strdup_printf("%s-%s.png", base, suffix);
	paintable = gtk_widget_paintable_new(popover);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, snapshot, w, h);
	node = gtk_snapshot_free_to_node(snapshot);
	renderer = gtk_native_get_renderer(GTK_NATIVE(popover));
	if (node == NULL || renderer == NULL)
		return;
	texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
	if (gdk_texture_save_to_png(texture, path))
		g_print("gui-smoke: saved %s\n", path);
}

static void
on_smoke_clipboard(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);
	g_autofree gchar *shown = NULL;
	g_auto(GStrv) lines = NULL;

	(void)user_data;
	lines = g_strsplit(text != NULL ? text : "", "\n", -1);
	shown = g_strjoinv("\\n", lines);
	g_print("gui-smoke: copied as %s: %s\n", (const gchar *)user_data, shown);
}

/* the pointer is over another message while GTK unmaps the toolbar's buttons */
static void
on_smoke_toolbar_unmap(
	GtkWidget *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	guint *hovered = g_object_get_data(G_OBJECT(button), "lattice-smoke-hovered");

	(*hovered)++;
	lattice_gtk_chat_hover_row(chat, g_object_get_data(G_OBJECT(button), "lattice-smoke-row"));
}

/*
 * smoke_toolbar_hide:
 *
 * The toolbar is on @row's message and hides, as a scroll makes it, with
 * another message under the pointer.  GTK tells that one while it goes
 * through the buttons to unmap them; when the message filled the toolbar
 * then, the buttons went from under GTK and the window crashed.
 */
static void
smoke_toolbar_hide(
	LatticeGtkBackend *self,
	GtkWidget         *row
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	g_autoptr(GPtrArray) buttons = g_ptr_array_new_with_free_func(g_object_unref);
	GtkWidget *other = NULL;
	GtkWidget *child;
	guint hovered = 0;
	guint kept = 0;
	guint i;

	smoke_find_rows(GTK_WIDGET(self->chat->view), rows);
	for (i = 0; i < rows->len && other == NULL; i++)
	{
		GtkWidget *w = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(w), "lattice-item");

		if (w != row && gtk_widget_get_mapped(w) && !lattice_timeline_item_is_virtual(item) &&
		    lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_TEXT)
			other = w;
	}
	if (other == NULL)
	{
		g_print("gui-smoke: toolbar hidden: no other message in view\n");
		return;
	}
	for (child = gtk_widget_get_first_child(self->chat->msg_toolbar); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
	{
		g_object_set_data(G_OBJECT(child), "lattice-smoke-row", other);
		g_object_set_data(G_OBJECT(child), "lattice-smoke-hovered", &hovered);
		g_signal_connect(child, "unmap", G_CALLBACK(on_smoke_toolbar_unmap), self->chat);
		g_ptr_array_add(buttons, g_object_ref(child));
	}
	lattice_gtk_message_toolbar_clear(self->chat);
	for (i = 0; i < buttons->len; i++)
	{
		child = g_ptr_array_index(buttons, i);
		g_signal_handlers_disconnect_by_func(child, on_smoke_toolbar_unmap, self->chat);
		kept += gtk_widget_get_parent(child) == self->chat->msg_toolbar ? 1 : 0;
	}
	g_print("gui-smoke: toolbar hidden with another message under the pointer: %s, %s, %s\n",
	        hovered > 0 ? "told" : "NOT TOLD", gtk_widget_get_visible(self->chat->msg_toolbar) ? "SHOWN" : "hidden",
	        buttons->len > 0 && kept == buttons->len ? "buttons kept" : "BUTTONS GONE");
}

/*
 * smoke_message_actions:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_MESSAGE_ACTIONS=1, --demo): your own
 * newest message is highlighted the way the pointer does (the toolbar
 * shows its buttons); its right-click menu lists every action and its
 * "Copy text as" page; Markdown and org reach the clipboard; Pin pins it
 * (the menu then offers Unpin).  The menus are saved beside the
 * screenshot.  One step per timeout.
 */
static gboolean
smoke_message_actions(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static guint step;
	static guint tries;
	static gboolean started;
	static GtkWidget *menu;
	GtkWidget *row = self->chat != NULL ? smoke_own_row(self) : NULL;
	LatticeTimelineItem *item = row != NULL ? g_object_get_data(G_OBJECT(row), "lattice-item") : NULL;
	g_autofree gchar *state = NULL;

	if (row == NULL)
	{
		if (step++ < 20)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: no message of your own to act on\n");
		return G_SOURCE_REMOVE;
	}
	/* the message in view first (a pointer only reaches what shows) */
	if (!started)
	{
		guint position = 0;

		if (!gtk_widget_get_mapped(row) && tries++ < 20)
		{
			if (self->chat->timeline != NULL &&
			    lattice_timeline_model_lookup(self->chat->timeline, lattice_timeline_item_get_event_id(item),
			                                  &position) != NULL)
				gtk_list_view_scroll_to(self->chat->view, position, GTK_LIST_SCROLL_NONE, NULL);
			return G_SOURCE_CONTINUE;
		}
		started = TRUE;
		step = 0;
	}
	switch (step++)
	{
	case 0:
	default:
		lattice_gtk_chat_hover_row(self->chat, row);
		state = lattice_gtk_message_toolbar_describe(self->chat);
		g_print("gui-smoke: toolbar %s\n", state);
		menu = lattice_gtk_chat_show_menu(self->chat, item, row, 60, 10);
		return G_SOURCE_CONTINUE;
	case 1:
		state = lattice_gtk_message_menu_describe(menu);
		g_print("gui-smoke: menu: %s\n", state);
		smoke_save_popover(menu, "menu");
		lattice_gtk_message_menu_activate(menu, "copy-page");
		return G_SOURCE_CONTINUE;
	case 2:
		smoke_save_popover(menu, "menu-copy");
		lattice_gtk_message_menu_activate(menu, "copy-markdown");
		gdk_clipboard_read_text_async(gtk_widget_get_clipboard(self->window), NULL, on_smoke_clipboard,
		                              (gpointer)"Markdown");
		return G_SOURCE_CONTINUE;
	case 3:
		menu = lattice_gtk_chat_show_menu(self->chat, item, row, 60, 10);
		lattice_gtk_message_menu_activate(menu, "copy-org");
		gdk_clipboard_read_text_async(gtk_widget_get_clipboard(self->window), NULL, on_smoke_clipboard, (gpointer)"org");
		return G_SOURCE_CONTINUE;
	case 4:
		menu = lattice_gtk_chat_show_menu(self->chat, item, row, 60, 10);
		g_print("gui-smoke: pin offered: %s\n", lattice_gtk_message_menu_activate(menu, "pin") ? "yes" : "no");
		return G_SOURCE_CONTINUE;
	case 5:
		menu = lattice_gtk_chat_show_menu(self->chat, item, row, 60, 10);
		state = lattice_gtk_message_menu_describe(menu);
		g_print("gui-smoke: after pinning, the menu: %s\n", state);
		gtk_popover_popdown(GTK_POPOVER(menu));
		return G_SOURCE_CONTINUE;
	case 6:
		/* the toolbar again (Unpin now) */
		lattice_gtk_message_toolbar_clear(self->chat);
		lattice_gtk_chat_hover_row(self->chat, row);
		state = lattice_gtk_message_toolbar_describe(self->chat);
		g_print("gui-smoke: toolbar after pinning %s\n", state);
		smoke_toolbar_hide(self, row);
		return G_SOURCE_CONTINUE;
	case 7:
		/* for the screenshot: a message in view, highlighted; with
		 * LATTICE_GUI_SMOKE_MESSAGE_DIALOG, one of its dialogs open
		 * (forward, share, remove) */
		lattice_gtk_message_toolbar_clear(self->chat);
		if (smoke_visible_row(self) != NULL)
		{
			const gchar *dialog = g_getenv("LATTICE_GUI_SMOKE_MESSAGE_DIALOG");
			/* Remove: your own message (others' need a moderator) */
			GtkWidget *visible = g_strcmp0(dialog, "remove") == 0 ? row : smoke_visible_row(self);

			lattice_gtk_chat_hover_row(self->chat, visible);
			if (dialog != NULL)
			{
				menu = lattice_gtk_chat_show_menu(self->chat, g_object_get_data(G_OBJECT(visible), "lattice-item"),
				                                  visible, 60, 10);
				g_print("gui-smoke: dialog %s opened: %s\n", dialog,
				        lattice_gtk_message_menu_activate(menu, dialog) ? "yes" : "no");
			}
		}
		return G_SOURCE_REMOVE;
	}
}

/* a second later: another quality, picked in the bar */
static gboolean
screenshot_video_quality(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *picked = lattice_gtk_video_switch_quality(self);
	static guint tries;

	/* not playing yet (a real link is still being looked up): again */
	if (picked == NULL && ++tries < 60)
		return G_SOURCE_CONTINUE;
	g_print("gui-smoke: quality picked: %s\n", picked != NULL ? picked : "(none)");
	return G_SOURCE_REMOVE;
}

static gboolean
screenshot_video(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *state = NULL;
	g_autofree gchar *thumbs = lattice_gtk_video_describe_thumbnails(self);
	static guint waited;
	gboolean upload = g_strcmp0(g_getenv("LATTICE_SCREENSHOT_VIDEO"), "upload") == 0;

	/* the thumbnail arrives (fetched, decoded off the UI thread): up to 3 s
	 * (an uploaded file's card shows its BlurHash at once) */
	if (!upload && strncmp(thumbs, "thumbnails 0 ", 13) == 0 && ++waited < 30)
		return G_SOURCE_CONTINUE;
	g_print("gui-smoke: before play: %s\n", thumbs);
	lattice_gtk_video_play_first(self, upload);
	state = lattice_gtk_video_describe(self);
	g_print("gui-smoke: %s\n", state);
	if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_QUALITY") != NULL)
		g_timeout_add(500, screenshot_video_quality, self);
	if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_SEEK") != NULL)
		g_timeout_add(500, screenshot_video_seek, self);
	if (g_getenv("LATTICE_GUI_SMOKE_VIDEO_FULLSCREEN") != NULL)
		g_timeout_add(1500, screenshot_video_fullscreen, self);
	return G_SOURCE_REMOVE;
}

/* LATTICE_SCREENSHOT_GAME=<kind>: the room's game of that kind, popped out. */
static gboolean
screenshot_game(
	gpointer user_data
){
	LatticeGtkBackend *self;

	self = LATTICE_GTK_BACKEND(user_data);
	self->screenshot_window = lattice_gtk_game_screenshot(self->chat, g_getenv("LATTICE_SCREENSHOT_GAME"));
	if (self->screenshot_window == NULL)
		g_printerr("lattice: no %s game in this room to pop out\n", g_getenv("LATTICE_SCREENSHOT_GAME"));
	return G_SOURCE_REMOVE;
}

/* How long screenshot_tick() waits for the call smoke run's frames. */
#define SMOKE_READY_DEADLINE_US (10 * G_USEC_PER_SEC)

static gboolean
screenshot_tick(
	gpointer user_data
){
	LatticeGtkBackend *self;
	const gchar *path;
	GdkPaintable *paintable;
	GtkSnapshot *snapshot;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GskRenderer *renderer;
	gint w;
	gint h;

	self = LATTICE_GTK_BACKEND(user_data);
	/* the keys run still waits for a search's or a query's results
	 * (smoke_keys_wait(), bounded by its own deadline): its report comes
	 * before the picture and the quit */
	if (self->smoke_settle_next != NULL)
	{
		g_timeout_add(100, screenshot_tick, self);
		return G_SOURCE_REMOVE;
	}
	/* the rooms that stream in: all of them, and laid out (bounded by the
	 * headless script's own limit) */
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ROOMS"), "start") == 0 &&
	    (GPOINTER_TO_INT(g_object_get_data(G_OBJECT(self->window), "lattice-smoke-batch")) < SMOKE_ROOM_BATCHES ||
	     self->rooms_arrived > 0 || self->rooms_picked > 0 || self->rooms_top_id != 0))
	{
		g_timeout_add(200, screenshot_tick, self);
		return G_SOURCE_REMOVE;
	}
	/* the call smoke run: wait (on the main loop, up to
	 * SMOKE_READY_DEADLINE_US) until the demo's call has delivered what
	 * the report is checked for (its first frames arrive from GStreamer
	 * threads, later on a loaded machine), rather than sampling it after
	 * a fixed delay; past the deadline the report says what is missing */
	if (!lattice_gtk_call_smoke_ready(self))
	{
		if (self->smoke_ready_since == 0)
			self->smoke_ready_since = g_get_monotonic_time();
		if (g_get_monotonic_time() - self->smoke_ready_since < SMOKE_READY_DEADLINE_US)
		{
			g_timeout_add(100, screenshot_tick, self);
			return G_SOURCE_REMOVE;
		}
		g_print("gui-smoke: call not ready after %d s\n", (gint)(SMOKE_READY_DEADLINE_US / G_USEC_PER_SEC));
	}
	else if (self->smoke_ready_since != 0)
	{
		/* once: a retry below (nothing drawn yet) comes back here */
		g_print("gui-smoke: call ready after waiting %" G_GINT64_FORMAT " ms\n",
		        (g_get_monotonic_time() - self->smoke_ready_since) / 1000);
		self->smoke_ready_since = 0;
	}
	path = g_getenv("LATTICE_SCREENSHOT");
	if (g_getenv("LATTICE_SCREENSHOT_VIDEO") != NULL)
	{
		g_autofree gchar *state = lattice_gtk_video_describe(self);

		g_print("gui-smoke: at the screenshot, %s\n", state);
	}
	{
		/* a popped-out window (LATTICE_SCREENSHOT_GAME), else the main one */
		GtkWidget *target = self->screenshot_window != NULL ? self->screenshot_window : self->window;

		w = gtk_widget_get_width(target);
		h = gtk_widget_get_height(target);
		paintable = gtk_widget_paintable_new(target);
		snapshot = gtk_snapshot_new();
		gdk_paintable_snapshot(paintable, snapshot, w, h);
		node = gtk_snapshot_free_to_node(snapshot);
		renderer = gtk_native_get_renderer(GTK_NATIVE(target));
	}
	g_object_unref(paintable);

	/* nothing drawn yet (a frame still pending, e.g. a call whose media
	 * stack starts on first use): try again shortly rather than quitting
	 * without a picture and without a word (a flaky gui-smoke) */
	if ((node == NULL || renderer == NULL || w <= 0 || h <= 0) && self->screenshot_tries < 20)
	{
		self->screenshot_tries++;
		g_timeout_add(250, screenshot_tick, self);
		return G_SOURCE_REMOVE;
	}
	lattice_gtk_call_report(self);
	send_report(self);
	if (g_getenv("LATTICE_GUI_SMOKE_AI") != NULL && lattice_gtk_ai_smoke(self))
	{
		/* the AI pane is checked a moment later, and quits; the picture first */
		if (node != NULL && renderer != NULL)
		{
			texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
			gdk_texture_save_to_png(texture, path);
		}
		return G_SOURCE_REMOVE;
	}
	if (node == NULL || renderer == NULL)
		g_printerr("lattice: nothing was drawn; no screenshot at %s\n", path);
	else
	{
		texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
		if (!gdk_texture_save_to_png(texture, path))
			g_printerr("lattice: could not write %s\n", path);
	}
	if (g_getenv("LATTICE_SCREENSHOT_COMPOSER") != NULL)
		lattice_gtk_composer_emoji_smoke(self->chat);
	/* the send run checks a paste outlives its pane, then quits */
	if (paste_outlives_pane_start(self))
		return G_SOURCE_REMOVE;
	g_application_quit(G_APPLICATION(self->adw_app));
	return G_SOURCE_REMOVE;
}

/*
 * smoke_hold_us:
 *
 * How long gui-smoke keeps the signed-in window up before the screenshot:
 * 1.5 s, or LATTICE_GUI_SMOKE_HOLD_S seconds (1 to 600) to watch a real
 * session for a while (receiving, the connection state).
 */
static gint64
smoke_hold_us(void)
{
	const gchar *hold = g_getenv("LATTICE_GUI_SMOKE_HOLD_S");
	guint64 s;

	if (hold != NULL && g_ascii_string_to_unsigned(hold, 10, 1, 600, &s, NULL))
		return (gint64)s * G_USEC_PER_SEC;
	return 1500 * 1000;
}

/*
 * smoke_tick:
 *
 * make gui-smoke: once the signed-in account shows rooms (and a moment
 * to draw them), the screenshot; a deadline fails the run.
 */
static gboolean
smoke_tick(
	gpointer user_data
){
	LatticeGtkBackend *self;
	guint rooms;

	self = LATTICE_GTK_BACKEND(user_data);
	rooms = g_list_model_get_n_items(G_LIST_MODEL(lattice_app_get_rooms(self->app)));
	if (rooms > 0 && lattice_app_get_active_account(self->app) != NULL &&
	    lattice_account_get_signed_in(lattice_app_get_active_account(self->app)))
	{
		if (self->smoke_seen == 0)
		{
			self->smoke_seen = g_get_monotonic_time();
			if (g_getenv("LATTICE_SCREENSHOT_ROOM") == NULL ||
			    !lattice_gtk_sidebar_select_room(self, g_getenv("LATTICE_SCREENSHOT_ROOM")))
				lattice_gtk_sidebar_select_first(self);
		}
		if (g_get_monotonic_time() - self->smoke_seen > smoke_hold_us())
		{
			if (g_getenv("LATTICE_GUI_SMOKE_KEYS") != NULL)
			{
				g_print("gui-smoke: signed in as %s, %u rooms\n",
				        lattice_account_get_user_id(lattice_app_get_active_account(self->app)), rooms);
				return smoke_keys_typed(self);
			}
			if (g_getenv("LATTICE_GUI_SMOKE_FACE") != NULL)
			{
				lattice_gtk_accounts_smoke_face(self);
				return G_SOURCE_REMOVE;
			}
			if (g_getenv("LATTICE_GUI_SMOKE_ADDRESSES") != NULL)
			{
				lattice_gtk_room_addresses_smoke(self, screenshot_tick);
				return G_SOURCE_REMOVE;
			}
			if (g_getenv("LATTICE_GUI_SMOKE_EMOJI") != NULL)
			{
				lattice_gtk_emoji_smoke(self, screenshot_tick);
				return G_SOURCE_REMOVE;
			}
			if (g_getenv("LATTICE_GUI_SMOKE_SPACES") != NULL)
			{
				lattice_gtk_sidebar_smoke_spaces(self, screenshot_tick);
				return G_SOURCE_REMOVE;
			}
			if (g_getenv("LATTICE_GUI_SMOKE_PEOPLE") != NULL)
			{
				lattice_gtk_people_smoke_start(self, screenshot_tick);
				return G_SOURCE_REMOVE;
			}
			/* the Send later menu and the "Scheduled (N)" button first */
			if (self->chat != NULL && !smoke_send_later(self))
				return G_SOURCE_CONTINUE;
			smoke_status(self);
			g_print("gui-smoke: signed in as %s, %u rooms\n",
			        lattice_account_get_user_id(lattice_app_get_active_account(self->app)), rooms);
			g_print("gui-smoke: connection %s\n", lattice_sync_state_get_label(lattice_app_get_sync_state(self->app)));
			/* signed in: the page for "no room open" must not ask to sign in */
			/* the first sync was limited: the rows above its batch came by
			 * back-pagination, because the batch did not fill the view */
			if (self->chat->timeline != NULL)
			{
				GListModel *rows = G_LIST_MODEL(self->chat->timeline);
				g_autoptr(LatticeTimelineItem) oldest = g_list_model_get_n_items(rows) > 0
				                                        ? g_list_model_get_item(rows, 0) : NULL;

				g_print("gui-smoke: history: %u rows, oldest \"%s\"\n", g_list_model_get_n_items(rows),
				        oldest != NULL && lattice_timeline_item_get_body(oldest) != NULL
				        ? lattice_timeline_item_get_body(oldest) : "");
			}
			if (g_getenv("LATTICE_GUI_SMOKE_FIT") != NULL)
			{
				lattice_gtk_fit_smoke(self);
				return G_SOURCE_REMOVE;
			}
			lattice_gtk_accounts_smoke_start(self);
			g_print("gui-smoke: welcome offers sign-in: %s\n",
			        self->chat->welcome_actions != NULL && gtk_widget_get_visible(self->chat->welcome_actions)
			        ? "yes" : "no");
			screenshot_tick(self);
			return G_SOURCE_REMOVE;
		}
		return G_SOURCE_CONTINUE;
	}
	if (g_get_monotonic_time() > self->smoke_deadline)
	{
		g_printerr("gui-smoke: no rooms after signing in\n");
		self->smoke_failed = TRUE;
		g_application_quit(G_APPLICATION(self->adw_app));
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* ── shortcuts ───────────────────────────────────────────────────────── */

/*
 * on_window_key:
 *
 * Window-wide keys, before any widget sees them: Ctrl+K room search,
 * Alt+Up/Down previous and next room, Escape leaves reply or edit mode
 * wherever focus is.  None while a minibuffer prompt is open: its keys
 * are its own.
 */
static gboolean
on_window_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkBackend *self;
	GdkModifierType mods;

	(void)controller;
	(void)keycode;
	self = LATTICE_GTK_BACKEND(user_data);
	/* a minibuffer prompt has every key (C-k moves up its list, Escape cancels it) */
	if (self->minibuffer != NULL && lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		return FALSE;
	/* so has a dialog (C-k moves up the sticker picker, not to the room
	 * search behind it) */
	if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) != NULL)
		return FALSE;
	mods = state & gtk_accelerator_get_default_mod_mask();
	if (mods == GDK_CONTROL_MASK && (keyval == GDK_KEY_k || keyval == GDK_KEY_K))
	{
		lattice_gtk_sidebar_focus_search(self);
		return TRUE;
	}
	if (mods == GDK_ALT_MASK && (keyval == GDK_KEY_Up || keyval == GDK_KEY_Down))
	{
		lattice_gtk_sidebar_move(self, keyval == GDK_KEY_Up ? -1 : 1);
		return TRUE;
	}
	if (mods == GDK_ALT_MASK && keyval == GDK_KEY_End)
	{
		lattice_gtk_chat_scroll_to_bottom(self->chat);
		return TRUE;
	}
	return FALSE;
}

static void
on_action_shortcuts(
	GSimpleAction *action,
	GVariant      *param,
	gpointer       user_data
){
	LatticeGtkBackend *self;
	AdwDialog *dialog;
	GtkWidget *grid;
	guint i;
	static const gchar *const keys[][2] =
	{
		{ "Ctrl+K", "search rooms" },
		{ "Ctrl+F", "search the open room's messages" },
		{ "Ctrl+Shift+F", "search every room (ui.keymap none)" },
		{ "Ctrl+Shift+L", "the query pane (ui.keymap none)" },
		{ "Ctrl+Shift+P", "the command palette (ui.keymap none)" },
		{ "F1", "every key in force (ui.keymap none)" },
		{ "Alt+Up / Alt+Down", "previous / next room" },
		{ "Enter", "send (composer.send_on_enter)" },
		{ "Shift+Enter", "new line" },
		{ "Up (empty composer)", "edit your last message" },
		{ "Escape", "close completion, cancel reply or edit" },
		{ "Tab / Up / Down", "completion: / commands, @ people, : emoji, # rooms" },
		{ "Alt+End", "jump to the latest message" },
		{ "Right-click a message", "reply, react, edit, copy, view source, delete" },
		{ "Ctrl+,", "preferences" },
		{ "Ctrl+Q", "quit" },
	};

	(void)action;
	(void)param;
	self = LATTICE_GTK_BACKEND(user_data);
	/* two columns that wrap: a phone is narrower than the longest line */
	grid = gtk_grid_new();
	gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
	gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
	for (i = 0; i < G_N_ELEMENTS(keys); i++)
	{
		guint column;

		for (column = 0; column < 2; column++)
		{
			GtkWidget *label = gtk_label_new(keys[i][column]);

			gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
			gtk_label_set_yalign(GTK_LABEL(label), 0.0f);
			gtk_label_set_wrap(GTK_LABEL(label), TRUE);
			gtk_label_set_max_width_chars(GTK_LABEL(label), column == 0 ? 20 : 48);
			gtk_widget_set_hexpand(label, column == 1);
			if (column == 0)
				gtk_widget_add_css_class(label, "dim-label");
			gtk_grid_attach(GTK_GRID(grid), label, (gint)column, (gint)i, 1, 1);
		}
	}
	dialog = adw_alert_dialog_new("Keyboard shortcuts", NULL);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), grid);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_set_content_width(dialog, 520);
	adw_dialog_present(dialog, self->window);
}

/* Appearance options the transcript draws with: rebuild its rows. */
static void
on_appearance_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self;

	(void)config;
	(void)key;
	self = LATTICE_GTK_BACKEND(user_data);
	lattice_gtk_tiles_foreach(self, lattice_gtk_chat_reload);
}

static void
pane_narrow(
	LatticeGtkChat *chat
){
	lattice_gtk_chat_set_narrow(chat, adw_overlay_split_view_get_collapsed(chat->backend->split));
}

/* The split view's collapsed state shows the "rooms" button in the header,
 * and is what "narrow" means to the panes and the dashboard. */
static void
on_collapsed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self;

	(void)pspec;
	self = LATTICE_GTK_BACKEND(user_data);
	/* on the first pane (the top-left one) */
	if (self->panes != NULL && self->panes->len > 0)
		gtk_widget_set_visible(((LatticeGtkChat *)g_ptr_array_index(self->panes, 0))->sidebar_button,
		                       adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(object)));
	lattice_gtk_tiles_foreach(self, pane_narrow);
	lattice_gtk_threads_set_narrow(self, adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(object)));
	lattice_gtk_dashboard_set_narrow(self, adw_overlay_split_view_get_collapsed(ADW_OVERLAY_SPLIT_VIEW(object)));
}

/*
 * on_close_request:
 *
 * The window is closed: hidden while its tray icon is there to bring it
 * back (ui.close_to_tray), else the end of lattice, which saves every
 * pane's draft first.  The pop-out windows (a video, a game) end too: the
 * accounts, the notifications and everything behind those windows hang on
 * this one.  On Android it is the Back button that asks, and Quit that ends.
 */
static gboolean
on_close_request(
	GtkWindow *window,
	gpointer   user_data
){
	LatticeGtkBackend *self;

	(void)window;
	self = LATTICE_GTK_BACKEND(user_data);
#ifdef __ANDROID__
	/* Android's Back: a step back, and from the room list to the
	 * background, where the accounts stay open (a new start would ask
	 * for the passphrase again) */
	if (!self->quitting && !self->closing)
	{
		if (!lattice_gtk_touch_back(self))
			gtk_window_minimize(window);
		return TRUE;
	}
#endif
	if (!self->quitting && lattice_gtk_tray_close_hides(self))
	{
		lattice_gtk_window_hide(self);
		return TRUE;
	}
	/* every pane's draft */
	lattice_gtk_tiles_foreach(self, lattice_gtk_composer_unbind);
	self->closing = TRUE;
	/* a start from now on would ask a window that is going away to show:
	 * give the name back, so it waits for the store's lock instead */
	if (self->instance != NULL)
		lattice_instance_release(self->instance);
	g_application_quit(G_APPLICATION(self->adw_app));
	return FALSE;
}

/* "WxH" from LATTICE_SCREENSHOT_SIZE, for screenshots only. */
static void
screenshot_size(
	gint *w,
	gint *h
){
	const gchar *size;
	gint parsed_w;
	gint parsed_h;

	size = g_getenv("LATTICE_SCREENSHOT_SIZE");
	if (size != NULL && sscanf(size, "%dx%d", &parsed_w, &parsed_h) == 2 &&
	    parsed_w >= 320 && parsed_w <= 4096 && parsed_h >= 240 && parsed_h <= 4096)
	{
		*w = parsed_w;
		*h = parsed_h;
	}
}

/*
 * wants_first_room:
 *
 * Whether the window starts on a room rather than the dashboard:
 * ui.start_page first-room, or a screenshot or smoke run (they show a
 * room) unless it asks for the dashboard (LATTICE_SCREENSHOT_DASHBOARD).
 */
static gboolean
wants_first_room(
	LatticeGtkBackend *self
){
	g_autofree gchar *start = lattice_config_get_string(lattice_app_get_config(self->app), "ui.start_page");

	if (g_getenv("LATTICE_SCREENSHOT_DASHBOARD") != NULL)
		return FALSE;
	return g_strcmp0(start, "first-room") == 0 || self->smoke || g_getenv("LATTICE_SCREENSHOT") != NULL;
}

/* ui.start_page first-room with an account: the first room once there is one (up to a minute) */
static gboolean
first_room_tick(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	static guint ticks = 0;

	/* not behind the lock page: opening a room marks it read */
	if (lattice_gtk_is_locked(self))
		return G_SOURCE_CONTINUE;
	if (self->chat == NULL || self->chat->room_id != NULL || ++ticks > 240)
		return G_SOURCE_REMOVE;
	if (lattice_app_get_rooms(self->app) != NULL &&
	    g_list_model_get_n_items(G_LIST_MODEL(lattice_app_get_rooms(self->app))) > 0)
	{
		lattice_gtk_sidebar_select_first(self);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* LATTICE_SCREENSHOT_ROOM_INFO=1: the room info pane, after the first layout */
static gboolean
screenshot_room_info(
	gpointer user_data
){
	lattice_gtk_room_info_show(user_data);
	return G_SOURCE_REMOVE;
}

/*
 * on_window_active:
 *
 * The window gained or lost focus: presence follows
 * (lattice_app_set_user_active()), and what came in while nobody looked,
 * or while the window was hidden, is seen now.
 */
static void
on_window_active(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;
	gboolean active;

	(void)object;
	(void)pspec;
	if (self->app == NULL || self->window == NULL)
		return;
	active = lattice_gtk_window_in_front(self->window) && gtk_widget_get_visible(self->window);
	lattice_app_set_user_active(self->app, active);
	if (active)
		lattice_gtk_mark_all_seen(self);
#ifdef LATTICE_GTK_IOS
	lattice_gtk_push_window_changed(self);
#endif
}

static void
window_follow_dark(
	AdwStyleManager *style,
	GParamSpec      *pspec,
	gpointer         user_data
){
	(void)pspec;
	if (adw_style_manager_get_dark(style))
		gtk_widget_add_css_class(GTK_WIDGET(user_data), "lattice-dark");
	else
		gtk_widget_remove_css_class(GTK_WIDGET(user_data), "lattice-dark");
}

static void
on_activate(
	GApplication *application,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	GtkWidget *sidebar;
	AdwBreakpoint *breakpoint;
	GtkEventController *keys;
	LatticeConfig *config;
	gint width;
	gint height;
	static const GActionEntry actions[] = {
		{ "preferences", on_action_preferences, NULL, NULL, NULL, { 0 } },
		{ "about", on_action_about, NULL, NULL, NULL, { 0 } },
		{ "shortcuts", on_action_shortcuts, NULL, NULL, NULL, { 0 } },
		{ "security", on_action_security, NULL, NULL, NULL, { 0 } },
	};
	static const gchar *prefs_accels[] = { "<Control>comma", NULL };

	(void)application;
	self = LATTICE_GTK_BACKEND(user_data);
	if (self->window != NULL)
	{
		lattice_gtk_window_show(self, NULL);
		return;
	}
#ifdef LATTICE_HAVE_LIBSPELLING
	/* the composer is a GtkSourceView with libspelling's adapter */
	gtk_source_init();
	spelling_init();
#endif
	install_css(self);
	/* before the first window: each takes fingers (lattice-gtk-touch.c) */
	lattice_gtk_touch_init(self);
	g_action_map_add_action_entries(G_ACTION_MAP(self->adw_app), actions, G_N_ELEMENTS(actions), self);
	gtk_application_set_accels_for_action(GTK_APPLICATION(self->adw_app), "app.preferences", prefs_accels);
	/* Ctrl+= / Ctrl+- / Ctrl+0 (lattice-gtk-zoom.c) */
	lattice_gtk_zoom_init(self);
	apply_window_buttons(self);
#if defined(GDK_WINDOWING_MACOS) && GTK_CHECK_VERSION(4, 22, 0)
	apply_reduced_motion();
#endif
	g_signal_connect_object(lattice_app_get_config(self->app), "changed::ui.window_buttons",
	                        G_CALLBACK(on_window_buttons_changed), self, 0);

	/* make gui-smoke: the app lock closed before the window exists */
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_START_LOCKED"), "1") == 0 && lattice_app_get_demo(self->app) &&
	    g_getenv("LATTICE_SCREENSHOT") != NULL)
		smoke_lock_before_window(self);

	self->window = adw_application_window_new(GTK_APPLICATION(self->adw_app));
	/* the structural CSS has rules for a dark window (.lattice-dark) */
	g_signal_connect_object(adw_style_manager_get_default(), "notify::dark", G_CALLBACK(window_follow_dark),
	                        self->window, G_CONNECT_DEFAULT);
	window_follow_dark(adw_style_manager_get_default(), NULL, self->window);
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_START_LOCKED"), "1") == 0 && g_getenv("LATTICE_SCREENSHOT") != NULL)
		g_signal_connect(self->window, "map", G_CALLBACK(on_smoke_first_map), self);
	/* presence follows the window's focus (shared only with security.send_presence) */
	lattice_gtk_window_follow_front(self->window, G_CALLBACK(on_window_active), self);
	gtk_window_set_title(GTK_WINDOW(self->window), "lattice");
	width = 1100;
	height = 720;
	screenshot_size(&width, &height);
	gtk_window_set_default_size(GTK_WINDOW(self->window), width, height);
	/* the smallest phones: the cover screen of a fold is 344 px wide, and
	 * a phone on its side, or with its keyboard up, is not much over 300 high */
	gtk_widget_set_size_request(self->window, 320, 294);
	g_signal_connect(self->window, "close-request", G_CALLBACK(on_close_request), self);
#ifdef __ANDROID__
	/* libadwaita's dialog host was connected first, and takes Android's
	 * Back for "close the dialog": with a menu open in one, or a page of
	 * one, that is too much.  lattice_gtk_touch_back() closes dialogs too,
	 * in its turn */
	g_signal_handlers_block_matched(self->window, G_SIGNAL_MATCH_ID | G_SIGNAL_MATCH_DATA,
	                                g_signal_lookup("close-request", GTK_TYPE_WINDOW), 0, NULL, NULL,
	                                gtk_window_get_child(GTK_WINDOW(self->window)));
#endif

	self->split = ADW_OVERLAY_SPLIT_VIEW(adw_overlay_split_view_new());
	self->chat = lattice_gtk_chat_new(self);
	sidebar = lattice_gtk_sidebar_new(self);
	adw_overlay_split_view_set_sidebar(self->split, sidebar);
	/* the conversation, with the threads pane at its end */
	adw_overlay_split_view_set_content(self->split, lattice_gtk_sidebar_width_wrap(
	                                       self, lattice_gtk_threads_wrap(self, lattice_gtk_tiles_new(self))));
	/* the room list's width, and its edge to drag (lattice-gtk-sidebar-width.c) */
	lattice_gtk_sidebar_width_init(self);
	g_signal_connect(self->split, "notify::collapsed", G_CALLBACK(on_collapsed), self);

	self->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
	{
		GtkWidget *overlay;

		/* the incoming-call card floats over everything (lattice-gtk-call.c) */
		overlay = gtk_overlay_new();
		gtk_overlay_set_child(GTK_OVERLAY(overlay), GTK_WIDGET(self->split));
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), lattice_gtk_call_incoming_new(self));
		adw_toast_overlay_set_child(self->toasts, overlay);
	}
	/* the app lock's page sits beside everything else */
	{
		/* the minibuffer floats over the bottom of the window, as
		 * Emacs's completion does (lattice-gtk-keys.c) */
		GtkWidget *over = gtk_overlay_new();
		GtkWidget *mb = lattice_gtk_keys_init(self);

		gtk_overlay_set_child(GTK_OVERLAY(over), GTK_WIDGET(self->toasts));
		gtk_widget_set_valign(mb, GTK_ALIGN_END);
		gtk_widget_set_halign(mb, GTK_ALIGN_FILL);
		gtk_overlay_add_overlay(GTK_OVERLAY(over), mb);
#ifdef GDK_WINDOWING_MACOS
		/* the first dialog of a start waits for no shader */
		lattice_gtk_warmup_attach(GTK_OVERLAY(over));
#endif
		adw_application_window_set_content(ADW_APPLICATION_WINDOW(self->window), lattice_gtk_lock_wrap(self, over));
	}

	/*
	 * Breakpoints (the last one added that matches wins, so narrowest last):
	 *   - up to 1100sp the threads pane slides over the conversation
	 *     instead of sitting beside it: rail, room list, conversation and
	 *     a 300sp pane do not fit side by side;
	 *   - up to 720sp the room list slides over the conversation too.
	 */
	{
		GValue yes = G_VALUE_INIT;
		GObject *threads_split;

		g_value_init(&yes, G_TYPE_BOOLEAN);
		g_value_set_boolean(&yes, TRUE);
		threads_split = lattice_gtk_threads_get_split(self);

		breakpoint = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 1100sp"));
		if (threads_split != NULL)
			adw_breakpoint_add_setter(breakpoint, threads_split, "collapsed", &yes);
		adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(self->window), breakpoint);

		breakpoint = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 720sp"));
		adw_breakpoint_add_setter(breakpoint, G_OBJECT(self->split), "collapsed", &yes);
		if (threads_split != NULL)
			adw_breakpoint_add_setter(breakpoint, threads_split, "collapsed", &yes);
		adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(self->window), breakpoint);
		g_value_unset(&yes);
	}

	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_window_key), self);
	gtk_widget_add_controller(self->window, keys);

	config = lattice_app_get_config(self->app);
	g_signal_connect_object(config, "save-failed", G_CALLBACK(on_save_failed), self, 0);
	g_signal_connect_object(config, "changed::ui.compact", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.font", G_CALLBACK(on_font_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.monospace_font", G_CALLBACK(on_font_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.chat_width", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.chat_fill", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.show_avatars", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::media.hidden_rooms", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.show_read_receipts", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.time_format", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.tab_width", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::ui.show_typing", G_CALLBACK(on_appearance_changed), self, 0);
	/* what plays in the open conversation, and how */
	g_signal_connect_object(config, "changed::ui.gif_autoplay", G_CALLBACK(on_appearance_changed), self, 0);
	g_signal_connect_object(config, "changed::media.macos.animate_unencrypted", G_CALLBACK(on_appearance_changed),
	                        self, 0);
	g_signal_connect_object(config, "changed::media.macos.animate_encrypted", G_CALLBACK(on_appearance_changed),
	                        self, 0);

	/* the home screen, held by the main pane (lattice-gtk-dashboard.c) */
	lattice_gtk_dashboard_new(self);
	lattice_gtk_dashboard_attach(self, self->chat->home_bin);

	/* accounts: notifier, passphrase prompt, the account list (not in the demo) */
	lattice_gtk_accounts_start(self);
	lattice_gtk_security_follow(self);
	lattice_gtk_sidebar_bind(self);
	lattice_gtk_accounts_refresh(self);
	lattice_gtk_chat_update_welcome(self->chat);
	/* the start page (ui.start_page): the dashboard, or the first room
	 * (the demo's showcase); screenshots and smoke runs open a room unless
	 * they ask for the dashboard */
	if (!lattice_app_get_demo(self->app) && !self->smoke && g_getenv("LATTICE_SCREENSHOT") == NULL)
	{
		g_autofree gchar *start = lattice_config_get_string(lattice_app_get_config(self->app), "ui.start_page");

		if (g_strcmp0(start, "first-room") == 0)
			g_timeout_add(250, first_room_tick, self);
	}
	if (lattice_app_get_demo(self->app) && wants_first_room(self))
	{
		/* screenshots may pick the room (LATTICE_SCREENSHOT_ROOM=<room id>) */
		/* the showcase, by id: invitations sort first and are no showcase */
		if ((g_getenv("LATTICE_SCREENSHOT") == NULL || g_getenv("LATTICE_SCREENSHOT_ROOM") == NULL ||
		     !lattice_gtk_sidebar_select_room(self, g_getenv("LATTICE_SCREENSHOT_ROOM"))) &&
		    !lattice_gtk_sidebar_select_room(self, LATTICE_DEMO_ROOM_ID))
			lattice_gtk_sidebar_select_first(self);
		/* a choice made at start-up, not the user scrolling the list: it
		 * stays at its top while rooms arrive (lattice-gtk-sidebar.c) */
		self->rooms_user_time = 0;
	}
	gtk_window_present(GTK_WINDOW(self->window));
#ifdef G_OS_WIN32
	/* started from the installer or a shortcut: not behind their windows */
	lattice_gtk_windows_raise(self->window);
#endif
	/* Ctrl+Q, the tray icon (ui.tray) and what its menu does */
	lattice_gtk_tray_start(self);
	if (lattice_app_get_demo(self->app) && self->chat->room_id != NULL)
		lattice_gtk_composer_focus(self->chat);
	else if (self->chat->room_id == NULL)
		adw_window_title_set_title(self->chat->title, "Home");
	/* started locked: the page was set before the window was shown; now
	 * its entry can take the keyboard */
	if (lattice_gtk_is_locked(self))
		lattice_gtk_lock_show_page(self);

	lattice_gtk_share_start(self);
	lattice_gtk_background_start(self);
	/* the demo's media picker, open (screenshots, make gui-drive) */
	if (lattice_app_get_demo(self->app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "1") == 0)
		lattice_app_open_demo_media_picker(self->app, self->chat->room_id != NULL ? self->chat->room_id
		                                                                         : LATTICE_DEMO_ROOM_ID);
	/* and its cards */
	if (lattice_app_get_demo(self->app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "cards") == 0)
		lattice_app_open_demo_choices(self->app, LATTICE_DEMO_ROOM_ID);
	/* the sticker picker, open (screenshots, make gui-smoke) */
	if (lattice_app_get_demo(self->app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_STICKERS"), "1") == 0)
		lattice_gtk_emote_sticker_command(self->chat, NULL);
	/* text in the composer, its emoji as pictures (screenshots, make gui-smoke) */
	if (lattice_app_get_demo(self->app) && g_getenv("LATTICE_SCREENSHOT_COMPOSER") != NULL)
		lattice_gtk_composer_set_text(self->chat, g_getenv("LATTICE_SCREENSHOT_COMPOSER"));
	if (self->smoke)
	{
		lattice_gtk_login_autopilot(self);
		self->smoke_deadline = g_get_monotonic_time() + 40 * G_USEC_PER_SEC;
		g_timeout_add(250, smoke_tick, self);
	}
	else if (g_getenv("LATTICE_SCREENSHOT") != NULL)
	{
		/* with any of the screenshots below: the widths, once it is open */
		if (g_getenv("LATTICE_GUI_SMOKE_SHARE") != NULL && lattice_app_get_demo(self->app))
			lattice_gtk_share_smoke_start(self);
		if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_WIDTHS"), "1") == 0)
			g_timeout_add(2000, smoke_widths, self);
		if (g_getenv("LATTICE_GUI_SMOKE_FIT") != NULL && lattice_app_get_demo(self->app) && self->chat->room_id != NULL)
			lattice_gtk_fit_smoke(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_PREFS"), "1") == 0)
			lattice_gtk_show_preferences(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_LOGIN"), "1") == 0)
			lattice_gtk_login_show(self);

		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_ROOM_SETTINGS"), "1") == 0 && self->chat->room_id != NULL)
			lattice_gtk_room_settings_show(self, self->chat->room_id);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_SECURITY"), "1") == 0)
			lattice_gtk_security_show(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_SECURITY"), "restore") == 0)
		{
			/* the demo's pretend restore, caught midway by the screenshot */
			lattice_gtk_security_show(self);
			if (lattice_app_get_security(self->app) != NULL)
				lattice_security_center_restore_backup_async(lattice_app_get_security(self->app), NULL, NULL,
				                                             NULL, NULL);
		}
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_APP_LOCK"), "1") == 0)
			lattice_gtk_lock_show_page(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_SECURITY"), "key") == 0)
			lattice_gtk_recovery_key_show(self, g_strdup("EsTs shot reco very key0"),
			                              "Your key backup could not be made: the homeserver did not answer. Turn it on "
			                              "in Security & Privacy.");
		else if (g_getenv("LATTICE_SCREENSHOT_HELD") != NULL && lattice_app_get_demo(self->app))
			lattice_gtk_held_screenshot(self, g_getenv("LATTICE_SCREENSHOT_HELD"));
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_VERIFICATION"), "1") == 0)
			screenshot_verification(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_UNVERIFIED"), "1") == 0)
			screenshot_unverified(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_EXPORT"), "1") == 0 && self->chat->room_id != NULL)
			lattice_gtk_export_show(self, self->chat->room_id);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_QR_LOGIN"), "1") == 0)
			lattice_gtk_link_device_show(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_THREADS"), "1") == 0 && self->chat->room_id != NULL)
			lattice_gtk_threads_screenshot(self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_ROOM_INFO"), "1") == 0 && self->chat->room_id != NULL)
			g_timeout_add(300, screenshot_room_info, self);
		else if (g_getenv("LATTICE_GUI_SMOKE_PEOPLE") != NULL && self->chat->room_id != NULL)
			lattice_gtk_people_smoke_start(self, screenshot_tick);
		else if (g_getenv("LATTICE_SCREENSHOT_CALL") != NULL)
			lattice_gtk_call_screenshot(self, g_getenv("LATTICE_SCREENSHOT_CALL"));
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_VIDEO"), "1") == 0 ||
		         g_strcmp0(g_getenv("LATTICE_SCREENSHOT_VIDEO"), "upload") == 0)
			g_timeout_add(100, screenshot_video, self);
		else if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_SCROLL"), "top") == 0)
			g_timeout_add(700, screenshot_scroll_top, self);
		else if (g_getenv("LATTICE_SCREENSHOT_GAME") != NULL)
			g_timeout_add(700, screenshot_game, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_SEND"), "1") == 0)
			smoke_send(self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ROOMS"), "1") == 0)
			g_timeout_add(400, rooms_scroll_then_move, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ROOMS"), "start") == 0)
			g_timeout_add(100, rooms_stream_in, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_GROUPS"), "1") == 0)
			smoke_groups(self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TILES"), "1") == 0)
			g_timeout_add(300, smoke_tiles, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TILES"), "call") == 0)
			g_timeout_add(300, smoke_tiles_call, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_EDITOR_CLOSE"), "1") == 0)
			g_timeout_add(300, smoke_editor_close, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_VIEWER"), "1") == 0 ||
		         g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_VIEWER"), "close") == 0 ||
		         g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_VIEWER"), "avatar") == 0)
			g_timeout_add(300, smoke_viewer, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PRESENCE"), "1") == 0)
			g_timeout_add(500, smoke_presence, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_MEDIA"), "1") == 0 && self->chat->room_id != NULL)
			lattice_gtk_timeline_smoke_media(self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_UNREAD"), "1") == 0)
			g_timeout_add(800, smoke_unread_text, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_START_LOCKED"), "1") == 0)
			g_timeout_add(500, smoke_start_locked_check, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_FOCUS"), "1") == 0)
			g_timeout_add(300, smoke_focus, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PLAYER"), "1") == 0)
			g_timeout_add(300, smoke_player, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_MESSAGE_ACTIONS"), "1") == 0)
			g_timeout_add(400, smoke_message_actions, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_AUDIO"), "1") == 0)
			g_timeout_add(1000, smoke_audio, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PINNED"), "1") == 0)
			g_timeout_add(600, smoke_pinned, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TOOLBAR_PLACE"), "1") == 0)
			g_timeout_add(800, smoke_toolbar_place, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PREFS"), "1") == 0)
			lattice_gtk_prefs_smoke(self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_TOUCH"), "1") == 0)
			lattice_gtk_touch_smoke(self);
		else if (g_getenv("LATTICE_GUI_SMOKE_REPORT_MS") != NULL)
			/* real keys come from outside (the compositor): report later */
			g_timeout_add((guint)g_ascii_strtoull(g_getenv("LATTICE_GUI_SMOKE_REPORT_MS"), NULL, 10),
			              smoke_keys_report, self);
		else if (g_getenv("LATTICE_GUI_SMOKE_KEYS") != NULL)
			g_timeout_add(400, smoke_keys_typed, self);
		else if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_ZOOM"), "1") == 0)
		{
			g_autofree gchar *party = lattice_chat_controller_find_reaction_key(self->chat->controller, ":party:");

			/* a reaction with a custom emoji, below the message with two */
			if (party != NULL)
				lattice_chat_controller_toggle_reaction(self->chat->controller, "$dev-16", party, NULL);
			/* Ctrl+= twice, through the actions the keys are bound to */
			g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "zoom-in", NULL);
			g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "zoom-in", NULL);
		}
		/* a call needs a moment more: connecting, then the first frames */
		if (g_getenv("LATTICE_SCREENSHOT_WAIT_MS") != NULL)
			g_timeout_add((guint)CLAMP(g_ascii_strtoull(g_getenv("LATTICE_SCREENSHOT_WAIT_MS"), NULL, 10), 100, 120000),
			              screenshot_tick, self);
		else
			g_timeout_add(g_getenv("LATTICE_SCREENSHOT_CALL") != NULL || g_getenv("LATTICE_GUI_SMOKE_VIEWER") != NULL ||
			              g_getenv("LATTICE_SCREENSHOT_VIDEO") != NULL
			              ? 2500 : 1500, screenshot_tick, self);
	}
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
gtk_backend_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "gtk4";
}

static const gchar * const *
gtk_backend_get_aliases(
	LatticeBackend *backend
){
	(void)backend;
	return gtk_aliases;
}

static const gchar *
gtk_backend_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "GTK4/libadwaita desktop frontend";
}

/*
 * A GTK frontend needs a Wayland or X11 display.  Checking the
 * environment rather than calling gtk_init_check() keeps selection cheap
 * and side-effect free.  On Android GTK's runtime started this program for
 * its display: there always is one.
 */
static gboolean
gtk_backend_is_available(
	LatticeBackend  *backend,
	GError         **error
){
#ifdef GDK_WINDOWING_MACOS
	SecuritySessionId session;
	SessionAttributeBits attributes;

	(void)backend;
	/* macOS names no display in the environment; the login session says
	 * whether it has the desktop (one over ssh has not) */
	if (SessionGetInfo(callerSecuritySession, &session, &attributes) == errSessionSuccess &&
	    (attributes & sessionHasGraphicAccess) != 0)
		return TRUE;
#elif defined(GDK_WINDOWING_ANDROID) || defined(LATTICE_GTK_IOS) || defined(G_OS_WIN32)
	(void)backend;
	(void)error;
	return TRUE;
#else
	const gchar *wayland;
	const gchar *x11;

	(void)backend;
	wayland = g_getenv("WAYLAND_DISPLAY");
	x11 = g_getenv("DISPLAY");
	if ((wayland != NULL && *wayland != '\0') || (x11 != NULL && *x11 != '\0'))
		return TRUE;
#endif
#if !defined(GDK_WINDOWING_ANDROID) && !defined(G_OS_WIN32)
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "no graphical display");
	return FALSE;
#endif
}

#ifdef __ANDROID__
/*
 * Android has no fontconfig rules, so nothing says which of its fonts
 * "monospace" is: code and tables came in the proportional one.  Said here,
 * before GTK asks for the first font.
 */
static void
name_fixed_width_font(void)
{
	static const FcChar8 rule[] =
		"<?xml version=\"1.0\"?><!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\"><fontconfig>"
		"<alias binding=\"same\"><family>monospace</family><prefer><family>Droid Sans Mono</family>"
		"<family>Noto Sans Mono</family><family>Cutive Mono</family></prefer></alias></fontconfig>";

	if (!FcConfigParseAndLoadFromMemory(FcConfigGetCurrent(), rule, FcFalse))
		g_warning("fontconfig did not take the rule for the fixed-width font");
}
#endif

static gint
gtk_backend_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeGtkBackend *self;
	gint status;

	self = LATTICE_GTK_BACKEND(backend);
	self->app = app;
#ifdef GDK_WINDOWING_MACOS
	/*
	 * GTK drops what its renderer has not used for 15 seconds, compiled
	 * shaders included.  Mesa keeps those on disk; macOS compiles them
	 * again, for a second or two, so each menu, dialog and page opened
	 * after a pause froze the window.  Kept for a working day instead.
	 * Not -1, which would also stop GTK from freeing dead textures.
	 */
	g_setenv("GSK_CACHE_TIMEOUT", "28800", FALSE);
#endif
#ifdef __ANDROID__
	name_fixed_width_font();
#endif
	/* gui-smoke only with the screenshot path, i.e. under lattice-headless.sh */
	self->smoke = g_strcmp0(g_getenv("LATTICE_GUI_SMOKE"), "1") == 0 && g_getenv("LATTICE_SCREENSHOT") != NULL;
	/* a window on these accounts already: it is shown, and this one ends */
	if (!lattice_gtk_instance_claim(self, &status))
		return status;
	/*
	 * Not unique: GApplication knows one copy per session, and lattice runs
	 * one per account store (other profiles, any number of demos).
	 */
	self->adw_app = adw_application_new(LATTICE_GTK_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(self->adw_app, "activate", G_CALLBACK(on_activate), self);
	/* plugins load once the frontend is up; their commands reach the
	 * composer.  Read and compiled on a worker: the first frame never waits */
	lattice_plugin_manager_load_all_async(lattice_app_get_plugins(app), NULL, NULL, NULL);
	lattice_app_preload(app);
	lattice_gtk_video_init(self);
	status = g_application_run(G_APPLICATION(self->adw_app), argc, argv);
	self->closing = TRUE;
	/* no window to show any more: a start from now on gets the name and
	 * waits for the store's lock instead of being told "shown" */
	if (self->instance != NULL)
		lattice_instance_release(self->instance);
	lattice_gtk_touch_stop(self);
	lattice_gtk_tray_stop(self);
#ifdef G_OS_WIN32
	lattice_gtk_windows_stop();
#endif
	lattice_gtk_call_stop(self);
	lattice_gtk_accounts_stop(self);
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	lattice_gtk_video_clear(self);
	lattice_gtk_audio_clear(self);
	g_clear_object(&self->video_players);
	lattice_gtk_media_clear(self);
	self->banner = NULL;
	/* an open sticker picker gives the keyboard back as it closes: while
	 * the panes it goes to are still there */
	if (self->chat != NULL)
		lattice_gtk_tiles_foreach(self, lattice_gtk_stickers_close);
	if (lattice_gtk_threads_get_chat(self) != NULL)
		lattice_gtk_stickers_close(lattice_gtk_threads_get_chat(self));
	lattice_gtk_threads_free(self);
	lattice_gtk_dashboard_free(self);
	/* keys and the minibuffer go before the panes they act on */
	lattice_gtk_keys_free(self);
	if (self->minibuffer != NULL)
	{
		g_clear_signal_handler(&self->mb_changed_id, self->minibuffer);
		lattice_minibuffer_cancel(self->minibuffer);
		g_clear_object(&self->minibuffer);
	}
	self->mb_root = NULL;
	self->mb_keys = NULL;
	self->mb_buttons = NULL;
	self->mb_scroller = NULL;
	g_clear_pointer(&self->mb_typed, g_free);
	g_clear_weak_pointer(&self->mb_before);
	g_clear_pointer(&self->mb_pictures, g_hash_table_unref);
	/* the other panes first, then the focused one */
	lattice_gtk_tiles_free(self);
	g_clear_pointer(&self->chat, lattice_gtk_chat_free);
	/* the panes are gone: the pasted images go too (wiped on the I/O
	 * thread, which main() flushes before exiting) */
	lattice_gtk_share_teardown(self);
	lattice_gtk_background_teardown(self);
	g_clear_pointer(&self->pasted_dirs, g_ptr_array_unref);
	if (self->rooms != NULL && self->rooms_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	self->rooms_changed_id = 0;
	g_clear_handle_id(&self->rooms_top_id, g_source_remove);
	if (self->rooms != NULL && self->groups_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->groups_changed_id);
	self->groups_changed_id = 0;
	g_clear_pointer(&self->group_headers, g_ptr_array_unref);
	self->group_footer = NULL;
	g_clear_object(&self->room_sections);
	g_clear_object(&self->rooms);
	g_clear_object(&self->room_selection);
	g_clear_object(&self->adw_app);
	g_signal_handlers_disconnect_by_data(lattice_app_get_app_lock(app), self);
	lattice_gtk_lock_teardown(self);
	self->lock_stack = self->lock_page = self->lock_entry = self->lock_error = self->lock_unlock = NULL;
	self->window = NULL;
	self->app = NULL;
	return self->smoke_failed ? 1 : status;
}

static void
lattice_gtk_backend_finalize(
	GObject *object
){
	LatticeGtkBackend *self;

	self = LATTICE_GTK_BACKEND(object);
	/* the store's lock: held until here, after main() flushed the store */
	g_clear_object(&self->instance);
	g_clear_object(&self->structure_css);
	g_clear_object(&self->zoom_css);
	g_clear_object(&self->zoom_toast);
	g_clear_object(&self->palette_css);
	g_clear_object(&self->user_css);
	G_OBJECT_CLASS(lattice_gtk_backend_parent_class)->finalize(object);
}

static void
lattice_gtk_backend_class_init(
	LatticeGtkBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_gtk_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = gtk_backend_get_name;
	backend_class->get_aliases = gtk_backend_get_aliases;
	backend_class->get_description = gtk_backend_get_description;
	backend_class->is_available = gtk_backend_is_available;
	backend_class->run = gtk_backend_run;
}

static void
lattice_gtk_backend_init(
	LatticeGtkBackend *self
){
	(void)self;
}

/**
 * lattice_gtk_backend_new:
 *
 * Returns: (transfer full): the GTK frontend
 */
LatticeBackend *
lattice_gtk_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_GTK_BACKEND, NULL);
}
