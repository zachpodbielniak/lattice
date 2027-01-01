/* lattice-gtk-fit.c - does every dialog fit a phone? (make gui-smoke)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A dialog that cannot get as narrow as the window is drawn past its
 * edge: on a phone the buttons are then off the screen, out of reach
 * (the emoji verification, 0.63.0).  GTK says nothing about it for a
 * dialog inside the window.
 *
 * LATTICE_GUI_SMOKE_FIT=1 (--demo, with LATTICE_SCREENSHOT) opens the
 * dialogs one after the other, and then the menus of every menu button,
 * in a window of LATTICE_SCREENSHOT_SIZE, and checks each one:
 *
 *   - no widget needs more width than the window has;
 *   - every button and entry lies inside the window, or inside something
 *     that scrolls to it.
 *
 * LATTICE_GUI_SMOKE_FIT_ROOMS=1 opens every room instead, and looks at the
 * whole window at each step through its loaded history: one message that is
 * too wide is drawn smaller than the others.  The user's own messages with
 * every kind of preview are added first: they have the least room.
 * LATTICE_GUI_SMOKE_FIT_TEXT=1.3 makes the text larger, as a phone's
 * settings do, and LATTICE_GUI_SMOKE_LINKS_OUT=1 draws video links as
 * Android does.
 *
 * A message that wraps must fill its place first: one narrower than what
 * it stands in was broken into short lines.
 *
 * Each failure is a line "gui-smoke: fit: NAME: ..." that names the
 * widget; the last line is "gui-smoke: fit: N checked, M do not fit".
 * With LATTICE_GUI_SMOKE_FIT=/a/folder a picture of each is saved there.
 */

#include "lattice-gtk-private.h"

#define FIT_SETTLE_MS (250)

typedef struct
{
	const gchar *name;
	void       (*open)(LatticeGtkBackend *self);
} FitStep;

typedef struct
{
	LatticeGtkBackend          *backend;
	LatticeVerificationSession *session;  /* the demo's, step by step */
	GPtrArray                  *menus;    /* the menu buttons on show */
	GtkWidget                  *other;    /* the step's own window, not a dialog */
	guint                       step;
	guint                       menu;
	guint                       checked;
	guint                       failed;
	guint                       waited;   /* ticks since it opened */
	guint                       room;     /* the next row of the room list */
	guint                       seen;     /* rooms opened */
	guint                       wrapped;  /* messages seen that wrap */
	guint                       page;     /* steps up the open room's history */
	guint                       pane;     /* the next of PANES */
	gboolean                    opened;
} Fit;

/* One run at a time: the openers get no data of their own. */
static Fit fit;

/* ── the dialogs ─────────────────────────────────────────────────────── */

static void
open_verify(
	LatticeGtkBackend *self
){
	LatticeSecurityCenter *security = lattice_app_get_security(self->app);

	g_clear_object(&fit.session);
	if (security != NULL)
		fit.session = lattice_security_center_verify_device(security, "@alice:lattice.demo", "ALICEPHONE", NULL);
	if (fit.session != NULL)
		lattice_gtk_verification_show(self, fit.session);
}

static void
open_verify_ready(
	LatticeGtkBackend *self
){
	open_verify(self);
	if (fit.session != NULL)
		lattice_verification_session_accept(fit.session, NULL);
}

static void
open_verify_emoji(
	LatticeGtkBackend *self
){
	open_verify(self);
	if (fit.session != NULL)
		lattice_verification_session_start_sas(fit.session, NULL);
}

static void
open_verify_cancelled(
	LatticeGtkBackend *self
){
	open_verify(self);
	if (fit.session != NULL)
		lattice_verification_session_cancel(fit.session);
}

static void
open_recovery_key(
	LatticeGtkBackend *self
){
	lattice_gtk_recovery_key_show(self, g_strdup("EsTs shot reco very key0 EsTs shot reco very key0 EsTs shot"),
	                              "Your key backup could not be made: the homeserver did not answer.");
}

static void
open_about(
	LatticeGtkBackend *self
){
	g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "about", NULL);
}

static void
open_shortcuts(
	LatticeGtkBackend *self
){
	g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), "shortcuts", NULL);
}

static GtkWidget *
find_navigation(
	GtkWidget *widget
){
	GtkWidget *child;
	GtkWidget *found = ADW_IS_NAVIGATION_VIEW(widget) ? widget : NULL;

	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = find_navigation(child);
	return found;
}

