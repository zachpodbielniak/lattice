/* lattice-gtk-room-settings.c - room details, settings and members; invitations
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The room settings dialog draws one LatticeRoom (lattice_app_get_room()):
 *
 *   General   name, topic, avatar; encryption (turning it on is
 *             irreversible, and the alert says so); who may join, who may read the
 *             history, guest access; the room's id and address; leave
 *   Members   invite; one row per member with their role, their shield
 *             and Verify in encrypted rooms, and Kick, Ban
 *             or a role menu (user, moderator, admin) where the user's
 *             power level allows (lattice_room_can())
 *
 * Rows the user may not change are insensitive.  Every action is the
 * library's async call; a failure (including the offline demo's "cannot
 * change rooms") is a toast.  Names, topics and ids are untrusted and set
 * as plain text only.
 *
 * The invite bar sits above the composer of a room the user was invited
 * to: Accept or Decline.
 */

#include "lattice-gtk-private.h"

/* The most member rows the dialog draws (big rooms are not paged here). */
#define MEMBER_ROWS_MAX (200)

typedef struct
{
	LatticeGtkBackend *self;
	LatticeRoom       *room;      /* ref */
	GtkWidget         *members;   /* AdwPreferencesGroup */
	GPtrArray         *rows;      /* member rows, to remove them */
	gulong             members_id;
	gboolean           quiet;     /* filling widgets: no actions */
} Settings;

static void
settings_free(
	gpointer data
){
	Settings *s;

	s = data;
	if (s->members_id != 0)
		g_signal_handler_disconnect(lattice_room_get_members(s->room), s->members_id);
	g_ptr_array_unref(s->rows);
	g_object_unref(s->room);
	g_free(s);
}

/* Every action ends here: a toast on failure. */
static void
on_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
}

/* ── general ─────────────────────────────────────────────────────────── */

static void
on_name_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Settings *s = user_data;

	lattice_room_set_name_async(s->room, gtk_editable_get_text(GTK_EDITABLE(row)), NULL, on_action_done, s->self);
}

static void
on_topic_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Settings *s = user_data;

	lattice_room_set_topic_async(s->room, gtk_editable_get_text(GTK_EDITABLE(row)), NULL, on_action_done, s->self);
}

/* The room's picture, now and whenever it changes; initials without one. */
static void
on_room_avatar(
	LatticeRoom *room,
	GParamSpec  *pspec,
	gpointer     user_data
){
	GtkWidget *avatar = user_data;

	(void)pspec;
	if (lattice_room_get_avatar_mxc(room) == NULL)
		adw_avatar_set_custom_image(ADW_AVATAR(avatar), NULL);
	lattice_gtk_media_load_avatar(g_object_get_data(G_OBJECT(avatar), "lattice-backend"), avatar,
	                              lattice_room_get_avatar_mxc(room));
}

/* The chooser is another process's window: it stays while the settings close
 * (the app lock closes them), so it holds what it needs itself. */
typedef struct
{
	LatticeGtkBackend *self;  /* ref */
	LatticeRoom       *room;  /* ref */
} AvatarPick;

static void
avatar_pick_free(
	AvatarPick *pick
){
	g_object_unref(pick->room);
	g_object_unref(pick->self);
	g_free(pick);
}

static void
on_avatar_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AvatarPick *pick = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_gtk_file_fetch_finish(pick->self, result, &error);

	(void)source;
	if (path != NULL && pick->self->window != NULL)
		lattice_room_set_avatar_async(pick->room, path, NULL, on_action_done, pick->self);
	else if (path == NULL && pick->self->window != NULL)
		lattice_gtk_toast(pick->self, error->message);
	avatar_pick_free(pick);
}

static void
on_avatar_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);

	if (file != NULL)
		lattice_gtk_file_fetch_async(file, on_avatar_fetched, user_data);
	else
		avatar_pick_free(user_data);
}

/**
 * lattice_gtk_room_avatar_choose:
 * @self: the backend
 * @room_id: a room or a space
 *
 * Asks for a picture and makes it the room's.  The library refuses it
 * where the user may not change that; a toast says so.
 */
