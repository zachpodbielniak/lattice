/* lattice-lrg-room-model.c - what the pages of a room offer, without drawing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The rows of a room's settings and of one member.  What the user may change
 * is lattice_room_can()'s answer, for every row: a row that may not be
 * changed shows its value and takes nothing.  Until the room's details have
 * come (lattice_room_get_ready(): a client of the daemon waits for them)
 * there is nothing to change at all, or blanks would be saved over them.
 *
 * Names, topics, ids, versions and server names are other people's words;
 * they are only ever a row's plain text.
 */

#include "lattice-lrg-models.h"

#include <string.h>

/* What a room's "who may join" can be set to in one step. */
static const struct { const gchar *id; const gchar *label; LatticeJoinRule rule; } join_rules[] = {
	{ "public", "Anyone", LATTICE_JOIN_RULE_PUBLIC },
	{ "invite", "Invited people only", LATTICE_JOIN_RULE_INVITE },
	{ "knock", "Anyone can ask to join", LATTICE_JOIN_RULE_KNOCK }
};

/* In the order of LatticeHistoryVisibility. */
static const struct { const gchar *id; const gchar *label; LatticeHistoryVisibility value; } histories[] = {
	{ "shared", "Members, since this setting", LATTICE_HISTORY_VISIBILITY_SHARED },
	{ "invited", "Members, since they were invited", LATTICE_HISTORY_VISIBILITY_INVITED },
	{ "joined", "Members, since they joined", LATTICE_HISTORY_VISIBILITY_JOINED },
	{ "world", "Anyone", LATTICE_HISTORY_VISIBILITY_WORLD_READABLE }
};

/* The rule behind a choice's id; FALSE when it is none that can be set so. */
gboolean
lattice_lrg_join_rule_from_id(
	const gchar     *id,
	LatticeJoinRule *rule
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(join_rules); i++)
		if (g_strcmp0(join_rules[i].id, id) == 0)
		{
			*rule = join_rules[i].rule;
			return TRUE;
		}
	return FALSE;
}

gboolean
lattice_lrg_history_from_id(
	const gchar              *id,
	LatticeHistoryVisibility *value
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(histories); i++)
		if (g_strcmp0(histories[i].id, id) == 0)
		{
			*value = histories[i].value;
			return TRUE;
		}
	return FALSE;
}

/* A role's name; NULL for somebody who is a plain member. */
const gchar *
lattice_lrg_role_label(
	gint64 level
){
	if (level >= 100)
		return "Admin";
	if (level >= 50)
		return "Moderator";
	return NULL;
}

static void
join_row(
	GPtrArray   *rows,
	LatticeRoom *room
){
	LatticeJoinRule rule = lattice_room_get_join_rule(room);
	g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
	g_autoptr(GStrvBuilder) labels = g_strv_builder_new();
	const gchar *now = NULL;
	LatticeLrgFormRow *row;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(join_rules); i++)
	{
		g_strv_builder_add(ids, join_rules[i].id);
		g_strv_builder_add(labels, join_rules[i].label);
		if (join_rules[i].rule == rule)
			now = join_rules[i].id;
	}
	/* what this row cannot set is still said, never shown as something else */
	if (now == NULL)
	{
		now = "as-is";
		g_strv_builder_add(ids, now);
		g_strv_builder_add(labels, rule == LATTICE_JOIN_RULE_RESTRICTED ? "Members of chosen spaces"
		                   : rule == LATTICE_JOIN_RULE_KNOCK_RESTRICTED ? "Members of chosen spaces; others may ask"
		                   : rule == LATTICE_JOIN_RULE_PRIVATE ? "Nobody (private)" : "Not known");
	}
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_CHOICE, "settings", "join", "Who can join",
	          "Members of chosen spaces: see Moderation.", now);
	row->choices = g_strv_builder_end(ids);
	row->labels = g_strv_builder_end(labels);
	row->picks = TRUE;
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE);
}