/* The page after the homeserver, with a button for each way to sign in. */
static void
open_login_methods(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;

	lattice_gtk_login_show(self);
	dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	adw_navigation_view_push_by_tag(ADW_NAVIGATION_VIEW(find_navigation(GTK_WIDGET(dialog))), "methods");
}

static void
open_directory(
	LatticeGtkBackend *self
){
	lattice_gtk_directory_show(self, NULL);
}

static void
open_export(
	LatticeGtkBackend *self
){
	lattice_gtk_export_show(self, self->chat->room_id);
}

static void
open_room_settings(
	LatticeGtkBackend *self
){
	lattice_gtk_room_settings_show(self, self->chat->room_id);
}

static void
open_room_invite(
	LatticeGtkBackend *self
){
	lattice_gtk_room_info_activate(self, LATTICE_ROOM_SIDEBAR_ENTRY_INVITE);
}

static void
open_room_leave(
	LatticeGtkBackend *self
){
	lattice_gtk_room_info_activate(self, LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE);
}

static void
open_report(
	LatticeGtkBackend *self
){
	lattice_gtk_report_show(self, self->chat->room_id, NULL, "@alice:lattice.demo");
}

static void
open_space_browser(
	LatticeGtkBackend *self
){
	lattice_gtk_space_browser_show(self, NULL);
}

static void
open_poll(
	LatticeGtkBackend *self
){
	lattice_gtk_poll_dialog(self->chat);
}

static void
open_location(
	LatticeGtkBackend *self
){
	lattice_gtk_location_dialog(self->chat);
}

static void
open_game(
	LatticeGtkBackend *self
){
	lattice_gtk_game_dialog(self->chat);
}

static void
open_pinned(
	LatticeGtkBackend *self
){
	lattice_gtk_pinned_list_show(self->chat);
}

static void
open_stickers(
	LatticeGtkBackend *self
){
	lattice_gtk_emote_sticker_command(self->chat, NULL);
}

static void
open_custom_emoji(
	LatticeGtkBackend *self
){
	lattice_gtk_emoji_dialog(self->chat);
}

static void
open_media_picker(
	LatticeGtkBackend *self
){
	lattice_app_open_demo_media_picker(self->app, self->chat->room_id);
}

static void
open_widget_add(
	LatticeGtkBackend *self
){
	lattice_gtk_widget_add_show(self, self->chat->room_id);
}

static void
open_text(
	LatticeGtkBackend *self
){
	lattice_gtk_show_text(self, "A command's answer",
	                      "a_long_word_that_no_line_of_a_phone_can_ever_hold_without_being_cut_somewhere = 1\n"
	                      "and a line of words that is longer than any phone is wide, which has to wrap\n");
}

/* a text file: a long word and a wide code block have to wrap */
static void
open_file_preview(
	LatticeGtkBackend *self
){
	lattice_gtk_file_preview_show(self, LATTICE_DEMO_NOTES_MXC,
	                              "release notes with quite a long name for a phone.md", "text/markdown");
}

static void
open_file_preview_page(
	LatticeGtkBackend *self
){
	lattice_gtk_file_preview_show(self, LATTICE_DEMO_PAGE_MXC,
	                              "release notes with quite a long name for a phone.html", "text/html");
}

static void
open_file_preview_pdf(
	LatticeGtkBackend *self
){
	lattice_gtk_file_preview_show(self, LATTICE_DEMO_PDF_MXC,
	                              "release notes with quite a long name for a phone.pdf", "application/pdf");
}

static void
open_query(
	LatticeGtkBackend *self
){
	lattice_gtk_query_open(self, NULL);
}

static void
open_player_audio(
	LatticeGtkBackend *self
){
	lattice_gtk_player_open(self, "mxc://lattice.demo/none", "a recording with quite a long file name.ogg", TRUE);
}

static void
open_player_video(
	LatticeGtkBackend *self
){
	lattice_gtk_player_open(self, "mxc://lattice.demo/none", "a film with quite a long file name.webm", FALSE);
}

static void
open_held(
	LatticeGtkBackend *self
){
	lattice_gtk_held_screenshot(self, "all");
}

static void
nothing(
	gpointer data
){
	(void)data;
}