void
lattice_gtk_room_avatar_choose(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);
	g_autoptr(GtkFileDialog) chooser = NULL;
	AvatarPick *pick;

	if (room == NULL)
	{
		lattice_gtk_toast(self, "No details for this room");
		return;
	}
	chooser = gtk_file_dialog_new();
	pick = g_new0(AvatarPick, 1);
	pick->self = g_object_ref(self);
	pick->room = g_object_ref(room);
	gtk_file_dialog_set_title(chooser, "Choose a picture");
#ifdef LATTICE_GTK_IOS
	lattice_gtk_file_dialog_photos(chooser, FALSE);
#endif
	gtk_file_dialog_open(chooser, GTK_WINDOW(self->window), NULL, on_avatar_chosen, pick);
}

static void
on_avatar_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Settings *s = user_data;

	(void)button;
	lattice_gtk_room_avatar_choose(s->self, lattice_room_get_room_id(s->room));
}

static void
on_encrypt_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Settings *s;
	GtkWidget *row;

	s = user_data;
	row = g_object_get_data(G_OBJECT(dialog), "lattice-row");
	if (g_strcmp0(response, "encrypt") == 0)
	{
		lattice_room_enable_encryption_async(s->room, NULL, on_action_done, s->self);
		gtk_widget_set_sensitive(row, FALSE);
		return;
	}
	s->quiet = TRUE;
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), FALSE);
	s->quiet = FALSE;
}

/*
 * on_encrypt_toggled:
 *
 * Turning encryption on cannot be undone: the alert says so before
 * anything happens.
 */
static void
on_encrypt_toggled(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Settings *s;
	AdwDialog *dialog;

	(void)pspec;
	s = user_data;
	if (s->quiet || !adw_switch_row_get_active(ADW_SWITCH_ROW(object)))
		return;
	dialog = adw_alert_dialog_new("Turn on end-to-end encryption?",
	                              "This cannot be undone: once a room is encrypted it stays encrypted. "
	                              "Bridges and bots that cannot read encrypted messages will stop working, and "
	                              "people who join later cannot read what was said before.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "encrypt", "Turn on", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "encrypt", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data(G_OBJECT(dialog), "lattice-row", object);
	g_signal_connect(dialog, "response", G_CALLBACK(on_encrypt_response), s);
	adw_dialog_present(dialog, GTK_WIDGET(object));
}

static const LatticeJoinRule join_rules[] = {
	LATTICE_JOIN_RULE_PUBLIC, LATTICE_JOIN_RULE_INVITE, LATTICE_JOIN_RULE_KNOCK
};
static const gchar * const join_labels[] = { "Anyone", "Invited people only", "Anyone can ask to join", NULL };
static const gchar * const history_labels[] = {
	"Members, since this setting", "Members, since they were invited", "Members, since they joined",
	"Anyone", NULL
};

static void
on_join_rule(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Settings *s = user_data;
	guint i;

	(void)pspec;
	i = adw_combo_row_get_selected(ADW_COMBO_ROW(object));
	if (!s->quiet && i < G_N_ELEMENTS(join_rules))
		lattice_room_set_join_rule_async(s->room, join_rules[i], NULL, on_action_done, s->self);
}

static void
on_history(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Settings *s = user_data;
	guint i;

	(void)pspec;
	i = adw_combo_row_get_selected(ADW_COMBO_ROW(object));
	if (!s->quiet && i <= LATTICE_HISTORY_VISIBILITY_WORLD_READABLE)
		lattice_room_set_history_visibility_async(s->room, (LatticeHistoryVisibility)i, NULL, on_action_done,
		                                          s->self);
}

static void
on_guests(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Settings *s = user_data;

	(void)pspec;
	if (!s->quiet)
		lattice_room_set_guest_access_async(s->room, adw_switch_row_get_active(ADW_SWITCH_ROW(object)), NULL,
		                                    on_action_done, s->self);
}

static void
on_leave_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Settings *s = user_data;

	(void)dialog;
	if (g_strcmp0(response, "leave") == 0)
		lattice_room_leave_async(s->room, NULL, on_action_done, s->self);
}