/*
 * lattice_lrg_room_settings_rows:
 *
 * The room's own settings: name, topic, picture, who may join and read.
 * @notifications may be NULL (signed out, the demo).
 */
void
lattice_lrg_room_settings_rows(
	GPtrArray                   *rows,
	LatticeRoom                 *room,
	LatticeNotificationSettings *notifications
){
	LatticeLrgFormRow *row;
	guint i;

	if (!lattice_room_get_ready(room))
	{
		(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_TEXT, "settings", NULL,
		                           "Waiting for this room's settings\xe2\x80\xa6", NULL);
		return;
	}
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "settings", NULL, "Details", NULL);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "settings", "name", "Name", NULL, lattice_room_get_name(room));
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_NAME);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "settings", "topic", "Topic", NULL, lattice_room_get_topic(room));
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_TOPIC);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "settings", "avatar", "Picture", "The path of an image on this computer.", NULL);
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_AVATAR);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ITEM, "settings", "choose:avatar", "Choose a picture\xe2\x80\xa6", NULL, NULL);
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_AVATAR);

	if (notifications != NULL)
	{
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) labels = g_strv_builder_new();
		g_autofree gchar *now = g_strdup_printf("%d", (gint)lattice_notification_settings_get_room_level(notifications,
		                                        lattice_room_get_room_id(room)));

		for (i = 0; i <= LATTICE_ROOM_NOTIFICATION_MUTE; i++)
		{
			g_autofree gchar *id = g_strdup_printf("%u", i);

			g_strv_builder_add(ids, id);
			g_strv_builder_add(labels, lattice_room_notification_level_get_label((LatticeRoomNotificationLevel)i));
		}
		(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "settings", NULL, "Notifications", NULL);
		row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_CHOICE, "settings", "notify", "Notify me about",
		          "Mentions and keywords still notify unless the room is muted.", now);
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(labels);
	}

	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "settings", NULL, "Privacy", NULL);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_SWITCH, "settings", "encryption", "End-to-end encryption",
	          lattice_room_get_encrypted(room) ? "On, and it cannot be turned off." : "Cannot be turned off once it is on.",
	          lattice_room_get_encrypted(room) ? "true" : "false");
	row->enabled = !lattice_room_get_encrypted(room) && lattice_room_can(room, LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION);
	join_row(rows, room);
	{
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) labels = g_strv_builder_new();
		const gchar *now = histories[0].id;

		for (i = 0; i < G_N_ELEMENTS(histories); i++)
		{
			g_strv_builder_add(ids, histories[i].id);
			g_strv_builder_add(labels, histories[i].label);
			if (histories[i].value == lattice_room_get_history_visibility(room))
				now = histories[i].id;
		}
		row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_CHOICE, "settings", "history", "Who can read the history", NULL, now);
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(labels);
		row->picks = TRUE;
		row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY);
	}
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_SWITCH, "settings", "guests", "Allow guests", NULL,
	          lattice_room_get_guest_access(room) ? "true" : "false");
	row->enabled = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_GUEST_ACCESS);
}

/*
 * lattice_lrg_room_people_rows:
 *
 * An invitation, then the members, at most LATTICE_LRG_MEMBERS_MAX of them.
 */