static void
open_unverified(
	LatticeGtkBackend *self
){
	LatticeGtkTarget target = { 0 };

	target.backend = self;
	target.controller = self->chat->controller;
	lattice_gtk_unverified_ask(&target, "Two sessions in this room are not verified.", nothing, NULL, NULL);
}

static void
open_scan(
	LatticeGtkBackend *self
){
	open_verify(self);
	if (fit.session != NULL && lattice_gtk_scan_camera_available())
		lattice_gtk_scan_camera(self, G_OBJECT(fit.session));
}

/* A game's window is a window of its own: on Android a screen of its own. */
static void
open_game_window(
	LatticeGtkBackend *self,
	const gchar       *kind
){
	fit.other = lattice_gtk_game_screenshot(self->chat, kind);
	if (fit.other != NULL)
		gtk_window_set_default_size(GTK_WINDOW(fit.other), gtk_widget_get_width(self->window),
		                            gtk_widget_get_height(self->window));
}

static void
open_chess(
	LatticeGtkBackend *self
){
	open_game_window(self, "chess");
}

static void
open_battleship(
	LatticeGtkBackend *self
){
	open_game_window(self, "battleship");
}

static void
open_blackjack(
	LatticeGtkBackend *self
){
	open_game_window(self, "blackjack");
}

static void
open_poker(
	LatticeGtkBackend *self
){
	open_game_window(self, "poker");
}

static void
open_viewer(
	LatticeGtkBackend *self
){
	lattice_gtk_media_view_avatar(self, "mxc://lattice.demo/none", "a photo with quite a long file name.jpeg");
}

static void
open_widget_settings(
	LatticeGtkBackend *self
){
	LatticeDashboardBoard *board = lattice_dashboard_get_active(lattice_app_get_dashboard(self->app));
	g_autoptr(LatticeWidgetInstance) widget = NULL;

	if (board != NULL)
		widget = g_list_model_get_item(lattice_dashboard_board_get_widgets(board), 0);
	if (widget != NULL)
		lattice_gtk_widget_settings_show(self, widget);
}

/* The first row on show under @widget, or NULL. */
static GtkWidget *
find_row(
	GtkWidget *widget
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (!gtk_widget_get_mapped(widget))
		return NULL;
	if (g_object_get_data(G_OBJECT(widget), "lattice-item") != NULL)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = find_row(child);
	return found;
}

/* The menu of a message: a popover, so only its width is checked. */
static void
open_message_menu(
	LatticeGtkBackend *self
){
	GtkWidget *row = find_row(GTK_WIDGET(self->chat->view));

	if (row != NULL)
		fit.other = lattice_gtk_chat_show_menu(self->chat, g_object_get_data(G_OBJECT(row), "lattice-item"), row, 60, 10);
}

/* The list over the composer, on the demo's custom emoji: they come with
 * their pictures. */
static void
open_completion(
	LatticeGtkBackend *self
){
	if (self->chat->controller == NULL)
		return;
	gtk_text_buffer_set_text(self->chat->buffer, ":party", -1);
	fit.other = self->chat->completion_revealer;
}

/* What to react with: the emoji chooser, with the room's custom emoji. */
static void
open_react(
	LatticeGtkBackend *self
){
	GtkWidget *row = find_row(GTK_WIDGET(self->chat->view));

	if (row != NULL)
		fit.other = lattice_gtk_chat_react_picker(self->chat,
			lattice_timeline_item_get_event_id(g_object_get_data(G_OBJECT(row), "lattice-item")), row, 60, 10);
}

/* The same with as many custom emoji as a busy room has. */
static void
open_react_many(
	LatticeGtkBackend *self
){
	open_react(self);
	if (fit.other != NULL)
		lattice_gtk_emoji_chooser_smoke(fit.other, 90);
}

/*
 * show_locked_out:
 *
 * That dialog, closed, minimizes lattice and comes back.  The check closes
 * every dialog itself, so here the answer goes nowhere.
 */
static void
show_locked_out(
	LatticeGtkBackend *self,
	const GError      *error
){
	AdwDialog *dialog;

	lattice_gtk_locked_out_show(self, error);
	dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	if (dialog != NULL)
		g_signal_handlers_disconnect_by_data(dialog, self);
}

static void
open_locked_out(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");

	show_locked_out(self, error);
}

