/* lattice-lrg-room.c - a room's pages: about it, its people, settings, moderation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One form with four sections, and one for a single member.  Their rows are
 * lattice-lrg-room-model.c's; this file does what a row asks for and says how
 * it went.  Every change is the library's call, checked there (and by the
 * server) once more: a row that is not greyed out is an offer, not a right.
 *
 * What cannot be taken back, or shuts somebody out, is asked about first:
 * encryption, server access, upgrading, removing, banning, reporting,
 * leaving.  A room's own changes come back through its signals, so the page
 * shows what is, never what was wished for.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	LatticeLrgForm              *form;           /* the owner; not counted */
	LatticeRoom                 *room;
	LatticeRoomSidebar          *info;
	LatticeNotificationSettings *notifications;  /* or NULL */
	gulong                       room_id;
	gulong                       members_id;
	gulong                       info_id;
	LatticeDashboard            *dashboard;
	gulong                       widgets_id;
	gulong                       notifications_id;
	guint                        soon;
	LatticeLrgRoomDraft          draft;
	gboolean                     acl_typed;      /* and something was typed since, about servers */
	gboolean                     spaces_typed;   /* or about spaces */
} RoomPage;

typedef struct
{
	LatticeLrgForm *form;    /* not counted */
	LatticeRoom    *room;
	gchar          *user_id;
	gchar          *reason;
	gulong          members_id;
} MemberPage;

/* What is asked about, and then done. */
typedef struct
{
	LatticeLrgForm *form;    /* counted */
	gchar          *what;
} Question;

static void
question_free(
	gpointer data
){
	Question *q = data;

	lattice_lrg_form_unref(q->form);
	g_free(q->what);
	g_free(q);
}

static void
ask_first(
	LatticeLrgForm   *form,
	const gchar      *what,
	const gchar      *title,
	const gchar      *text,
	const gchar      *yes,
	LatticeLrgAnswer  answer
){
	Question *q = g_new0(Question, 1);

	q->form = lattice_lrg_form_ref(form);
	q->what = g_strdup(what);
	lattice_lrg_ask_full(form, title, text, yes, answer, q, question_free);
}

/* A change of the room is through, or not. */
static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_lrg_form_say(form, "Done");
	else
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_account_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_moderation_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_lrg_form_say(form, "Done");
	else
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

/* ── one member ───────────────────────────────────────────────────────── */

static void
member_free(
	gpointer data
){
	MemberPage *p = data;

	g_clear_signal_handler(&p->members_id, lattice_room_get_members(p->room));
	g_object_unref(p->room);
	g_free(p->user_id);
	g_free(p->reason);
	g_free(p);
}

/* The member as the room has them now; they may have gone. */
static LatticeMember *
find_member(
	MemberPage *p
){
	GListModel *members = lattice_room_get_members(p->room);
	guint i;

	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(member), p->user_id) == 0)
			return g_steal_pointer(&member);
	}
	return NULL;
}

static void
member_fill(
	LatticeLrgForm *form
){
	MemberPage *p = form->data;
	g_autoptr(LatticeMember) member = find_member(p);
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);
	g_auto(GStrv) ignored = account != NULL ? lattice_account_get_ignored_users(account) : NULL;

	if (member == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "They are not in this room any more.", NULL);
		return;
	}
	lattice_lrg_member_rows(form->rows, p->room, member, lattice_app_get_own_user_id(form->self->app),
	                        ignored != NULL && g_strv_contains((const gchar * const *)ignored, p->user_id), p->reason);
}

static void
on_members_of_member(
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
	lattice_lrg_form_update(user_data);
}

static void on_member_answer(LatticeLrgBackend *self, gboolean yes, gpointer user_data);

static void
member_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	MemberPage *p = form->data;
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);

	if (strcmp(id, "reason") == 0)
	{
		g_free(p->reason);
		p->reason = g_strdup(value);
	}
	else if (strcmp(id, "role") == 0)
	{
		gint64 level;

		if (!g_ascii_string_to_signed(value, 10, G_MININT32, G_MAXINT32, &level, NULL))
			;
		else if (level >= 100)
			ask_first(form, "admin", "Make them an admin?",
			          "An admin can do everything here that you can, and you cannot take it back from them.", "Make them an admin",
			          on_member_answer);
		else
			lattice_room_set_power_level_async(p->room, p->user_id, level, NULL, on_done, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "ignore") == 0)
	{
		if (account == NULL)
			lattice_lrg_form_say(form, "The offline demo cannot ignore anyone");
		else
			lattice_account_ignore_user_async(account, p->user_id, strcmp(value, "true") == 0, NULL, on_account_done,
			                                  lattice_lrg_form_ref(form));
	}
	lattice_lrg_form_update(form);
}

