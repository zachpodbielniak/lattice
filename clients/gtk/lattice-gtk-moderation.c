/* lattice-gtk-moderation.c - previews, knocking, reports, ACLs, joins, upgrades, ignoring
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The GTK half of liblattice's moderation API (lattice-moderation.h,
 * lattice-room-preview.h):
 *
 *   preview      before joining a typed address: name, topic, members,
 *                who may join; Join, or "Ask to join" with a reason
 *   report       a message (timeline menu), a room (room settings), a
 *                user (member menu), each with a reason
 *   moderation   a room settings page: server access (ACL) editor,
 *                joining from spaces (restricted rule), upgrade (asks
 *                first: it cannot be undone)
 *   tombstone    a banner above the timeline of a replaced room (open the
 *                new room) and of a room that continues an older one
 *   ignoring     "Ignore" in the member menu; the ignored users in the
 *                privacy preferences, each with "Stop ignoring"
 *
 * The library validates and decides (entries, power, own-server lockout,
 * room version); this file shows its answers as toasts.  Every string
 * from the server is plain text.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* ── shared ──────────────────────────────────────────────────────────── */

static void
on_room_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	const gchar *done;

	done = g_object_get_data(G_OBJECT(source), "lattice-done-toast");
	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, done != NULL ? done : "Done");
}

static void
on_account_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_account_moderation_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Done");
}

/* An alert with an entry; returns the entry (the dialog's extra child). */
static GtkWidget *
alert_with_entry(
	AdwDialog   *dialog,
	const gchar *placeholder
){
	GtkWidget *entry;

	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
	gtk_entry_set_max_length(GTK_ENTRY(entry), LATTICE_KNOCK_REASON_MAX);
	gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	return entry;
}

static const gchar *
alert_entry_text(
	AdwAlertDialog *dialog
){
	GtkWidget *entry;

	entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	return (entry != NULL) ? gtk_editable_get_text(GTK_EDITABLE(entry)) : NULL;
}

static void
open_when_ready(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	if (!lattice_gtk_sidebar_select_room(self, room_id))
	{
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
	}
}

/* The account (and the room) a question is about: a notification can bring
 * another account to the front under it. */
static void
dialog_keep_account(
	AdwDialog         *dialog,
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	LatticeRoom *room = room_id != NULL ? lattice_app_get_room(self->app, room_id) : NULL;

	if (account != NULL)
		g_object_set_data_full(G_OBJECT(dialog), "lattice-account", g_object_ref(account), g_object_unref);
	if (room != NULL)
		g_object_set_data_full(G_OBJECT(dialog), "lattice-room", g_object_ref(room), g_object_unref);
}

/* ── reports ─────────────────────────────────────────────────────────── */

static void
on_report_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	const gchar *event_id;
	const gchar *user_id;
	const gchar *reason;
	LatticeRoom *room;

	self = user_data;
	if (g_strcmp0(response, "report") != 0)
		return;
	event_id = g_object_get_data(G_OBJECT(dialog), "lattice-event");
	user_id = g_object_get_data(G_OBJECT(dialog), "lattice-user");
	reason = alert_entry_text(dialog);
	if (reason != NULL && *reason == '\0')
		reason = NULL;
	if (user_id != NULL)
	{
		LatticeAccount *account = g_object_get_data(G_OBJECT(dialog), "lattice-account");

		if (account == NULL)
		{
			lattice_gtk_toast(self, "The offline demo cannot report");
			return;
		}
		lattice_account_report_user_async(account, user_id, reason, NULL, on_account_action_done, self);
		return;
	}
	room = g_object_get_data(G_OBJECT(dialog), "lattice-room");
	if (room == NULL)
		return;
	g_object_set_data(G_OBJECT(room), "lattice-done-toast", (gpointer)"Reported to the server's administrators");
	if (event_id != NULL)
		lattice_room_report_event_async(room, event_id, reason, NULL, on_room_action_done, self);
	else
		lattice_room_report_async(room, reason, NULL, on_room_action_done, self);
}