static void
open_key_gone(
	LatticeGtkBackend *self
){
	g_autoptr(GError) error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the key is gone");

	show_locked_out(self, error);
}

static const FitStep STEPS[] =
{
	{ "held", open_held },
	{ "unverified", open_unverified },
	{ "scan", open_scan },
	{ "verify-request", open_verify },
	{ "verify-ready", open_verify_ready },
	{ "verify-emoji", open_verify_emoji },
	{ "verify-cancelled", open_verify_cancelled },
	{ "security", lattice_gtk_security_show },
	{ "unlock", lattice_gtk_unlock_show },
	{ "recovery-key", open_recovery_key },
	{ "link-device", lattice_gtk_link_device_show },
	{ "account-admin", lattice_gtk_account_admin_show },
	{ "profile", lattice_gtk_profile_dialog },
	{ "app-lock", lattice_gtk_lock_settings_show },
	{ "locked-out", open_locked_out },
	{ "key-gone", open_key_gone },
	{ "login", lattice_gtk_login_show },
	{ "login-methods", open_login_methods },
	{ "preferences", lattice_gtk_show_preferences },
	{ "about", open_about },
	{ "shortcuts", open_shortcuts },
	{ "text", open_text },
	{ "directory", open_directory },
	{ "create-room", lattice_gtk_create_room_show },
	{ "create-space", lattice_gtk_create_space_show },
	{ "start-dm", lattice_gtk_start_dm_show },
	{ "join-room", lattice_gtk_join_room_show },
	{ "space-browser", open_space_browser },
	{ "room-settings", open_room_settings },
	{ "room-invite", open_room_invite },
	{ "room-leave", open_room_leave },
	{ "export", open_export },
	{ "report", open_report },
	{ "pinned", open_pinned },
	{ "poll", open_poll },
	{ "location", open_location },
	{ "game", open_game },
	{ "stickers", open_stickers },
	{ "custom-emoji", open_custom_emoji },
	{ "media-picker", open_media_picker },
	{ "widget-add", open_widget_add },
	{ "file-preview", open_file_preview },
	{ "file-preview-page", open_file_preview_page },
	{ "file-preview-pdf", open_file_preview_pdf },
	{ "query", open_query },
	{ "player-audio", open_player_audio },
	{ "player-video", open_player_video },
	{ "viewer", open_viewer },
	{ "widget-settings", open_widget_settings },
	{ "message-menu", open_message_menu },
	{ "completion", open_completion },
	{ "react", open_react },
	{ "react-many", open_react_many },
	{ "chess", open_chess },
	{ "battleship", open_battleship },
	{ "blackjack", open_blackjack },
	{ "poker", open_poker },
};

/* ── the check ───────────────────────────────────────────────────────── */

/* The deepest widget under @widget that needs more than @limit px. */
static GtkWidget *
widest(
	GtkWidget *widget,
	gint       limit
){
	GtkWidget *child;
	gint min = 0;

	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		if (!gtk_widget_get_visible(child))
			continue;
		gtk_widget_measure(child, GTK_ORIENTATION_HORIZONTAL, -1, &min, NULL, NULL, NULL);
		if (min > limit)
			return widest(child, limit);
	}
	return widget;
}

/* What a failure calls @widget: its type, and its text when it has one. */
static gchar *
describe(
	GtkWidget *widget
){
	const gchar *text = NULL;

	if (GTK_IS_LABEL(widget))
		text = gtk_label_get_text(GTK_LABEL(widget));
	else if (GTK_IS_BUTTON(widget))
		text = gtk_button_get_label(GTK_BUTTON(widget)) != NULL ? gtk_button_get_label(GTK_BUTTON(widget))
		                                                      : gtk_widget_get_tooltip_text(widget);
	return g_strdup_printf("%s%s%.40s%s", G_OBJECT_TYPE_NAME(widget), text != NULL ? " \"" : "",
	                       text != NULL ? text : "", text != NULL ? "\"" : "");
}