static void
on_member_answer(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Question *q = user_data;
	MemberPage *p = q->form->data;
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	const gchar *reason = p->reason != NULL && *p->reason != '\0' ? p->reason : NULL;

	if (yes && strcmp(q->what, "admin") == 0)
		lattice_room_set_power_level_async(p->room, p->user_id, 100, NULL, on_done, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "kick") == 0)
		lattice_room_kick_async(p->room, p->user_id, reason, NULL, on_done, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "ban") == 0)
		lattice_room_ban_async(p->room, p->user_id, reason, NULL, on_done, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "report") == 0)
	{
		if (account == NULL)
			lattice_lrg_form_say(q->form, "The offline demo cannot report");
		else
			lattice_account_report_user_async(account, p->user_id, reason, NULL, on_account_done, lattice_lrg_form_ref(q->form));
	}
	question_free(q);
}

static void
member_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	MemberPage *p = form->data;

	if (strcmp(id, "who") == 0)
	{
		g_signal_emit_by_name(form->self->commands, "copy-text", p->user_id);
		lattice_lrg_form_say(form, "Their id was copied");
	}
	else if (strcmp(id, "sessions") == 0)
	{
		if (g_strcmp0(p->user_id, lattice_app_get_own_user_id(form->self->app)) == 0)
			lattice_lrg_open_security(form->self);
		else
			lattice_lrg_open_devices_of(form->self, lattice_room_get_room_id(p->room), p->user_id);
	}
	else if (strcmp(id, "kick") == 0)
		ask_first(form, id, "Remove them from the room?", p->user_id, "Remove", on_member_answer);
	else if (strcmp(id, "ban") == 0)
		ask_first(form, id, "Ban them from the room?", p->user_id, "Ban", on_member_answer);
	else if (strcmp(id, "report") == 0)
		ask_first(form, id, "Report them?", p->user_id, "Report", on_member_answer);
	else if (strcmp(id, "unban") == 0)
		lattice_room_unban_async(p->room, p->user_id, NULL, on_done, lattice_lrg_form_ref(form));
}

static const LatticeLrgFormFuncs member_funcs = {
	.name = "member", .fill = member_fill, .set = member_set, .act = member_act
};

static void
open_member(
	LatticeLrgBackend *self,
	LatticeRoom       *room,
	const gchar       *user_id
){
	MemberPage *p = g_new0(MemberPage, 1);
	LatticeLrgForm *form;

	p->room = g_object_ref(room);
	p->user_id = g_strdup(user_id);
	form = lattice_lrg_open_form(self, &member_funcs, user_id, p, member_free);
	if (form != NULL)
	{
		form->small = TRUE;
		p->members_id = g_signal_connect(lattice_room_get_members(room), "items-changed", G_CALLBACK(on_members_of_member),
		                                 form);
		lattice_lrg_form_update(form);
	}
}

/* ── the room ─────────────────────────────────────────────────────────── */

static void
draft_clear(
	LatticeLrgRoomDraft *draft
){
	g_free(draft->allow);
	g_free(draft->deny);
	g_free(draft->spaces);
	g_free(draft->version);
	g_free(draft->reason);
	memset(draft, 0, sizeof(*draft));
}

/*
 * The page's draft starts from what the room has, and follows it until
 * something is typed; servers and spaces are applied, and so kept, apart.
 */