/**
 * lattice_gtk_report_show:
 * @self: the backend
 * @room_id: (nullable): the room (of the message, or reported itself)
 * @event_id: (nullable): a message to report
 * @user_id: (nullable): a user to report
 *
 * Asks for a reason, then reports the message, the user or (with
 * neither) the room to the homeserver's administrators.
 */
void
lattice_gtk_report_show(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	const gchar       *user_id
){
	AdwDialog *dialog;
	const gchar *heading;

	heading = (user_id != NULL) ? "Report this user?" : (event_id != NULL) ? "Report this message?"
	                                                                        : "Report this room?";
	dialog = adw_alert_dialog_new(heading, "Your homeserver's administrators receive the report and your reason. "
	                                       "Room moderators are not told.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "report", "Report", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "report", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "report");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	alert_with_entry(dialog, "Reason (optional)");
	dialog_keep_account(dialog, self, room_id);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-event", g_strdup(event_id), g_free);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-user", g_strdup(user_id), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_report_response), self);
	adw_dialog_present(dialog, self->window);
}

/* ── ignoring ────────────────────────────────────────────────────────── */

static void
on_ignored(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_account_moderation_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Your ignore list was updated");
}

/**
 * lattice_gtk_ignore_user:
 * @self: the backend
 * @user_id: the user
 * @ignore: ignore, or stop ignoring
 *
 * Changes the active account's ignore list (their messages disappear
 * everywhere once the server confirms it).
 */
void
lattice_gtk_ignore_user(
	LatticeGtkBackend *self,
	const gchar       *user_id,
	gboolean           ignore
){
	LatticeAccount *account;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
	{
		lattice_gtk_toast(self, "The offline demo cannot ignore anyone");
		return;
	}
	lattice_account_ignore_user_async(account, user_id, ignore, NULL, on_ignored, self);
}

static void
on_unignore_clicked(
	GtkButton *button,
	gpointer   user_data
){
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	lattice_gtk_ignore_user(user_data, g_object_get_data(G_OBJECT(button), "lattice-user"), FALSE);
}

/**
 * lattice_gtk_ignored_group_new:
 * @self: the backend
 *
 * Returns: (transfer floating): the "Ignored users" preferences group,
 *   each with "Stop ignoring" (an empty note when there are none)
 */
GtkWidget *
lattice_gtk_ignored_group_new(
	LatticeGtkBackend *self
){
	GtkWidget *group;
	LatticeAccount *account;
	g_auto(GStrv) users = NULL;
	guint i;

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Ignored users");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "You see nothing they send, in any room. Ignore someone from a room's "
	                                      "member list.");
	account = lattice_app_get_active_account(self->app);
	users = (account != NULL) ? lattice_account_get_ignored_users(account) : g_new0(gchar *, 1);
	for (i = 0; users[i] != NULL; i++)
	{
		GtkWidget *row = adw_action_row_new();
		GtkWidget *button = gtk_button_new_with_label("Stop ignoring");

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), users[i]);
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		g_object_set_data_full(G_OBJECT(button), "lattice-user", g_strdup(users[i]), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_unignore_clicked), self);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	}
	if (users[0] == NULL)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Nobody is ignored");
		gtk_widget_add_css_class(row, "dim-label");
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	}
	return group;
}

/* ── previews and knocking ───────────────────────────────────────────── */

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		lattice_gtk_toast(user_data, error->message);
	else
		open_when_ready(user_data, room_id);
}

static void
on_knocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Asked to join; a moderator will let you in");
}

static void
on_preview_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	const gchar *target;

	self = user_data;
	account = g_object_get_data(G_OBJECT(dialog), "lattice-account");
	target = g_object_get_data(G_OBJECT(dialog), "lattice-target");
	if (account == NULL || target == NULL)
		return;
	if (g_strcmp0(response, "join") == 0)
		lattice_account_join_room_async(account, target, NULL, on_joined, self);
	else if (g_strcmp0(response, "knock") == 0)
	{
		const gchar *reason = alert_entry_text(dialog);

		lattice_account_knock_room_async(account, target, (reason != NULL && *reason != '\0') ? reason : NULL,
		                                 NULL, NULL, on_knocked, self);
	}
}