/* Buttons and entries under @widget outside @width x @height, printed. */
static guint
count_outside(
	const gchar *name,
	GtkWidget   *widget,
	GtkWidget   *root,
	gint         width,
	gint         height
){
	GtkWidget *child;
	graphene_rect_t box;
	guint n = 0;

	/* what scrolls can be scrolled to */
	if (!gtk_widget_get_mapped(widget) || GTK_IS_SCROLLED_WINDOW(widget))
		return 0;
	if ((GTK_IS_BUTTON(widget) || GTK_IS_TEXT(widget) || GTK_IS_SWITCH(widget)) &&
	    gtk_widget_compute_bounds(widget, root, &box) &&
	    (box.origin.x < -1 || box.origin.y < -1 || box.origin.x + box.size.width > (gfloat)(width + 1) ||
	     box.origin.y + box.size.height > (gfloat)(height + 1)))
	{
		g_autofree gchar *what = describe(widget);

		g_print("gui-smoke: fit: %s: %s is off the screen: x %.0f to %.0f of %d, y %.0f to %.0f of %d\n", name, what,
		        (gdouble)box.origin.x, (gdouble)(box.origin.x + box.size.width), width, (gdouble)box.origin.y,
		        (gdouble)(box.origin.y + box.size.height), height);
		return 1;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_outside(name, child, root, width, height);
	return n;
}

static void print_chain(const gchar *name, GtkWidget *wide);

/* Messages under @widget drawn smaller because something in them does not
 * get as narrow as the list (lattice_gtk_squeeze_bin_new()), printed. */
static guint
count_squeezed(
	const gchar *name,
	GtkWidget   *widget
){
	GtkWidget *child;
	guint n = 0;

	if (!gtk_widget_get_mapped(widget))
		return 0;
	if (LATTICE_IS_GTK_SIZE_BIN(widget) && lattice_gtk_size_bin_get_squeezed(LATTICE_GTK_SIZE_BIN(widget)))
	{
		g_print("gui-smoke: fit: %s: a message is drawn smaller: it has %d px\n", name, gtk_widget_get_width(widget));
		print_chain(name, widget);
		return 1;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_squeezed(name, child);
	return n;
}

/* Messages under @widget that wrap though there is room beside them,
 * printed.  A label is drawn in its own width; what it could have is its
 * parent's, or that of the widget that draws around it (inline code,
 * custom emoji). */
static guint
count_short_lines(
	const gchar *name,
	GtkWidget   *widget
){
	GtkWidget *child;
	guint n = 0;

	if (!gtk_widget_get_mapped(widget))
		return 0;
	if (GTK_IS_LABEL(widget) && gtk_widget_has_css_class(widget, "lattice-body"))
	{
		GtkWidget *drawn = widget;
		GtkWidget *place = gtk_widget_get_parent(widget);

		while (place != NULL && !GTK_IS_BOX(place))
		{
			drawn = place;
			place = gtk_widget_get_parent(place);
		}
		if (place == NULL || !pango_layout_is_wrapped(gtk_label_get_layout(GTK_LABEL(widget))))
			return 0;
		fit.wrapped++;
		if (gtk_widget_get_width(drawn) >= gtk_widget_get_width(place) - 2)
			return 0;
		g_print("gui-smoke: fit: %s: a message wraps at %d px of %d: \"%.40s\"\n", name, gtk_widget_get_width(drawn),
		        gtk_widget_get_width(place), gtk_label_get_text(GTK_LABEL(widget)));
		return 1;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_short_lines(name, child);
	return n;
}

/* @widget as it draws, into the folder LATTICE_GUI_SMOKE_FIT names. */
static void
save_picture(
	const gchar *name,
	GtkWidget   *widget
){
	const gchar *folder = g_getenv("LATTICE_GUI_SMOKE_FIT");
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GdkPaintable) paintable = NULL;
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GtkSnapshot *snapshot;
	GskRenderer *renderer = gtk_native_get_renderer(gtk_widget_get_native(widget));
	gint w = gtk_widget_get_width(widget);
	gint h = gtk_widget_get_height(widget);

	if (folder == NULL || !g_path_is_absolute(folder) || renderer == NULL || w <= 0 || h <= 0)
		return;
	paintable = gtk_widget_paintable_new(widget);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, snapshot, w, h);
	node = gtk_snapshot_free_to_node(snapshot);
	if (node == NULL)
		return;
	texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
	file = g_strdup_printf("%s.png", name);
	path = g_build_filename(folder, file, NULL);
	gdk_texture_save_to_png(texture, path);
}

/* What makes @wide need its width: its widest child, and theirs. */
static void
print_chain(
	const gchar *name,
	GtkWidget   *wide
){
	guint depth;

	for (depth = 0; depth < 12 && wide != NULL; depth++)
	{
		g_autoptr(GString) parts = g_string_new(NULL);
		GtkWidget *child;
		GtkWidget *next = NULL;
		gint most = 0;

		for (child = gtk_widget_get_first_child(wide); child != NULL; child = gtk_widget_get_next_sibling(child))
		{
			g_autofree gchar *part = describe(child);
			gint px = 0;

			if (!gtk_widget_get_visible(child))
				continue;
			gtk_widget_measure(child, GTK_ORIENTATION_HORIZONTAL, -1, &px, NULL, NULL, NULL);
			g_string_append_printf(parts, "%s%s %d", parts->len > 0 ? ", " : "", part, px);
			if (px > most)
			{
				most = px;
				next = child;
			}
		}
		if (next == NULL)
			return;
		g_print("gui-smoke: fit: %s:   %*s%s\n", name, (gint)depth, "", parts->str);
		wide = next;
	}
}

/* Checks @content, which is on show in (or over) @window. */
static void
check(
	const gchar *name,
	GtkWidget   *window,
	GtkWidget   *content,
	gboolean     inside
){
	gint width = gtk_widget_get_width(fit.backend->window);
	gint height = gtk_widget_get_height(fit.backend->window);
	gint min = 0;
	guint bad = 0;

	gtk_widget_measure(content, GTK_ORIENTATION_HORIZONTAL, -1, &min, NULL, NULL, NULL);
	if (min > width)
	{
		GtkWidget *wide = widest(content, width);
		g_autofree gchar *what = describe(wide);

		g_print("gui-smoke: fit: %s: needs %d px of %d: %s\n", name, min, width, what);
		print_chain(name, wide);
		bad++;
	}
	if (inside)
		bad += count_outside(name, content, window, width, height);
	bad += count_squeezed(name, content);
	bad += count_short_lines(name, content);
	fit.checked++;
	if (bad > 0)
		fit.failed++;
}

/* The dialog on top, or NULL. */
static AdwDialog *
top_dialog(void)
{
	return adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(fit.backend->window));
}