static void
on_leave_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Settings *s = user_data;
	AdwDialog *dialog;

	dialog = lattice_room_get_is_space(s->room)
	         ? adw_alert_dialog_new("Leave this space?", "You stay in its rooms and chats. You will need an "
	                                "invitation to come back to a private space.")
	         : adw_alert_dialog_new("Leave this room?",
	                                "You will need an invitation to come back to a private room.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Stay", "leave", "Leave", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "leave", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_leave_response), user_data);
	adw_dialog_present(dialog, GTK_WIDGET(button));
}

static GtkWidget *
combo_row(
	const gchar         *title,
	const gchar * const *labels,
	guint                selected
){
	GtkWidget *row;

	row = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(gtk_string_list_new(labels)));
	adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
	return row;
}

/* An informational row: plain text the user may select and copy. */
static GtkWidget *
info_row(
	const gchar *title,
	const gchar *value
){
	GtkWidget *row;

	row = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), value != NULL ? value : "\xe2\x80\x94");
	adw_action_row_set_subtitle_selectable(ADW_ACTION_ROW(row), TRUE);
	return row;
}

static void
on_media_toggled(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	Settings *s = user_data;
	g_autoptr(GError) error = NULL;

	(void)pspec;
	if (!lattice_app_set_room_media_hidden(s->self->app, lattice_room_get_room_id(s->room),
	                                       !adw_switch_row_get_active(ADW_SWITCH_ROW(row)), &error))
		lattice_gtk_toast(s->self, error->message);
}

static GtkWidget *
general_page(
	Settings *s
){
	LatticeRoom *room;
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *row;
	GtkWidget *button;
	GtkWidget *avatar;
	guint i;
	guint selected;

	room = s->room;
	page = adw_preferences_page_new();
	adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "General");
	adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page), "emblem-system-symbolic");

	/* details */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Details");
	row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Name");
	gtk_editable_set_text(GTK_EDITABLE(row), lattice_room_get_name(room) != NULL ? lattice_room_get_name(room) : "");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_NAME));
	g_signal_connect(row, "apply", G_CALLBACK(on_name_apply), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Topic");
	gtk_editable_set_text(GTK_EDITABLE(row), lattice_room_get_topic(room) != NULL ? lattice_room_get_topic(room) : "");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_TOPIC));
	g_signal_connect(row, "apply", G_CALLBACK(on_topic_apply), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Avatar");
	avatar = adw_avatar_new(32, lattice_room_get_display_name(room), TRUE);
	g_object_set_data(G_OBJECT(avatar), "lattice-backend", s->self);
	g_signal_connect_object(room, "notify::avatar-mxc", G_CALLBACK(on_room_avatar), avatar, G_CONNECT_DEFAULT);
	on_room_avatar(room, NULL, avatar);
	adw_action_row_add_prefix(ADW_ACTION_ROW(row), avatar);
	button = gtk_button_new_with_label("Change\xe2\x80\xa6");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", G_CALLBACK(on_avatar_clicked), s);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_AVATAR));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	lattice_gtk_room_addresses_add(s->self, room, ADW_PREFERENCES_PAGE(page));

	/* notifications: the room's push-rule level */
	group = lattice_gtk_notifications_room_group_new(s->self, lattice_room_get_room_id(room));
	if (group != NULL)
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* access and privacy */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Privacy");
	row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "End-to-end encryption");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), lattice_room_get_encrypted(room)
	                            ? "On, and it cannot be turned off"
	                            : "Cannot be turned off once on");
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), lattice_room_get_encrypted(room));
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION));
	g_signal_connect(row, "notify::active", G_CALLBACK(on_encrypt_toggled), s);
	/* a space has no messages to encrypt */
	gtk_widget_set_visible(row, !lattice_room_get_is_space(room));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

	selected = 1;
	for (i = 0; i < G_N_ELEMENTS(join_rules); i++)
		if (join_rules[i] == lattice_room_get_join_rule(room))
			selected = i;
	row = combo_row("Who can join", join_labels, selected);
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE));
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_join_rule), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	row = combo_row("Who can read the history", history_labels, (guint)lattice_room_get_history_visibility(room));
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY));
	g_signal_connect(row, "notify::selected", G_CALLBACK(on_history), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Allow guests");
	adw_switch_row_set_active(ADW_SWITCH_ROW(row), lattice_room_get_guest_access(room));
	gtk_widget_set_sensitive(row, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS));
	g_signal_connect(row, "notify::active", G_CALLBACK(on_guests), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* this device's own; a space has no messages */
	if (!lattice_room_get_is_space(room))
	{
		group = adw_preferences_group_new();
		adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Media");
		row = adw_switch_row_new();
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Show media in the chat");
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Off: pictures, stickers and video previews stay hidden, and are "
		                            "not downloaded, until you click them. Only on this device.");
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), !lattice_app_get_room_media_hidden(s->self->app,
		                          lattice_room_get_room_id(room)));
		g_signal_connect(row, "notify::active", G_CALLBACK(on_media_toggled), s);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	}

	/* identity */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), lattice_room_get_is_space(room) ? "Space" : "Room");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), info_row("Room ID", lattice_room_get_room_id(room)));
	button = gtk_button_new_with_label(lattice_room_get_is_space(room) ? "Leave space" : "Leave room");
	gtk_widget_add_css_class(button, "destructive-action");
	gtk_widget_set_halign(button, GTK_ALIGN_START);
	gtk_widget_set_margin_top(button, 12);
	g_signal_connect(button, "clicked", G_CALLBACK(on_leave_clicked), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), button);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	return page;
}