typedef struct
{
	LatticeGtkBackend *self;
	LatticeAccount    *account;  /* ref (nullable): who asked, and would join */
	gchar             *target;
} PreviewWait;

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PreviewWait *w;
	g_autoptr(LatticeRoomPreview) preview = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *body = NULL;
	AdwDialog *dialog;
	const gchar *name;

	w = user_data;
	preview = lattice_app_preview_room_finish(LATTICE_APP(source), result, &error);
	if (preview == NULL)
	{
		/* no preview (an old server, an unknown room): joining may still work */
		dialog = adw_alert_dialog_new(w->target, NULL);
		adw_alert_dialog_format_body(ADW_ALERT_DIALOG(dialog), "No preview of this room: %s", error->message);
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "join", "Try to join", NULL);
	}
	else
	{
		g_autofree gchar *line = lattice_room_preview_describe(preview);
		const gchar *topic = lattice_room_preview_get_topic(preview);

		name = lattice_room_preview_get_name(preview);
		if (name == NULL)
			name = lattice_room_preview_get_canonical_alias(preview);
		if (name == NULL)
			name = w->target;
		body = (topic != NULL) ? g_strdup_printf("%s\n\n%s", line, topic) : g_strdup(line);
		dialog = adw_alert_dialog_new(name, body);
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel");
		if (lattice_room_preview_get_can_knock(preview))
		{
			adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "knock", "Ask to join");
			adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "knock", ADW_RESPONSE_SUGGESTED);
			adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "knock");
			alert_with_entry(dialog, "Why you want to join (optional)");
		}
		else if (lattice_room_preview_get_membership(preview) == LATTICE_MEMBERSHIP_JOIN)
			open_when_ready(w->self, lattice_room_preview_get_room_id(preview));
		else
		{
			adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "join",
			                              lattice_room_preview_get_can_join(preview) ? "Join" : "Try to join");
			adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "join", ADW_RESPONSE_SUGGESTED);
			adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "join");
		}
	}
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-target", g_strdup(w->target), g_free);
	if (w->account != NULL)
		g_object_set_data_full(G_OBJECT(dialog), "lattice-account", g_object_ref(w->account), g_object_unref);
	g_signal_connect(dialog, "response", G_CALLBACK(on_preview_response), w->self);
	adw_dialog_present(dialog, w->self->window);
	g_clear_object(&w->account);
	g_free(w->target);
	g_free(w);
}

/**
 * lattice_gtk_room_preview_show:
 * @self: the backend
 * @target: a room address or id
 *
 * Fetches the room's preview and offers Join or "Ask to join" (with a
 * reason) after showing what the room is.
 */
void
lattice_gtk_room_preview_show(
	LatticeGtkBackend *self,
	const gchar       *target
){
	PreviewWait *w;

	w = g_new0(PreviewWait, 1);
	w->self = self;
	w->target = g_strdup(target);
	g_set_object(&w->account, lattice_app_get_active_account(self->app));
	lattice_app_preview_room_async(self->app, target, NULL, on_preview, w);
}

/* ── the invitation's preview ────────────────────────────────────────── */

typedef struct
{
	GtkWidget *label;   /* weak */
	gchar     *room_id;
} InviteWait;

static void
on_invite_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	InviteWait *w;
	g_autoptr(LatticeRoomPreview) preview = NULL;

	w = user_data;
	preview = lattice_app_preview_room_finish(LATTICE_APP(source), result, NULL);
	if (preview != NULL && w->label != NULL &&
	    g_strcmp0(g_object_get_data(G_OBJECT(w->label), "lattice-room"), w->room_id) == 0)
	{
		g_autofree gchar *line = lattice_room_preview_describe(preview);
		g_autofree gchar *text = NULL;
		const gchar *topic = lattice_room_preview_get_topic(preview);

		text = (topic != NULL) ? g_strdup_printf("You were invited to this room. %s\n%s", line, topic)
		                       : g_strdup_printf("You were invited to this room. %s", line);
		gtk_label_set_text(GTK_LABEL(w->label), text);
	}
	if (w->label != NULL)
		g_object_remove_weak_pointer(G_OBJECT(w->label), (gpointer *)&w->label);
	g_free(w->room_id);
	g_free(w);
}