/* Whether @dialog has slid in: it is over the window, not below it. */
static gboolean
is_up(
	AdwDialog *dialog
){
	GtkWidget *child = adw_dialog_get_child(dialog);
	graphene_rect_t box;

	return child != NULL && gtk_widget_get_mapped(child) && gtk_widget_get_width(child) > 0 &&
	       gtk_widget_compute_bounds(child, fit.backend->window, &box) &&
	       box.origin.y < (gfloat)(gtk_widget_get_height(fit.backend->window) - 60);
}

static void
close_all(void)
{
	AdwDialog *dialog;
	guint i;

	for (i = 0; i < 8 && (dialog = top_dialog()) != NULL; i++)
		adw_dialog_force_close(dialog);
}

/* Collects the menu buttons on show under @widget. */
static void
find_menus(
	GtkWidget *widget,
	GPtrArray *menus
){
	GtkWidget *child;

	if (!gtk_widget_get_mapped(widget))
		return;
	if (GTK_IS_MENU_BUTTON(widget) && gtk_widget_get_sensitive(widget))
		g_ptr_array_add(menus, g_object_ref(widget));
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		find_menus(child, menus);
}

static void
open_info(
	LatticeGtkBackend *self
){
	(void)lattice_gtk_sidebar_select_room(self, "!lattice-dev:lattice.demo");
	lattice_gtk_room_info_show(self);
}

static void
open_thread(
	LatticeGtkBackend *self
){
	lattice_gtk_threads_open(self, "!lattice-dev:lattice.demo", "$dev-02");
}

static void
open_threads(
	LatticeGtkBackend *self
){
	lattice_gtk_threads_open_list(self);
}

static void
open_home(
	LatticeGtkBackend *self
){
	lattice_gtk_threads_close(self);
	lattice_gtk_show_home(self);
}

/* The demo's call with video: its tiles and controls. */
static void
open_call(
	LatticeGtkBackend *self
){
	(void)lattice_gtk_sidebar_select_room(self, LATTICE_DEMO_CALL_ROOM_ID);
	lattice_gtk_call_screenshot(self, "video");
}