static void
draft_follow(
	RoomPage *p
){
	LatticeLrgRoomDraft *d = &p->draft;

	if (!p->acl_typed)
	{
		g_auto(GStrv) allow = NULL;
		g_auto(GStrv) deny = NULL;

		(void)lattice_room_get_server_acl(p->room, &allow, &deny, &d->ip);
		g_free(d->allow);
		g_free(d->deny);
		d->allow = allow != NULL ? g_strjoinv(", ", allow) : g_strdup("");
		d->deny = deny != NULL ? g_strjoinv(", ", deny) : g_strdup("");
	}
	if (!p->spaces_typed)
	{
		g_auto(GStrv) spaces = lattice_room_get_allowed_rooms(p->room);

		g_free(d->spaces);
		d->spaces = spaces != NULL ? g_strjoinv(", ", spaces) : g_strdup("");
		d->knock = lattice_room_get_join_rule(p->room) == LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
	}
	if (d->version == NULL)
		d->version = g_strdup("");
	if (d->reason == NULL)
		d->reason = g_strdup("");
}

static void
room_page_free(
	gpointer data
){
	RoomPage *p = data;

	g_clear_handle_id(&p->soon, g_source_remove);
	g_clear_signal_handler(&p->members_id, lattice_room_get_members(p->room));
	g_clear_signal_handler(&p->room_id, p->room);
	g_clear_signal_handler(&p->info_id, p->info);
	if (p->dashboard != NULL)
		g_clear_signal_handler(&p->widgets_id, p->dashboard);
	g_clear_object(&p->dashboard);
	if (p->notifications != NULL)
		g_clear_signal_handler(&p->notifications_id, p->notifications);
	g_clear_object(&p->notifications);
	g_object_unref(p->info);
	g_object_unref(p->room);
	draft_clear(&p->draft);
	g_free(p);
}

static gboolean
on_soon(
	gpointer user_data
){
	RoomPage *p = user_data;

	p->soon = 0;
	lattice_lrg_form_update(p->form);
	return G_SOURCE_REMOVE;
}

/* A sync can bring many changes at once: the rows are made anew once. */
static void
soon(
	RoomPage *p
){
	if (p->soon == 0)
		p->soon = g_idle_add(on_soon, p);
}

static void
on_changed(
	gpointer source,
	gpointer user_data
){
	(void)source;
	soon(user_data);
}

static void
on_widgets_changed(
	LatticeDashboard *dashboard,
	const gchar      *room_id,
	gpointer          user_data
){
	(void)dashboard;
	(void)room_id;
	soon(user_data);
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
	soon(user_data);
}

static void
about_rows(
	LatticeLrgForm *form
){
	RoomPage *p = form->data;
	GListModel *entries = lattice_room_sidebar_get_entries(p->info);
	const gchar *topic = lattice_room_sidebar_get_topic(p->info);
	const gchar *facts[3];
	LatticeLrgFormRow *row;
	guint i;

	facts[0] = lattice_room_sidebar_get_encryption_label(p->info);
	facts[1] = lattice_room_sidebar_get_history_label(p->info);
	facts[2] = lattice_room_sidebar_get_join_label(p->info);
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, "about", "who", lattice_room_sidebar_get_name(p->info),
	                           lattice_room_sidebar_get_alias(p->info) != NULL ? lattice_room_sidebar_get_alias(p->info)
	                                                                           : lattice_room_sidebar_get_room_id(p->info));
	row->value = g_strdup("");
	row->mxc = g_strdup(lattice_room_sidebar_get_avatar_mxc(p->info) != NULL ? lattice_room_sidebar_get_avatar_mxc(p->info) : "");
	if (topic != NULL && *topic != '\0')
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "about", NULL, topic, NULL);
	for (i = 0; i < G_N_ELEMENTS(facts); i++)
		if (facts[i] != NULL && *facts[i] != '\0')
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "about", NULL, facts[i], NULL);
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SWITCH, "about", "favourite", "Favourite", NULL);
	row->value = g_strdup(lattice_room_sidebar_get_favourite(p->info) ? "true" : "false");
	for (i = 0; entries != NULL && i < g_list_model_get_n_items(entries); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);
		g_autofree gchar *id = g_strdup_printf("entry:%d", (gint)lattice_room_sidebar_entry_get_kind(entry));
		gint count = lattice_room_sidebar_entry_get_count(entry);

		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, "about", id, lattice_room_sidebar_entry_get_label(entry),
		                           NULL);
		row->value = count >= 0 ? g_strdup_printf("%d", count) : g_strdup("");
		row->enabled = lattice_room_sidebar_entry_get_sensitive(entry);
		row->danger = lattice_room_sidebar_entry_get_destructive(entry);
	}
}