/**
 * lattice_gtk_invite_bar_preview:
 * @chat: the conversation
 *
 * Fills the invitation bar with what the room is (its preview: members,
 * encryption, topic) before the user accepts.
 */
void
lattice_gtk_invite_bar_preview(
	LatticeGtkChat *chat
){
	InviteWait *w;
	GtkWidget *label;

	label = g_object_get_data(G_OBJECT(chat->invite_bar), "lattice-invite-label");
	if (label == NULL || chat->room_id == NULL ||
	    g_strcmp0(g_object_get_data(G_OBJECT(label), "lattice-room"), chat->room_id) == 0)
		return;
	g_object_set_data_full(G_OBJECT(label), "lattice-room", g_strdup(chat->room_id), g_free);
	gtk_label_set_text(GTK_LABEL(label), "You were invited to this room.");
	w = g_new0(InviteWait, 1);
	w->label = label;
	w->room_id = g_strdup(chat->room_id);
	g_object_add_weak_pointer(G_OBJECT(label), (gpointer *)&w->label);
	lattice_app_preview_room_async(chat->backend->app, chat->room_id, NULL, on_invite_preview, w);
}

/* ── tombstones ──────────────────────────────────────────────────────── */

#define TOMBSTONE_KEY "lattice-tombstone-banner"

static void
on_tombstone_clicked(
	AdwBanner *banner,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	const gchar *target;

	chat = user_data;
	target = g_object_get_data(G_OBJECT(banner), "lattice-target");
	if (target != NULL && !lattice_gtk_sidebar_select_room(chat->backend, target))
		lattice_gtk_toast(chat->backend, "That room is not in your room list");
}

/**
 * lattice_gtk_tombstone_banner_new:
 * @chat: the conversation
 *
 * Returns: (transfer floating): the banner above the timeline for
 *   upgraded rooms (lattice_gtk_tombstone_update() fills it)
 */
GtkWidget *
lattice_gtk_tombstone_banner_new(
	LatticeGtkChat *chat
){
	GtkWidget *banner;

	banner = adw_banner_new("");
	adw_banner_set_use_markup(ADW_BANNER(banner), FALSE);
	g_signal_connect(banner, "button-clicked", G_CALLBACK(on_tombstone_clicked), chat);
	g_object_set_data(G_OBJECT(chat->root), TOMBSTONE_KEY, banner);
	return banner;
}

/**
 * lattice_gtk_tombstone_update:
 * @chat: the conversation
 *
 * Shows "replaced" (with a link to the new room when matrix-glib vouches
 * for it) or "continues an older room" for the open room.
 */
void
lattice_gtk_tombstone_update(
	LatticeGtkChat *chat
){
	GtkWidget *banner;
	LatticeRoom *room;
	const gchar *successor;
	const gchar *predecessor;

	banner = g_object_get_data(G_OBJECT(chat->root), TOMBSTONE_KEY);
	if (banner == NULL)
		return;
	room = (chat->room_id != NULL) ? lattice_app_get_room(chat->backend->app, chat->room_id) : NULL;
	g_object_set_data(G_OBJECT(banner), "lattice-target", NULL);
	if (room != NULL && lattice_room_get_tombstoned(room))
	{
		successor = lattice_room_get_successor_id(room);
		adw_banner_set_title(ADW_BANNER(banner), successor != NULL
		                     ? "This room has been replaced and is no longer active"
		                     : "This room has been replaced; the new room is not known to this account");
		adw_banner_set_button_label(ADW_BANNER(banner), successor != NULL ? "Open the new room" : NULL);
		g_object_set_data_full(G_OBJECT(banner), "lattice-target", g_strdup(successor), g_free);
		adw_banner_set_revealed(ADW_BANNER(banner), TRUE);
		return;
	}
	predecessor = (room != NULL) ? lattice_room_get_predecessor_id(room) : NULL;
	if (predecessor != NULL)
	{
		adw_banner_set_title(ADW_BANNER(banner), "This room continues an older conversation");
		adw_banner_set_button_label(ADW_BANNER(banner), "Open the old room");
		g_object_set_data_full(G_OBJECT(banner), "lattice-target", g_strdup(predecessor), g_free);
		adw_banner_set_revealed(ADW_BANNER(banner), TRUE);
		return;
	}
	adw_banner_set_revealed(ADW_BANNER(banner), FALSE);
}