/* The same call with a screen shared: the stage over the tiles. */
static void
open_call_stage(
	LatticeGtkBackend *self
){
	LatticeCall *call = self->chat->call;

	if (call != NULL && lattice_call_get_joined(call))
		lattice_call_set_screen_share_enabled_async(call, TRUE, NULL, NULL, NULL, NULL);
}

static const FitStep PANES[] = {
	{ "pane room info", open_info },
	{ "pane thread", open_thread },
	{ "pane threads", open_threads },
	{ "dashboard", open_home },
	{ "call", open_call },
	{ "call stage", open_call_stage }
};

/* Whether the pane that was opened shows what it is looked at for: the
 * demo's people come into its call one after the other. */
static gboolean
pane_ready(
	LatticeGtkBackend *self
){
	LatticeCall *call = self->chat->call;

	if (PANES[fit.pane].open == open_call)
		return call != NULL && g_list_model_get_n_items(lattice_call_get_participants(call)) >= 4;
	if (PANES[fit.pane].open == open_call_stage)
		return call != NULL && lattice_call_get_screen_sharing(call);
	return TRUE;
}

/*
 * rooms_tick:
 *
 * LATTICE_GUI_SMOKE_FIT_ROOMS: opens the rooms one after the other and
 * goes up the loaded history of each by a page at a time.  The list makes
 * widgets for the messages near the visible ones only, so each step sees
 * others.
 */
static gboolean
rooms_tick(
	gpointer data
){
	LatticeGtkBackend *self = fit.backend;
	GListModel *rooms = G_LIST_MODEL(self->rooms);
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller));

	(void)data;
	if (fit.opened)
	{
		g_autofree gchar *name = NULL;

		/* the first look waits for the room's messages and pictures */
		if (fit.page == 0 && fit.waited++ < 3)
			return G_SOURCE_CONTINUE;
		name = g_strdup_printf("room %s, page %u", adw_window_title_get_title(self->chat->title), fit.page);
		check(name, self->window, adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window)), TRUE);
		save_picture(name, self->window);
		if (gtk_adjustment_get_value(adj) > gtk_adjustment_get_lower(adj) && fit.page < 12)
		{
			fit.page++;
			gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) - gtk_adjustment_get_page_size(adj));
			return G_SOURCE_CONTINUE;
		}
		fit.opened = FALSE;
		fit.waited = 0;
	}
	while (fit.room < g_list_model_get_n_items(rooms))
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, fit.room++);
		const gchar *room_id = lattice_room_list_item_get_room_id(room);

		if (room_id == NULL || !lattice_gtk_sidebar_select_room(self, room_id))
			continue;
		fit.opened = TRUE;
		fit.waited = 0;
		fit.page = 0;
		fit.seen++;
		return G_SOURCE_CONTINUE;
	}
	/* what else the window shows: the dashboard, and a pane beside a room */
	if (fit.pane < G_N_ELEMENTS(PANES))
	{
		if (fit.waited++ == 0)
		{
			PANES[fit.pane].open(self);
			return G_SOURCE_CONTINUE;
		}
		if (fit.waited < 4)
			return G_SOURCE_CONTINUE;
		if (!pane_ready(self))
		{
			if (fit.waited < 40)
				return G_SOURCE_CONTINUE;
			g_print("gui-smoke: fit: %s: did not open\n", PANES[fit.pane].name);
			if (lattice_call_is_supported())
				fit.failed++;
		}
		check(PANES[fit.pane].name, self->window,
		      adw_application_window_get_content(ADW_APPLICATION_WINDOW(self->window)), TRUE);
		save_picture(PANES[fit.pane].name, self->window);
		fit.pane++;
		fit.waited = 0;
		return G_SOURCE_CONTINUE;
	}
	g_print("gui-smoke: fit: %u rooms, %u times a message that wraps\n", fit.seen, fit.wrapped);
	g_print("gui-smoke: fit: %u checked, %u do not fit\n", fit.checked, fit.failed);
	g_application_quit(G_APPLICATION(self->adw_app));
	return G_SOURCE_REMOVE;
}