/* The widgets the user put into this room's sidebar, or into every room's. */
static void
widget_rows(
	LatticeLrgForm *form
){
	RoomPage *p = form->data;
	GListModel *widgets = lattice_room_sidebar_get_widgets(p->info);
	LatticeDashboard *dashboard = lattice_app_get_dashboard(form->self->app);
	guint i;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "widgets", "widget-add", "Add a widget",
	                           "Only you see them; they follow you to your other devices.", "Add\xe2\x80\xa6");
	for (i = 0; widgets != NULL && i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);
		g_autofree gchar *id = g_strconcat("widget:", lattice_widget_instance_get_id(widget), NULL);
		g_autofree gchar *set = g_strconcat("widget-set:", lattice_widget_instance_get_id(widget), NULL);

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "widgets", NULL, lattice_widget_instance_get_title(widget),
		                           lattice_dashboard_is_every_room_widget(dashboard, widget) ? "In every room." : NULL);
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, "widgets", id, "Show it", NULL, NULL);
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, "widgets", set, "Settings, or take it away", NULL, NULL);
	}
}

static void
room_fill(
	LatticeLrgForm *form
){
	RoomPage *p = form->data;

	/* the first time the rows are made before the page has what it needs */
	if (p->form == NULL)
		return;
	if (lattice_room_get_ready(p->room))
		draft_follow(p);
	lattice_lrg_form_section(form, "about", "About");
	lattice_lrg_form_section(form, "people", "People");
	lattice_lrg_form_section(form, "settings", "Settings");
	lattice_lrg_form_section(form, "moderation", "Moderation");
	lattice_lrg_form_section(form, "widgets", "Widgets");
	about_rows(form);
	lattice_lrg_room_people_rows(form->rows, p->room);
	lattice_lrg_room_settings_rows(form->rows, p->room, p->notifications);
	lattice_lrg_room_moderation_rows(form->rows, p->room, &p->draft);
	widget_rows(form);
}

static void
on_notify_level(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else
		lattice_lrg_form_say(form, "Done");
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

/* The new room; it opens once the room list has it. */
static void
on_upgraded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	LatticeLrgBackend *self = form->self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = lattice_room_upgrade_finish(LATTICE_ROOM(source), result, &error);

	if (room_id == NULL)
		lattice_lrg_form_say(form, error->message);
	else if (self->app != NULL && !form->closed)
	{
		lattice_lrg_set_status(self, "Upgraded; opening the new room");
		if (lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
			lattice_lrg_open_room(self, room_id);
		else
		{
			lattice_lrg_wait_for_room(self, room_id, NULL);
			lattice_lrg_close_forms(self);
		}
	}
	lattice_lrg_form_unref(form);
}

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else if (!form->closed)
		lattice_lrg_close_forms(form->self);
	lattice_lrg_form_unref(form);
}

/* The pieces between commas and blanks. */
static GStrv
split_ids(
	const gchar *text
){
	g_auto(GStrv) pieces = g_strsplit_set(text != NULL ? text : "", ", \t\r\n", -1);
	g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
	guint i;

	for (i = 0; pieces[i] != NULL; i++)
		if (*pieces[i] != '\0')
			g_strv_builder_add(ids, pieces[i]);
	return g_strv_builder_end(ids);
}

/* Applied: the page follows the room again.  Refused: what was typed stays. */
static void
on_draft_done(
	LatticeRoom    *room,
	GAsyncResult   *result,
	LatticeLrgForm *form,
	gboolean       *typed
){
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(room, result, &error))
	{
		*typed = FALSE;
		lattice_lrg_form_say(form, "Done");
	}
	else
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_acl_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;

	on_draft_done(LATTICE_ROOM(source), result, form, &((RoomPage *)form->data)->acl_typed);
}

static void
on_spaces_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;

	on_draft_done(LATTICE_ROOM(source), result, form, &((RoomPage *)form->data)->spaces_typed);
}