/* ── the moderation page of room settings ────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	LatticeRoom       *room;      /* ref */
	GtkWidget         *allow;
	GtkWidget         *deny;
	GtkWidget         *ip;
	GtkWidget         *spaces;
	GtkWidget         *knock;
	GtkWidget         *version;
} Moderation;

static void
moderation_free(
	gpointer data
){
	Moderation *m;

	m = data;
	g_object_unref(m->room);
	g_free(m);
}

static void
on_acl_apply(
	GtkButton *button,
	gpointer   user_data
){
	Moderation *m;
	g_auto(GStrv) allow = NULL;
	g_auto(GStrv) deny = NULL;
	g_autoptr(GError) error = NULL;

	(void)button;
	m = user_data;
	allow = lattice_server_acl_parse_list(gtk_editable_get_text(GTK_EDITABLE(m->allow)), &error);
	if (allow != NULL)
		deny = lattice_server_acl_parse_list(gtk_editable_get_text(GTK_EDITABLE(m->deny)), &error);
	if (allow == NULL || deny == NULL)
	{
		lattice_gtk_toast(m->self, error->message);
		return;
	}
	g_object_set_data(G_OBJECT(m->room), "lattice-done-toast", (gpointer)"Server access updated");
	lattice_room_set_server_acl_async(m->room, (const gchar * const *)allow, (const gchar * const *)deny,
	                                  adw_switch_row_get_active(ADW_SWITCH_ROW(m->ip)), NULL, on_room_action_done,
	                                  m->self);
}

static void
on_restricted_apply(
	GtkButton *button,
	gpointer   user_data
){
	Moderation *m;
	g_auto(GStrv) spaces = NULL;

	(void)button;
	m = user_data;
	spaces = g_regex_split_simple("[\\s,]+", gtk_editable_get_text(GTK_EDITABLE(m->spaces)), 0, 0);
	{
		/* drop the empty pieces split leaves at the ends */
		g_autoptr(GPtrArray) ids = g_ptr_array_new();
		guint i;

		for (i = 0; spaces[i] != NULL; i++)
			if (*spaces[i] != '\0')
				g_ptr_array_add(ids, spaces[i]);
		g_ptr_array_add(ids, NULL);
		g_object_set_data(G_OBJECT(m->room), "lattice-done-toast", (gpointer)"Members of those spaces may join");
		lattice_room_set_restricted_join_async(m->room, (const gchar * const *)ids->pdata,
		                                       adw_switch_row_get_active(ADW_SWITCH_ROW(m->knock)), NULL,
		                                       on_room_action_done, m->self);
	}
}

static void
on_upgraded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	room_id = lattice_room_upgrade_finish(LATTICE_ROOM(source), result, &error);
	if (room_id == NULL)
	{
		lattice_gtk_toast(user_data, error->message);
		return;
	}
	lattice_gtk_toast(user_data, "Upgraded; opening the new room");
	open_when_ready(user_data, room_id);
}

static void
on_upgrade_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Moderation *m;

	m = user_data;
	if (g_strcmp0(response, "upgrade") != 0)
		return;
	lattice_room_upgrade_async(m->room, g_object_get_data(G_OBJECT(dialog), "lattice-version"), NULL, on_upgraded,
	                           m->self);
}

static void
on_upgrade_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Moderation *m;
	AdwDialog *dialog;
	g_autofree gchar *version = NULL;

	m = user_data;
	version = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(m->version))));
	dialog = adw_alert_dialog_new("Upgrade this room?",
	                              "The server creates a new room and closes this one. Members have to join the "
	                              "new room themselves. This cannot be undone.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "upgrade", "Upgrade", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "upgrade", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-version", g_steal_pointer(&version), g_free);
	/* the page (and m) lives as long as the settings dialog the alert sits on */
	g_signal_connect(dialog, "response", G_CALLBACK(on_upgrade_response), m);
	adw_dialog_present(dialog, GTK_WIDGET(button));
}

static void
on_report_room_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Moderation *m;

	(void)button;
	m = user_data;
	lattice_gtk_report_show(m->self, lattice_room_get_room_id(m->room), NULL, NULL);
}