/* ── members ─────────────────────────────────────────────────────────── */

static const gchar *
role_label(
	gint64 level
){
	if (level >= 100)
		return "Admin";
	if (level >= 50)
		return "Moderator";
	return NULL;
}

static void
on_member_action(
	GtkButton *button,
	gpointer   user_data
){
	Settings *s;
	const gchar *action;
	const gchar *user;
	GtkWidget *menu;

	s = user_data;
	action = g_object_get_data(G_OBJECT(button), "lattice-action");
	user = g_object_get_data(G_OBJECT(button), "lattice-user");
	menu = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	if (menu != NULL)
		gtk_popover_popdown(GTK_POPOVER(menu));
	if (g_strcmp0(action, "kick") == 0)
		lattice_room_kick_async(s->room, user, NULL, NULL, on_action_done, s->self);
	else if (g_strcmp0(action, "ban") == 0)
		lattice_room_ban_async(s->room, user, NULL, NULL, on_action_done, s->self);
	else if (g_strcmp0(action, "unban") == 0)
		lattice_room_unban_async(s->room, user, NULL, on_action_done, s->self);
	else if (g_strcmp0(action, "report") == 0)
		lattice_gtk_report_show(s->self, lattice_room_get_room_id(s->room), NULL, user);
	else if (g_strcmp0(action, "ignore") == 0)
		lattice_gtk_ignore_user(s->self, user, TRUE);
	else if (g_str_has_prefix(action, "level:"))
		lattice_room_set_power_level_async(s->room, user, g_ascii_strtoll(action + 6, NULL, 10), NULL,
		                                   on_action_done, s->self);
}

static GtkWidget *
member_button(
	Settings    *s,
	const gchar *label,
	const gchar *action,
	const gchar *user
){
	GtkWidget *button;

	button = gtk_button_new_with_label(label);
	gtk_widget_add_css_class(button, "flat");
	g_object_set_data(G_OBJECT(button), "lattice-action", (gpointer)action);
	g_object_set_data_full(G_OBJECT(button), "lattice-user", g_strdup(user), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_member_action), s);
	return button;
}

static void
on_member_verify(
	GtkButton *button,
	gpointer   user_data
){
	Settings *s = user_data;

	lattice_gtk_verify_member(s->self, lattice_room_get_room_id(s->room),
	                          g_object_get_data(G_OBJECT(button), "lattice-user"));
}

/*
 * member_row:
 *
 * One member: avatar, name, id and role (plain text); then what the user
 * may do to them.  Never to oneself.
 */