static void
apply_acl(
	LatticeLrgForm *form
){
	RoomPage *p = form->data;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) allow = lattice_server_acl_parse_list(p->draft.allow, &error);
	g_auto(GStrv) deny = allow != NULL ? lattice_server_acl_parse_list(p->draft.deny, &error) : NULL;

	if (deny == NULL)
	{
		lattice_lrg_form_say(form, error->message);
		return;
	}
	lattice_room_set_server_acl_async(p->room, (const gchar * const *)allow, (const gchar * const *)deny, p->draft.ip, NULL,
	                                  on_acl_done, lattice_lrg_form_ref(form));
}

static void
on_room_answer(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Question *q = user_data;
	RoomPage *p = q->form->data;

	(void)self;
	if (yes && strcmp(q->what, "public") == 0)
		lattice_room_set_join_rule_async(p->room, LATTICE_JOIN_RULE_PUBLIC, NULL, on_done, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "encryption") == 0)
		lattice_room_enable_encryption_async(p->room, NULL, on_done, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "acl") == 0)
		apply_acl(q->form);
	else if (yes && strcmp(q->what, "upgrade") == 0)
		lattice_room_upgrade_async(p->room, p->draft.version, NULL, on_upgraded, lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "report") == 0)
		lattice_room_report_async(p->room, *p->draft.reason != '\0' ? p->draft.reason : NULL, NULL, on_done,
		                          lattice_lrg_form_ref(q->form));
	else if (yes && strcmp(q->what, "leave") == 0)
		lattice_room_leave_async(p->room, NULL, on_left, lattice_lrg_form_ref(q->form));
	question_free(q);
}

static void
draft_set(
	gchar      **field,
	const gchar *value,
	gboolean    *typed
){
	g_free(*field);
	*field = g_strstrip(g_strdup(value));
	*typed = TRUE;
}

static void
room_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	RoomPage *p = form->data;
	gboolean on = strcmp(value, "true") == 0;
	LatticeJoinRule rule;
	LatticeHistoryVisibility history;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "favourite") == 0)
	{
		if (!lattice_room_sidebar_set_favourite(p->info, on, &error))
			lattice_lrg_form_say(form, error->message);
	}
	else if (strcmp(id, "invite") == 0)
	{
		g_autofree gchar *user_id = g_strstrip(g_strdup(value));

		if (*user_id != '\0')
			lattice_room_invite_async(p->room, user_id, NULL, on_done, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "reason") == 0)
	{
		g_free(p->draft.reason);
		p->draft.reason = g_strdup(value);
	}
	else if (strcmp(id, "version") == 0)
	{
		g_free(p->draft.version);
		p->draft.version = g_strstrip(g_strdup(value));
	}
	else if (strcmp(id, "acl-allow") == 0)
		draft_set(&p->draft.allow, value, &p->acl_typed);
	else if (strcmp(id, "acl-deny") == 0)
		draft_set(&p->draft.deny, value, &p->acl_typed);
	else if (strcmp(id, "spaces") == 0)
		draft_set(&p->draft.spaces, value, &p->spaces_typed);
	else if (strcmp(id, "acl-ip") == 0)
	{
		p->draft.ip = on;
		p->acl_typed = TRUE;
	}
	else if (strcmp(id, "spaces-knock") == 0)
	{
		p->draft.knock = on;
		p->spaces_typed = TRUE;
	}
	else if (!lattice_room_get_ready(p->room))
		lattice_lrg_form_say(form, "This room's settings have not come yet");
	else if (strcmp(id, "name") == 0)
		lattice_room_set_name_async(p->room, value, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "topic") == 0)
		lattice_room_set_topic_async(p->room, value, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "avatar") == 0)
	{
		g_autofree gchar *path = lattice_path_expand(value);

		if (path != NULL && *path != '\0')
			lattice_room_set_avatar_async(p->room, path, NULL, on_done, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "notify") == 0 && p->notifications != NULL)
		lattice_notification_settings_set_room_level_async(p->notifications, lattice_room_get_room_id(p->room),
		                                                   (LatticeRoomNotificationLevel)CLAMP(atoi(value), 0,
		                                                   LATTICE_ROOM_NOTIFICATION_MUTE), NULL, on_notify_level,
		                                                   lattice_lrg_form_ref(form));
	else if (strcmp(id, "encryption") == 0 && on)
		ask_first(form, "encryption", "Turn on end-to-end encryption?",
		          "This cannot be undone: once a room is encrypted it stays encrypted. Bridges and bots that cannot read encrypted "
		          "messages will stop working, and people who join later cannot read what was said before.", "Turn on",
		          on_room_answer);
	else if (strcmp(id, "join") == 0 && strcmp(value, "public") == 0 &&
	         lattice_room_get_join_rule(p->room) != LATTICE_JOIN_RULE_PUBLIC)
		ask_first(form, "public", "Let anyone join?", "Everybody who knows its address can come in without being asked.",
		          "Let anyone join", on_room_answer);
	else if (strcmp(id, "join") == 0 && lattice_lrg_join_rule_from_id(value, &rule))
		lattice_room_set_join_rule_async(p->room, rule, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "history") == 0 && lattice_lrg_history_from_id(value, &history))
		lattice_room_set_history_visibility_async(p->room, history, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "guests") == 0)
		lattice_room_set_guest_access_async(p->room, on, NULL, on_done, lattice_lrg_form_ref(form));
	lattice_lrg_form_update(form);
}