static gboolean
fit_tick(
	gpointer data
){
	(void)data;
	if (fit.step < G_N_ELEMENTS(STEPS))
	{
		const FitStep *step = &STEPS[fit.step];

		if (!fit.opened)
		{
			close_all();
			fit.other = NULL;
			step->open(fit.backend);
			fit.opened = TRUE;
			fit.waited = 0;
			return G_SOURCE_CONTINUE;
		}
		/* a large one (the preferences) takes longer to come up */
		if (fit.waited++ < 8 && top_dialog() != NULL && !is_up(top_dialog()))
			return G_SOURCE_CONTINUE;
		/* and what is not a dialog may not be laid out yet */
		if (fit.waited < 8 && fit.other != NULL && gtk_widget_get_height(fit.other) == 0)
			return G_SOURCE_CONTINUE;
		fit.opened = FALSE;
		fit.step++;
		if (fit.other != NULL)
		{
			check(step->name, fit.other, fit.other, GTK_IS_WINDOW(fit.other));
			save_picture(step->name, fit.other);
			if (GTK_IS_WINDOW(fit.other))
				gtk_window_destroy(GTK_WINDOW(fit.other));
			else if (!GTK_IS_POPOVER(fit.other))
				gtk_text_buffer_set_text(fit.backend->chat->buffer, "", -1);
			else
				gtk_popover_popdown(GTK_POPOVER(fit.other));
			return G_SOURCE_CONTINUE;
		}
		if (top_dialog() == NULL)
		{
			g_print("gui-smoke: fit: %s: did not open\n", step->name);
			return G_SOURCE_CONTINUE;
		}
		check(step->name, fit.backend->window, adw_dialog_get_child(top_dialog()), TRUE);
		save_picture(step->name, fit.backend->window);
		return G_SOURCE_CONTINUE;
	}
	if (fit.menus == NULL)
	{
		close_all();
		g_clear_object(&fit.session);
		fit.menus = g_ptr_array_new_with_free_func(g_object_unref);
		check("window", fit.backend->window, adw_application_window_get_content(ADW_APPLICATION_WINDOW(fit.backend->window)), TRUE);
		save_picture("window", fit.backend->window);
		find_menus(fit.backend->window, fit.menus);
		return G_SOURCE_CONTINUE;
	}
	if (fit.menu < fit.menus->len)
	{
		GtkMenuButton *button = g_ptr_array_index(fit.menus, fit.menu);
		g_autofree gchar *name = NULL;

		if (!fit.opened)
		{
			gtk_menu_button_popup(button);
			fit.opened = TRUE;
			return G_SOURCE_CONTINUE;
		}
		fit.opened = FALSE;
		name = g_strdup_printf("menu-%u", fit.menu++);
		if (gtk_menu_button_get_popover(button) != NULL)
		{
			check(name, fit.backend->window, GTK_WIDGET(gtk_menu_button_get_popover(button)), FALSE);
			save_picture(name, GTK_WIDGET(gtk_menu_button_get_popover(button)));
		}
		gtk_menu_button_popdown(button);
		return G_SOURCE_CONTINUE;
	}
	g_clear_pointer(&fit.menus, g_ptr_array_unref);
	g_clear_object(&fit.session);
	g_print("gui-smoke: fit: %u checked, %u do not fit\n", fit.checked, fit.failed);
	g_application_quit(G_APPLICATION(fit.backend->adw_app));
	return G_SOURCE_REMOVE;
}

/**
 * lattice_gtk_fit_smoke:
 * @self: the backend, with the demo's window on show
 *
 * Starts the check (make gui-smoke, LATTICE_GUI_SMOKE_FIT).
 */
void
lattice_gtk_fit_smoke(
	LatticeGtkBackend *self
){
	const gchar *text = g_getenv("LATTICE_GUI_SMOKE_FIT_TEXT");

	fit.backend = self;
	/* a sheet that still slides in is below the screen */
	g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
	if (text != NULL)
	{
		gint dpi = 0;

		g_object_get(gtk_settings_get_default(), "gtk-xft-dpi", &dpi, NULL);
		if (dpi > 0)
			g_object_set(gtk_settings_get_default(), "gtk-xft-dpi",
			             (gint)(dpi * CLAMP(g_ascii_strtod(text, NULL), 0.5, 3.0)), NULL);
	}
	if (g_getenv("LATTICE_GUI_SMOKE_FIT_ROOMS") != NULL)
		lattice_app_add_demo_previews(self->app);
	g_timeout_add(FIT_SETTLE_MS, g_getenv("LATTICE_GUI_SMOKE_FIT_ROOMS") != NULL ? rooms_tick : fit_tick, NULL);
}