static GtkWidget *
member_row(
	Settings      *s,
	LatticeMember *member
){
	GtkWidget *row;
	GtkWidget *menu_button;
	GtkWidget *box;
	g_autofree gchar *subtitle = NULL;
	const gchar *role;
	const gchar *user;
	gboolean self_row;
	LatticeMembership membership;

	user = lattice_member_get_user_id(member);
	membership = lattice_member_get_membership(member);
	role = role_label(lattice_member_get_power_level(member));
	if (membership == LATTICE_MEMBERSHIP_INVITE)
		subtitle = g_strdup_printf("%s \xc2\xb7 invited", user);
	else if (membership == LATTICE_MEMBERSHIP_BAN)
		subtitle = g_strdup_printf("%s \xc2\xb7 banned", user);
	else if (role != NULL)
		subtitle = g_strdup_printf("%s \xc2\xb7 %s", user, role);
	else
		subtitle = g_strdup(user);
	row = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_member_get_display_name(member));
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	{
		GtkWidget *avatar = adw_avatar_new(32, lattice_member_get_display_name(member), TRUE);

		lattice_gtk_media_load_avatar(s->self, avatar, lattice_member_get_avatar_mxc(member));
		/* a click on the picture opens it in the viewer */
		lattice_gtk_avatar_make_viewable(s->self, avatar, lattice_member_get_avatar_mxc(member),
		                                 lattice_member_get_display_name(member));
		adw_action_row_add_prefix(ADW_ACTION_ROW(row), avatar);
	}

	self_row = g_strcmp0(user, lattice_app_get_own_user_id(s->self->app)) == 0;
	/* encrypted rooms: the member's shield, and verification for others */
	if (lattice_room_get_encrypted(s->room) && lattice_member_get_trust(member) != LATTICE_TRUST_LEVEL_NONE)
	{
		GtkWidget *shield = gtk_image_new();

		lattice_gtk_shield_update(shield, lattice_member_get_trust(member));
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), shield);
	}
	if (lattice_room_get_encrypted(s->room) && !self_row && membership == LATTICE_MEMBERSHIP_JOIN &&
	    lattice_member_get_trust(member) != LATTICE_TRUST_LEVEL_VERIFIED)
	{
		GtkWidget *verify = gtk_button_new_with_label("Verify");

		gtk_widget_set_valign(verify, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(verify, "flat");
		g_object_set_data_full(G_OBJECT(verify), "lattice-user", g_strdup(user), g_free);
		g_signal_connect(verify, "clicked", G_CALLBACK(on_member_verify), s);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), verify);
	}
	if (self_row || lattice_room_get_membership(s->room) != LATTICE_MEMBERSHIP_JOIN)
		return row;

	/* the actions, in a menu of plain buttons */
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	if (lattice_room_can(s->room, LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS))
	{
		gtk_box_append(GTK_BOX(box), member_button(s, "Make admin", "level:100", user));
		gtk_box_append(GTK_BOX(box), member_button(s, "Make moderator", "level:50", user));
		gtk_box_append(GTK_BOX(box), member_button(s, "Make regular member", "level:0", user));
	}
	if (membership == LATTICE_MEMBERSHIP_BAN && lattice_room_can(s->room, LATTICE_ROOM_PERMISSION_BAN))
		gtk_box_append(GTK_BOX(box), member_button(s, "Unban", "unban", user));
	if (membership != LATTICE_MEMBERSHIP_BAN && lattice_room_can(s->room, LATTICE_ROOM_PERMISSION_KICK))
		gtk_box_append(GTK_BOX(box), member_button(s, "Remove from room", "kick", user));
	if (membership != LATTICE_MEMBERSHIP_BAN && lattice_room_can(s->room, LATTICE_ROOM_PERMISSION_BAN))
		gtk_box_append(GTK_BOX(box), member_button(s, "Ban", "ban", user));
	gtk_box_append(GTK_BOX(box), member_button(s, "Report\xe2\x80\xa6", "report", user));
	gtk_box_append(GTK_BOX(box), member_button(s, "Ignore", "ignore", user));
	if (gtk_widget_get_first_child(box) == NULL)
	{
		g_object_ref_sink(box);
		g_object_unref(box);
		return row;
	}
	menu_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_button), "view-more-symbolic");
	gtk_widget_add_css_class(menu_button, "flat");
	gtk_widget_set_valign(menu_button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(menu_button, "Member actions");
	{
		GtkWidget *popover = gtk_popover_new();

		gtk_widget_add_css_class(popover, "menu");
		gtk_popover_set_child(GTK_POPOVER(popover), lattice_gtk_touch_menu_child(s->self->window, box));
		gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu_button), popover);
	}
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), menu_button);
	return row;
}