/* Shows a section, with one of its rows chosen. */
static void
show_section(
	LatticeLrgForm *form,
	const gchar    *section,
	const gchar    *row
){
	g_free(form->section);
	form->section = g_strdup(section);
	g_free(form->selected);
	form->selected = g_strdup(row);
	form->chosen = row != NULL;
	form->scroll = 0.0f;
	form->reveal = row != NULL;
	lattice_lrg_form_update(form);
}

static void
run_entry(
	LatticeLrgForm             *form,
	LatticeRoomSidebarEntryKind kind
){
	LatticeLrgBackend *self = form->self;
	RoomPage *p = form->data;
	const gchar *command = NULL;

	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
		show_section(form, "people", "invite");
		return;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
		show_section(form, "people", NULL);
		return;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		show_section(form, "settings", NULL);
		return;
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
	{
		g_autofree gchar *link = lattice_room_sidebar_get_permalink(p->info);

		if (link != NULL)
			g_signal_emit_by_name(self->commands, "copy-text", link);
		lattice_lrg_form_say(form, link != NULL ? "The room's link was copied" : "This room has no link");
		return;
	}
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
		ask_first(form, "leave", "Leave this room?", "You will need an invitation to come back to a private room.", "Leave",
		          on_room_answer);
		return;
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		command = "threads";
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		command = "pinned-messages";
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		lattice_lrg_open_room_list(self, lattice_room_get_room_id(p->room), kind);
		return;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		command = "search-room";
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		lattice_lrg_open_export(self, lattice_room_get_room_id(p->room), NULL);
		return;
	default:
		break;
	}
	/* these are about the room that is open */
	if (command != NULL && g_strcmp0(self->pane->room_id, lattice_room_get_room_id(p->room)) != 0)
	{
		g_autofree gchar *id = g_strdup(lattice_room_get_room_id(p->room));

		lattice_lrg_open_room(self, id);
		(void)lattice_commands_run(self->commands, command);
		return;
	}
	if (command == NULL)
	{
		lattice_lrg_form_say(form, "Not in this window yet; the GTK one has it");
		return;
	}
	/* @form may be gone with this */
	lattice_lrg_close_forms(self);
	(void)lattice_commands_run(self->commands, command);
}