void
lattice_lrg_room_people_rows(
	GPtrArray   *rows,
	LatticeRoom *room
){
	GListModel *members = lattice_room_get_members(room);
	guint n = members != NULL ? g_list_model_get_n_items(members) : 0;
	g_autofree gchar *count = n > LATTICE_LRG_MEMBERS_MAX
	                          ? g_strdup_printf("%u members, of whom the first %d are here", n, LATTICE_LRG_MEMBERS_MAX)
	                          : g_strdup_printf("%u member%s", n, n == 1 ? "" : "s");
	LatticeLrgFormRow *row;
	guint i;

	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "people", "invite", "Invite", "An id: @name:server", NULL);
	row->enabled = lattice_room_get_ready(room) && lattice_room_can(room, LATTICE_ROOM_PERMISSION_INVITE);
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "people", NULL,
	                           n == 0 && !lattice_room_get_ready(room) ? "Waiting for its members\xe2\x80\xa6" : count, NULL);
	for (i = 0; i < n && i < LATTICE_LRG_MEMBERS_MAX; i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
		const gchar *user_id = lattice_member_get_user_id(member);
		LatticeMembership membership = lattice_member_get_membership(member);
		const gchar *role = lattice_lrg_role_label(lattice_member_get_power_level(member));
		g_autofree gchar *id = g_strconcat("member:", user_id, NULL);

		row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ITEM, "people", id, lattice_member_get_display_name(member), user_id,
		          membership == LATTICE_MEMBERSHIP_INVITE ? "invited"
		          : membership == LATTICE_MEMBERSHIP_BAN ? "banned" : role != NULL ? role : "");
		row->mxc = g_strdup(lattice_member_get_avatar_mxc(member) != NULL ? lattice_member_get_avatar_mxc(member) : "");
	}
}

/*
 * lattice_lrg_member_rows:
 * @own: the user's own id
 * @ignored: whether the user ignores them
 * @reason: what was typed as the reason so far
 *
 * One member and what the user may do to them; never to oneself.
 */
void
lattice_lrg_member_rows(
	GPtrArray     *rows,
	LatticeRoom   *room,
	LatticeMember *member,
	const gchar   *own,
	gboolean       ignored,
	const gchar   *reason
){
	const gchar *user_id = lattice_member_get_user_id(member);
	LatticeMembership membership = lattice_member_get_membership(member);
	gint64 level = lattice_member_get_power_level(member);
	gboolean oneself = g_strcmp0(user_id, own) == 0;
	gboolean ready = lattice_room_get_ready(room) && lattice_room_get_membership(room) == LATTICE_MEMBERSHIP_JOIN;
	const gchar *role = lattice_lrg_role_label(level);
	LatticeLrgFormRow *row;

	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ITEM, NULL, "who", lattice_member_get_display_name(member), user_id,
	          membership == LATTICE_MEMBERSHIP_INVITE ? "invited"
	          : membership == LATTICE_MEMBERSHIP_BAN ? "banned" : oneself ? "you" : role != NULL ? role : "member");
	row->mxc = g_strdup(lattice_member_get_avatar_mxc(member) != NULL ? lattice_member_get_avatar_mxc(member) : "");
	(void)lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, NULL, "sessions", oneself ? "Your sessions" : "Verify them",
	          oneself ? NULL : lattice_member_get_trust(member) == LATTICE_TRUST_LEVEL_VERIFIED
	                    ? "You verified them." : "Their sessions, and whether you verified them.", "Open");
	if (oneself)
		return;

	if (ready && membership != LATTICE_MEMBERSHIP_BAN && lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_POWER_LEVELS))
	{
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) labels = g_strv_builder_new();
		g_autofree gchar *now = g_strdup_printf("%" G_GINT64_FORMAT, level);

		g_strv_builder_add_many(ids, "0", "50", "100", NULL);
		g_strv_builder_add_many(labels, "Member", "Moderator", "Admin", NULL);
		if (level != 0 && level != 50 && level != 100)
		{
			g_autofree gchar *label = g_strdup_printf("Level %s", now);

			g_strv_builder_add(ids, now);
			g_strv_builder_add(labels, label);
		}
		row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_CHOICE, NULL, "role", "Role", NULL, now);
		row->picks = TRUE;
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(labels);
	}
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Moderation", NULL);
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, NULL, "reason", "Reason", "Goes with what you do below; may stay empty.",
	                     reason)->draft = TRUE;
	if (ready && membership != LATTICE_MEMBERSHIP_BAN && lattice_room_can(room, LATTICE_ROOM_PERMISSION_KICK))
	{
		row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, NULL, "kick", "Remove from the room", "They can come back if they may join.",
		          "Remove\xe2\x80\xa6");
		row->danger = TRUE;
	}
	if (ready && lattice_room_can(room, LATTICE_ROOM_PERMISSION_BAN))
	{
		if (membership == LATTICE_MEMBERSHIP_BAN)
			(void)lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, NULL, "unban", "Let them come back", NULL, "Unban");
		else
		{
			row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, NULL, "ban", "Ban from the room", "They cannot come back until unbanned.",
			          "Ban\xe2\x80\xa6");
			row->danger = TRUE;
		}
	}
	(void)lattice_lrg_form_row(rows, LATTICE_LRG_FORM_SWITCH, NULL, "ignore", "Ignore", "You see nothing they send, in any room.",
	          ignored ? "true" : "false");
	(void)lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, NULL, "report", "Report to your server's administrators",
	          "They get your reason. The room's moderators are not told.", "Report\xe2\x80\xa6");
}