/* (Re)builds the member rows; AdwPreferencesGroup cannot list its own rows. */
static void
members_fill(
	Settings *s
){
	GListModel *members;
	guint i;
	guint n;
	g_autofree gchar *description = NULL;

	for (i = 0; i < s->rows->len; i++)
		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(s->members), s->rows->pdata[i]);
	g_ptr_array_set_size(s->rows, 0);
	members = lattice_room_get_members(s->room);
	n = g_list_model_get_n_items(members);
	for (i = 0; i < n && i < MEMBER_ROWS_MAX; i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
		GtkWidget *row = member_row(s, member);

		adw_preferences_group_add(ADW_PREFERENCES_GROUP(s->members), row);
		g_ptr_array_add(s->rows, row);
	}
	description = (n > MEMBER_ROWS_MAX) ? g_strdup_printf("%u members (the first %d are shown)", n, MEMBER_ROWS_MAX)
	                                    : g_strdup_printf("%u member%s", n, n == 1 ? "" : "s");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(s->members), description);
}

static void
on_members_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	members_fill(user_data);
}

static void
on_invite_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Settings *s = user_data;
	g_autofree gchar *user = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(row))));

	if (*user == '\0')
		return;
	lattice_room_invite_async(s->room, user, NULL, on_action_done, s->self);
	gtk_editable_set_text(GTK_EDITABLE(row), "");
}

static GtkWidget *
members_page(
	Settings *s
){
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *row;

	page = adw_preferences_page_new();
	adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "Members");
	adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page), "system-users-symbolic");
	group = adw_preferences_group_new();
	row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Invite (a name or @user:server)");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
	gtk_widget_set_sensitive(row, lattice_room_can(s->room, LATTICE_ROOM_PERMISSION_INVITE));
	g_signal_connect(row, "apply", G_CALLBACK(on_invite_apply), s);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          lattice_gtk_people_new(s->self, row, lattice_room_get_members(s->room), FALSE));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	s->members = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(s->members), "Members");
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(s->members));
	members_fill(s);
	s->members_id = g_signal_connect(lattice_room_get_members(s->room), "items-changed",
	                                 G_CALLBACK(on_members_changed), s);
	return page;
}

typedef struct
{
	LatticeGtkBackend *self;
	void             (*show)(LatticeGtkBackend *self, const gchar *room_id);
} RoomWait;

static void
on_room_ready(
	LatticeRoom *room,
	gpointer     user_data
){
	RoomWait *wait = user_data;
	LatticeGtkBackend *self = wait->self;
	void (*show)(LatticeGtkBackend *, const gchar *) = wait->show;

	if (!lattice_room_get_ready(room))
		return;
	/* frees @wait */
	g_signal_handlers_disconnect_by_func(room, on_room_ready, user_data);
	/* the window may be closing by now */
	if (self->window != NULL)
		show(self, lattice_room_get_room_id(room));
}

static void
room_wait_free(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	g_free(data);
}

gboolean
lattice_gtk_room_wait(
	LatticeGtkBackend *self,
	LatticeRoom       *room,
	void             (*show)(LatticeGtkBackend *self, const gchar *room_id)
){
	RoomWait *wait;
	GClosure *closure;

	if (lattice_room_get_ready(room))
		return FALSE;
	wait = g_new0(RoomWait, 1);
	wait->self = self;
	wait->show = show;
	closure = g_cclosure_new(G_CALLBACK(on_room_ready), wait, room_wait_free);
	g_object_watch_closure(G_OBJECT(self), closure);
	g_signal_connect_closure(room, "changed", closure, FALSE);
	return TRUE;
}

/*
 * lattice_gtk_room_settings_show:
 *
 * The settings of @room_id (the active account's, or the demo's offline
 * room).
 */