static void
room_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	RoomPage *p = form->data;

	if (strcmp(id, "widget-add") == 0)
		lattice_lrg_open_widget_add(form->self, lattice_room_get_room_id(p->room));
	else if (g_str_has_prefix(id, "widget"))
	{
		gboolean set = g_str_has_prefix(id, "widget-set:");
		GListModel *widgets = lattice_room_sidebar_get_widgets(p->info);
		guint i;

		for (i = 0; widgets != NULL && i < g_list_model_get_n_items(widgets); i++)
		{
			g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);

			if (strcmp(lattice_widget_instance_get_id(widget), strchr(id, ':') + 1) != 0)
				continue;
			if (set)
				lattice_lrg_open_widget_settings(form->self, widget, lattice_room_get_room_id(p->room));
			else
				lattice_lrg_open_widget(form->self, widget);
			break;
		}
	}
	else if (strcmp(id, "who") == 0)
		run_entry(form, LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK);
	else if (g_str_has_prefix(id, "member:"))
		open_member(form->self, p->room, id + 7);
	else if (g_str_has_prefix(id, "entry:"))
		run_entry(form, (LatticeRoomSidebarEntryKind)atoi(id + 6));
	else if (strcmp(id, "acl-apply") == 0)
	{
		g_autofree gchar *text = g_strdup_printf("Allowed: %s\nDenied: %s", *p->draft.allow != '\0' ? p->draft.allow : "nobody",
		                                         *p->draft.deny != '\0' ? p->draft.deny : "nobody");

		ask_first(form, "acl", "Change which servers may take part?", text, "Change", on_room_answer);
	}
	else if (strcmp(id, "spaces-apply") == 0)
	{
		g_auto(GStrv) spaces = split_ids(p->draft.spaces);

		lattice_room_set_restricted_join_async(p->room, (const gchar * const *)spaces, p->draft.knock, NULL, on_spaces_done,
		                                       lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "upgrade") == 0)
	{
		if (p->draft.version == NULL || *p->draft.version == '\0')
			lattice_lrg_form_say(form, "Type the version to upgrade to first");
		else
			ask_first(form, id, "Upgrade this room?", "The server creates a new room and closes this one. Members have to join the "
			          "new room themselves. This cannot be undone.", "Upgrade", on_room_answer);
	}
	else if (strcmp(id, "report") == 0)
		ask_first(form, id, "Report this room?", "Your homeserver's administrators receive the report and your reason. Room "
		          "moderators are not told.", "Report", on_room_answer);
}

static const LatticeLrgFormFuncs room_funcs = {
	.name = "room", .fill = room_fill, .set = room_set, .act = room_act
};

/*
 * lattice_lrg_open_room_page:
 * @room_id: the room, or NULL for the open one
 * @section: "about", "people", "settings", "moderation", "widgets", or "invite"
 *   for the place in "people" where somebody is invited
 *
 * The pages of a room.
 */
void
lattice_lrg_open_room_page(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *section
){
	const gchar *id = room_id != NULL ? room_id : self->pane->room_id;
	LatticeRoom *room = id != NULL ? lattice_app_get_room(self->app, id) : NULL;
	LatticeNotificationSettings *notifications = lattice_app_get_notification_settings(self->app);
	LatticeLrgForm *form;
	RoomPage *p;

	if (room == NULL)
	{
		lattice_lrg_set_status(self, id == NULL ? "Open a room first" : "No details for this room");
		return;
	}
	p = g_new0(RoomPage, 1);
	p->room = g_object_ref(room);
	p->info = lattice_room_sidebar_new(self->app, id);
	if (notifications != NULL)
		p->notifications = g_object_ref(notifications);
	draft_follow(p);
	form = lattice_lrg_open_form(self, &room_funcs, lattice_room_get_display_name(room), p, room_page_free);
	if (form == NULL)
		return;
	p->form = form;
	p->room_id = g_signal_connect(room, "changed", G_CALLBACK(on_changed), p);
	p->members_id = g_signal_connect(lattice_room_get_members(room), "items-changed", G_CALLBACK(on_members_changed), p);
	p->info_id = g_signal_connect(p->info, "changed", G_CALLBACK(on_changed), p);
	p->widgets_id = g_signal_connect(lattice_app_get_dashboard(self->app), "room-widgets-changed", G_CALLBACK(on_widgets_changed), p);
	p->dashboard = g_object_ref(lattice_app_get_dashboard(self->app));
	if (p->notifications != NULL)
		p->notifications_id = g_signal_connect(p->notifications, "changed", G_CALLBACK(on_changed), p);
	if (strcmp(section, "invite") == 0)
		show_section(form, "people", "invite");
	else
		show_section(form, section, NULL);
}

/* The files, polls or extensions of a room, on a page of their own. */
void
lattice_lrg_open_room_list(
	LatticeLrgBackend           *self,
	const gchar                 *room_id,
	LatticeRoomSidebarEntryKind  kind
){
	g_autoptr(LatticeRoomSidebar) info = lattice_room_sidebar_new(self->app, room_id);
	g_autoptr(LatticeWidgetInstance) widget = lattice_room_sidebar_create_page_widget(info, kind);

	if (widget != NULL)
		lattice_lrg_open_widget(self, widget);
	else
		lattice_lrg_set_status(self, "There is no such list of this room");
}