/*
 * lattice_lrg_room_moderation_rows:
 * @draft: what was typed and not applied yet
 *
 * Server access, joining from spaces, the room's version, reporting.
 */
void
lattice_lrg_room_moderation_rows(
	GPtrArray                 *rows,
	LatticeRoom               *room,
	const LatticeLrgRoomDraft *draft
){
	gboolean acl = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_SERVER_ACL);
	gboolean join = lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE);
	gboolean upgrade = lattice_room_can(room, LATTICE_ROOM_PERMISSION_UPGRADE);
	g_autofree gchar *version = NULL;
	LatticeLrgFormRow *row;

	if (!lattice_room_get_ready(room))
	{
		(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_TEXT, "moderation", NULL,
		                           "Waiting for this room's settings\xe2\x80\xa6", NULL);
		return;
	}
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "moderation", NULL, "Server access",
	                           "Which homeservers may take part, as names or patterns (*.example.org). Your own server can "
	                           "never be shut out.");
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "moderation", "acl-allow", "Allowed servers", NULL, draft->allow);
	row->enabled = acl;
	row->draft = TRUE;
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "moderation", "acl-deny", "Denied servers", NULL, draft->deny);
	row->enabled = acl;
	row->draft = TRUE;
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_SWITCH, "moderation", "acl-ip", "Allow servers named by IP address", NULL,
	    draft->ip ? "true" : "false")->enabled = acl;
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, "moderation", "acl-apply", "Change who may take part", NULL, "Apply\xe2\x80\xa6")->enabled = acl;

	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "moderation", NULL, "Joining from spaces",
	                           "Members of these spaces (room ids, with commas between) may join without an invitation.");
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "moderation", "spaces", "Spaces", NULL, draft->spaces);
	row->enabled = join;
	row->draft = TRUE;
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_SWITCH, "moderation", "spaces-knock", "Others may ask to join", NULL,
	    draft->knock ? "true" : "false")->enabled = join;
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, "moderation", "spaces-apply", "Let their members join", NULL, "Apply")->enabled = join;

	version = g_strdup_printf("It is version %s now. The server makes a new room and closes this one; everybody has to join "
	                          "the new one.", lattice_room_get_room_version(room) != NULL ? lattice_room_get_room_version(room)
	                                                                                     : "(unknown)");
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "moderation", NULL, "Room version", version);
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "moderation", "version", "Upgrade to version", NULL, draft->version);
	row->enabled = upgrade;
	row->draft = TRUE;
	row = lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, "moderation", "upgrade", "Upgrade the room", NULL, "Upgrade\xe2\x80\xa6");
	row->enabled = upgrade;
	row->danger = TRUE;

	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "moderation", NULL, "Report", NULL);
	lattice_lrg_form_row(rows, LATTICE_LRG_FORM_ENTRY, "moderation", "reason", "Reason", "May stay empty.", draft->reason)->draft = TRUE;
	(void)lattice_lrg_form_row(rows, LATTICE_LRG_FORM_BUTTON, "moderation", "report", "Report this room to your server's administrators", NULL,
	          "Report\xe2\x80\xa6");
}