void
lattice_gtk_room_settings_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeRoom *room;
	AdwPreferencesDialog *dialog;
	Settings *s;

	room = lattice_app_get_room(self->app, room_id);
	if (room == NULL)
	{
		lattice_gtk_toast(self, "No details for this room");
		return;
	}
	if (lattice_gtk_room_wait(self, room, lattice_gtk_room_settings_show))
		return;
	s = g_new0(Settings, 1);
	s->self = self;
	s->room = g_object_ref(room);
	s->rows = g_ptr_array_new();
	dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());
	lattice_gtk_dialog_allow_narrow(ADW_DIALOG(dialog));
	adw_dialog_set_title(ADW_DIALOG(dialog), lattice_room_get_display_name(room));
	g_object_set_data_full(G_OBJECT(dialog), "lattice-settings", s, settings_free);
	adw_preferences_dialog_add(dialog, ADW_PREFERENCES_PAGE(general_page(s)));
	adw_preferences_dialog_add(dialog, ADW_PREFERENCES_PAGE(members_page(s)));
	adw_preferences_dialog_add(dialog, ADW_PREFERENCES_PAGE(lattice_gtk_moderation_page_new(self, room)));
	adw_dialog_present(ADW_DIALOG(dialog), self->window);
}

/* ── invitations ─────────────────────────────────────────────────────── */

static void
on_invite_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
}

static void
on_invite_answer(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	LatticeRoom *room;

	chat = user_data;
	room = lattice_app_get_room(chat->backend->app, chat->room_id);
	if (room == NULL)
		return;
	if (g_strcmp0(g_object_get_data(G_OBJECT(button), "lattice-answer"), "accept") == 0)
		lattice_room_accept_invite_async(room, NULL, on_invite_done, chat->backend);
	else
		lattice_room_decline_invite_async(room, NULL, on_invite_done, chat->backend);
}

/* The bar above the composer of a room the user was invited to. */
GtkWidget *
lattice_gtk_invite_bar_new(
	LatticeGtkChat *chat
){
	GtkWidget *bar;
	GtkWidget *label;
	GtkWidget *button;
	GtkWidget *answers;

	/* the answers go below the text where both do not fit (larger text on
	 * a phone) */
	bar = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(bar), 12);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(bar), 8);
	adw_wrap_box_set_wrap_policy(ADW_WRAP_BOX(bar), ADW_WRAP_MINIMUM);
	answers = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_set_halign(answers, GTK_ALIGN_END);
	gtk_widget_set_valign(answers, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(bar, "toolbar");
	gtk_widget_set_margin_start(bar, 12);
	gtk_widget_set_margin_end(bar, 12);
	gtk_widget_set_margin_top(bar, 8);
	gtk_widget_set_margin_bottom(bar, 8);
	label = gtk_label_new("You were invited to this room.");
	g_object_set_data(G_OBJECT(bar), "lattice-invite-label", label);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_width_chars(GTK_LABEL(label), 20);
	gtk_widget_set_hexpand(label, TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), label);
	button = gtk_button_new_with_label("Decline");
	g_object_set_data(G_OBJECT(button), "lattice-answer", (gpointer)"decline");
	g_signal_connect(button, "clicked", G_CALLBACK(on_invite_answer), chat);
	gtk_box_append(GTK_BOX(answers), button);
	button = gtk_button_new_with_label("Accept");
	gtk_widget_add_css_class(button, "suggested-action");
	g_object_set_data(G_OBJECT(button), "lattice-answer", (gpointer)"accept");
	g_signal_connect(button, "clicked", G_CALLBACK(on_invite_answer), chat);
	gtk_box_append(GTK_BOX(answers), button);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), answers);
	gtk_widget_set_visible(bar, FALSE);
	return bar;
}

/* Shows the bar (and hides the composer) while the open room is an invitation. */
void
lattice_gtk_invite_bar_update(
	LatticeGtkChat *chat
){
	LatticeRoomListItem *item;
	gboolean invite;

	item = (chat->room_id != NULL) ? lattice_room_list_model_lookup(lattice_app_get_rooms(chat->backend->app),
	                                                                 chat->room_id) : NULL;
	invite = item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) != 0;
	gtk_widget_set_visible(chat->invite_bar, invite);
	gtk_widget_set_visible(chat->composer_clamp, !invite);
	if (invite)
		lattice_gtk_invite_bar_preview(chat);
}