static GtkWidget *
apply_button(
	const gchar *label,
	GCallback    callback,
	gpointer     data
){
	GtkWidget *button;

	button = gtk_button_new_with_label(label);
	gtk_widget_set_halign(button, GTK_ALIGN_END);
	gtk_widget_set_margin_top(button, 8);
	gtk_widget_add_css_class(button, "pill");
	g_signal_connect(button, "clicked", callback, data);
	return button;
}

/**
 * lattice_gtk_moderation_page_new:
 * @self: the backend
 * @room: the room
 *
 * Returns: (transfer floating): the room settings page with the server
 *   ACL, joining from spaces, upgrading and reporting the room
 */
GtkWidget *
lattice_gtk_moderation_page_new(
	LatticeGtkBackend *self,
	LatticeRoom       *room
){
	Moderation *m;
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *row;
	g_auto(GStrv) allow = NULL;
	g_auto(GStrv) deny = NULL;
	g_auto(GStrv) rooms = NULL;
	g_autofree gchar *allow_text = NULL;
	g_autofree gchar *deny_text = NULL;
	g_autofree gchar *rooms_text = NULL;
	gboolean ip;
	const gchar *version;

	m = g_new0(Moderation, 1);
	m->self = self;
	m->room = g_object_ref(room);
	page = adw_preferences_page_new();
	adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page), "Moderation");
	adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page), "security-high-symbolic");
	g_object_set_data_full(G_OBJECT(page), "lattice-moderation", m, moderation_free);

	/* server access */
	lattice_room_get_server_acl(room, &allow, &deny, &ip);
	allow_text = g_strjoinv(", ", allow);
	deny_text = g_strjoinv(", ", deny);
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Server access");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Which homeservers may take part, as names or patterns (*.example.org). "
	                                      "Your own server can never be shut out.");
	m->allow = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->allow), "Allowed servers");
	gtk_editable_set_text(GTK_EDITABLE(m->allow), allow_text);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->allow);
	m->deny = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->deny), "Denied servers");
	gtk_editable_set_text(GTK_EDITABLE(m->deny), deny_text);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->deny);
	m->ip = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->ip), "Allow servers named by IP address");
	adw_switch_row_set_active(ADW_SWITCH_ROW(m->ip), ip);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->ip);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), apply_button("Apply", G_CALLBACK(on_acl_apply), m));
	gtk_widget_set_sensitive(group, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_SERVER_ACL));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* joining from spaces */
	rooms = lattice_room_get_allowed_rooms(room);
	rooms_text = g_strjoinv(", ", rooms);
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Joining from spaces");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Members of these spaces (room ids) may join without an invitation.");
	m->spaces = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->spaces), "Spaces");
	gtk_editable_set_text(GTK_EDITABLE(m->spaces), rooms_text);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->spaces);
	m->knock = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->knock), "Others may ask to join");
	adw_switch_row_set_active(ADW_SWITCH_ROW(m->knock),
	                          lattice_room_get_join_rule(room) == LATTICE_JOIN_RULE_KNOCK_RESTRICTED);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->knock);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          apply_button("Apply", G_CALLBACK(on_restricted_apply), m));
	gtk_widget_set_sensitive(group, lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* upgrade */
	version = lattice_room_get_room_version(room);
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Room version");
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Current version");
	/* the version is the room creator's string: text, never markup */
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), version != NULL ? version : "unknown");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	m->version = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(m->version), "Upgrade to version");
	gtk_editable_set_text(GTK_EDITABLE(m->version), "11");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), m->version);
	row = apply_button("Upgrade\xe2\x80\xa6", G_CALLBACK(on_upgrade_clicked), m);
	gtk_widget_add_css_class(row, "destructive-action");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	gtk_widget_set_sensitive(group, lattice_room_can(room, LATTICE_ROOM_PERMISSION_UPGRADE));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* report */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Report");
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Report this room to your server's administrators");
	{
		GtkWidget *button = gtk_button_new_with_label("Report\xe2\x80\xa6");

		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		g_signal_connect(button, "clicked", G_CALLBACK(on_report_room_clicked), m);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	}
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	return page;
}
