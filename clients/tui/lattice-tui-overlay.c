/* lattice-tui-overlay.c - room info, the room directory and the settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The overlays that are not about accounts (lattice-tui-account.c has
 * those), one at a time over the panes:
 *
 *   room info   LatticeRoom's details (works on the demo's offline
 *               rooms) and its members with power levels; changes go
 *               through the slash commands (/topic, /invite, /kick ...)
 *   directory   the public room directory: a search line and the
 *               results; Enter joins (lattice_account_join_room_async)
 *   settings    every non-section schema option, grouped by section,
 *               edited through LatticeConfig: booleans toggle, enums
 *               cycle, the rest open a line editor.  Loosening a
 *               SECURITY option asks "y/n" first
 *               (lattice_config_needs_confirmation()).
 *
 * Every string from the network goes through lattice_tui_draw_text(),
 * which drops control characters.
 */

#include "lattice-tui-private.h"

#include <string.h>

#define EDIT_MAX (4096)

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

static gboolean
is_down(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_DOWN) || (!function_key && ch == 'j');
}

static gboolean
is_up(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_UP) || (!function_key && ch == 'k');
}

static void
set_ov_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_overlay_open:
 *
 * Shows @overlay from its first row, with no edit or question pending.
 * The passphrase prompt stays: something waits for its answer, and
 * @overlay comes up under it.
 */
void
lattice_tui_overlay_open(
	LatticeTuiBackend *self,
	TuiOverlay         overlay
){
	if (self->overlay == TUI_OVERLAY_PASSPHRASE && self->pass_task != NULL)
		self->pass_covers = overlay;
	else
		self->overlay = overlay;
	self->ov_sel = 0;
	self->ov_top = 0;
	self->ov_editing = FALSE;
	self->ov_finding = FALSE;
	g_string_truncate(self->ov_edit, 0);
	g_clear_pointer(&self->ov_status, g_free);
	g_clear_pointer(&self->ov_confirm, g_free);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_overlay_dismiss:
 *
 * Takes @overlay away if it is up, or if it waits under the passphrase
 * prompt; any other overlay stays.
 */
void
lattice_tui_overlay_dismiss(
	LatticeTuiBackend *self,
	TuiOverlay         overlay
){
	if (self->pass_covers == overlay)
		self->pass_covers = TUI_OVERLAY_NONE;
	if (self->overlay == overlay)
		lattice_tui_overlay_close(self);
}

void
lattice_tui_overlay_close(
	LatticeTuiBackend *self
){
	/* the passphrase prompt goes when it is answered (pass_finish()) */
	if (self->overlay == TUI_OVERLAY_PASSPHRASE && self->pass_task != NULL)
		self->pass_covers = TUI_OVERLAY_NONE;
	else
		self->overlay = TUI_OVERLAY_NONE;
	self->ov_editing = FALSE;
	g_clear_pointer(&self->ov_confirm, g_free);
	g_clear_pointer(&self->ov_pending_key, g_free);
	g_clear_pointer(&self->ov_pending_value, g_free);
	g_clear_pointer(&self->ov_ai_confirm, lattice_ai_confirmation_unref);
	if (self->ov_choices_cancel != NULL)
		g_cancellable_cancel(self->ov_choices_cancel);
	g_clear_object(&self->ov_choices_cancel);
	lattice_tui_queue_redraw(self);
}

/* ── room info ───────────────────────────────────────────────────────── */

static const gchar *
join_rule_label(
	LatticeJoinRule rule
){
	switch (rule)
	{
	case LATTICE_JOIN_RULE_PUBLIC: return "anyone";
	case LATTICE_JOIN_RULE_INVITE: return "invited people";
	case LATTICE_JOIN_RULE_KNOCK: return "invited people; others may ask";
	case LATTICE_JOIN_RULE_RESTRICTED: return "members of certain spaces";
	case LATTICE_JOIN_RULE_KNOCK_RESTRICTED: return "members of certain spaces; others may ask";
	case LATTICE_JOIN_RULE_PRIVATE: return "private";
	case LATTICE_JOIN_RULE_UNKNOWN:
	default: return "unknown";
	}
}

static const gchar *
history_label(
	LatticeHistoryVisibility visibility
){
	switch (visibility)
	{
	case LATTICE_HISTORY_VISIBILITY_INVITED: return "members, since they were invited";
	case LATTICE_HISTORY_VISIBILITY_JOINED: return "members, since they joined";
	case LATTICE_HISTORY_VISIBILITY_WORLD_READABLE: return "anyone";
	case LATTICE_HISTORY_VISIBILITY_SHARED:
	default: return "members (all of it)";
	}
}

static const gchar *
membership_label(
	LatticeMembership membership
){
	switch (membership)
	{
	case LATTICE_MEMBERSHIP_JOIN: return "joined";
	case LATTICE_MEMBERSHIP_INVITE: return "invited";
	case LATTICE_MEMBERSHIP_LEAVE: return "left";
	case LATTICE_MEMBERSHIP_BAN: return "banned";
	case LATTICE_MEMBERSHIP_KNOCK: return "asked to join";
	case LATTICE_MEMBERSHIP_NONE:
	default: return "not a member";
	}
}

static gchar *
power_label(
	gint64 level
){
	if (level >= 100)
		return g_strdup_printf("admin (%" G_GINT64_FORMAT ")", level);
	if (level >= 50)
		return g_strdup_printf("moderator (%" G_GINT64_FORMAT ")", level);
	return g_strdup_printf("%" G_GINT64_FORMAT, level);
}

/* "Label   value" into @lines. */
static void
add_pair(
	GPtrArray   *lines,
	const gchar *label,
	const gchar *value
){
	TuiLine *line;
	g_autofree gchar *pad = NULL;

	line = lattice_tui_line_new(0);
	pad = g_strdup_printf("%-22s", label);
	lattice_tui_line_add(line, pad, A_BOLD, PAIR_POPUP);
	lattice_tui_line_add(line, value != NULL && *value != '\0' ? value : "\xe2\x80\x94", A_NORMAL, PAIR_POPUP);
	g_ptr_array_add(lines, line);
}

/* A member's shield, as a segment of their line (none for plain trust). */
static void
add_member_trust(
	TuiLine       *line,
	LatticeMember *member
){
	switch (lattice_member_get_trust(member))
	{
	case LATTICE_TRUST_LEVEL_VERIFIED:
		lattice_tui_line_add(line, "  \xe2\x9c\x93 verified", A_NORMAL, PAIR_SUCCESS);
		break;
	case LATTICE_TRUST_LEVEL_UNVERIFIED:
		lattice_tui_line_add(line, "  \xe2\x9a\xa0 not verified", A_NORMAL, PAIR_WARNING);
		break;
	case LATTICE_TRUST_LEVEL_IDENTITY_CHANGED:
		lattice_tui_line_add(line, "  \xe2\x9c\x97 identity changed", A_BOLD, PAIR_ERROR);
		break;
	default:
		break;
	}
}

/*
 * room_info_lines:
 *
 * The info overlay's content, one TuiLine per row.  ov_sel is the
 * selected member, counted from one (none: 0); @members_at is the row of
 * the first member, @n_members how many there are.
 */
static GPtrArray *
room_info_lines(
	LatticeTuiBackend *self,
	LatticeRoom       *room,
	gint              *members_at,
	gint              *n_members
){
	GPtrArray *lines;
	GListModel *members;
	g_autofree gchar *power = NULL;
	g_autofree gchar *count = NULL;
	g_autofree gchar *header = NULL;
	g_autofree gchar *topic = NULL;
	TuiLine *line;
	guint n;
	guint i;

	lines = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	topic = (lattice_room_get_topic(room) != NULL) ? g_utf8_make_valid(lattice_room_get_topic(room), -1) : NULL;
	if (topic != NULL)
	{
		gchar *nl;

		/* one line: the first */
		nl = strchr(topic, '\n');
		if (nl != NULL)
			*nl = '\0';
	}
	add_pair(lines, "Name", lattice_room_get_display_name(room));
	add_pair(lines, "Address", lattice_room_get_canonical_alias(room));
	add_pair(lines, "Room id", lattice_room_get_room_id(room));
	add_pair(lines, "Topic", topic);
	add_pair(lines, "Encryption", lattice_room_get_encrypted(room) ? "end-to-end encrypted" : "not encrypted");
	add_pair(lines, "Who can join", join_rule_label(lattice_room_get_join_rule(room)));
	add_pair(lines, "Who can read history", history_label(lattice_room_get_history_visibility(room)));
	add_pair(lines, "Guests", lattice_room_get_guest_access(room) ? "may join" : "may not join");
	add_pair(lines, "Kind", lattice_room_get_is_space(room) ? "space"
	                        : lattice_room_get_is_direct(room) ? "direct chat" : "room");
	add_pair(lines, "Your membership", membership_label(lattice_room_get_membership(room)));
	power = power_label(lattice_room_get_own_power_level(room));
	add_pair(lines, "Your power level", power);
	count = g_strdup_printf("%u", lattice_room_get_joined_member_count(room));
	add_pair(lines, "Joined members", count);

	g_ptr_array_add(lines, lattice_tui_line_new(0));
	members = lattice_room_get_members(room);
	n = (members != NULL) ? g_list_model_get_n_items(members) : 0;
	header = g_strdup_printf("Members (%u)", n);
	line = lattice_tui_line_new(0);
	lattice_tui_line_add(line, header, A_BOLD | A_UNDERLINE, PAIR_POPUP);
	g_ptr_array_add(lines, line);
	*members_at = (gint)lines->len;
	*n_members = (gint)n;
	self->ov_sel = CLAMP(self->ov_sel, 0, (gint)n);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);
		g_autofree gchar *level = power_label(lattice_member_get_power_level(m));
		g_autofree gchar *extra = NULL;
		gboolean sel = ((gint)i + 1 == self->ov_sel);

		line = lattice_tui_line_new(0);
		lattice_tui_line_add(line, sel ? "> " : "  ", A_BOLD, PAIR_ACCENT);
		lattice_tui_line_add(line, lattice_member_get_display_name(m), A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		add_member_trust(line, m);
		lattice_tui_line_add(line, "  ", A_NORMAL, PAIR_POPUP);
		lattice_tui_line_add(line, lattice_member_get_user_id(m), A_NORMAL, PAIR_POPUP_DIM);
		extra = g_strdup_printf("  \xc2\xb7 %s%s%s", level,
		                        lattice_member_get_membership(m) != LATTICE_MEMBERSHIP_JOIN ? " \xc2\xb7 " : "",
		                        lattice_member_get_membership(m) != LATTICE_MEMBERSHIP_JOIN
		                        ? membership_label(lattice_member_get_membership(m)) : "");
		lattice_tui_line_add(line, extra, A_NORMAL, PAIR_POPUP_DIM);
		{
			g_autofree gchar *presence = lattice_presence_describe(lattice_member_get_presence(m),
			                                                       lattice_member_get_status_message(m));

			if (presence != NULL)
			{
				g_autofree gchar *with = g_strdup_printf("  \xc2\xb7 %s", presence);

				lattice_tui_line_add(line, with, A_NORMAL, PAIR_POPUP_DIM);
			}
		}
		g_ptr_array_add(lines, line);
	}
	return lines;
}

/* The selected member of the open room (transfer full), or NULL. */
static LatticeMember *
selected_member(
	LatticeTuiBackend *self
){
	LatticeRoom *room = (self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
	GListModel *members = (room != NULL) ? lattice_room_get_members(room) : NULL;

	return (members != NULL && self->ov_sel > 0) ? g_list_model_get_item(members, (guint)self->ov_sel - 1) : NULL;
}

/**
 * lattice_tui_room_members_open:
 * @self: the backend
 *
 * The room info on the member to look at: the first whose identity
 * changed, else the first who is not verified.  From there "v" verifies
 * them and "i" accepts a new identity.
 */
void
lattice_tui_room_members_open(
	LatticeTuiBackend *self
){
	LatticeRoom *room = (self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
	GListModel *members = (room != NULL) ? lattice_room_get_members(room) : NULL;
	guint n = (members != NULL) ? g_list_model_get_n_items(members) : 0;
	gint unverified = 0;
	gint changed = 0;
	guint i;

	for (i = 0; i < n && changed == 0; i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);
		LatticeTrustLevel trust = lattice_member_get_trust(m);

		if (trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
			changed = (gint)i + 1;
		else if (trust == LATTICE_TRUST_LEVEL_UNVERIFIED && unverified == 0)
			unverified = (gint)i + 1;
	}
	lattice_tui_overlay_open(self, TUI_OVERLAY_ROOM_INFO);
	self->ov_sel = changed != 0 ? changed : unverified;
	self->members_reveal = TRUE;
	if (self->ov_sel == 0 && room != NULL)
		set_ov_status(self, "Nobody here is known to be unverified");
}

static void
draw_room_info(
	LatticeTuiBackend *self
){
	LatticeRoom *room;
	g_autoptr(GPtrArray) lines = NULL;
	gint y;
	gint x;
	gint h;
	gint w;
	gint body;
	gint i;
	gint members_at = 0;
	gint n_members = 0;

	w = 90;
	h = self->rows - 2;
	room = (self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Room info");
	if (room == NULL)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "Open a room first.", A_NORMAL, PAIR_POPUP_DIM);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Esc close", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	lines = room_info_lines(self, room, &members_at, &n_members);
	body = MAX(1, h - 6);
	/* the selection just moved: the least scrolling that shows it */
	if (self->members_reveal)
	{
		gint at = members_at + self->ov_sel - 1;

		self->members_reveal = FALSE;
		if (self->ov_sel == 0)
			self->ov_top = 0;
		else if (at < self->ov_top)
			self->ov_top = at;
		else if (at >= self->ov_top + body)
			self->ov_top = at - body + 1;
	}
	self->ov_top = CLAMP(self->ov_top, 0, MAX(0, (gint)lines->len - body));
	for (i = 0; i < body && self->ov_top + i < (gint)lines->len; i++)
		lattice_tui_draw_line(g_ptr_array_index(lines, self->ov_top + i), y + 3 + i, x + 2, w - 4);
	if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, self->ov_sel > 0
	                      ? "j/k member \xc2\xb7 v verify them \xc2\xb7 i accept a new identity \xc2\xb7 Esc close"
	                      : "j/k members \xc2\xb7 Esc close \xc2\xb7 change with /topic /invite /kick /ban /leave",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* whose new identity the open question is about */
#define IDENTITY_KEY "lattice-tui-identity"

/* "i": asks before a new identity is taken as it is. */
static void
identity_ask(
	LatticeTuiBackend *self,
	LatticeMember     *member
){
	if (lattice_member_get_trust(member) != LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
	{
		set_ov_status(self, "Their identity did not change");
		return;
	}
	g_object_set_data_full(G_OBJECT(self), IDENTITY_KEY, g_strdup(lattice_member_get_user_id(member)), g_free);
	g_free(self->ov_confirm);
	self->ov_confirm = g_strdup_printf("Accept the new identity of %s without verifying it? (y/n)",
	                                   lattice_member_get_user_id(member));
}

/* The answer: the warning goes, trust does not come back. */
static void
identity_answer(
	LatticeTuiBackend *self,
	gboolean           yes
){
	g_autofree gchar *user_id = g_object_steal_data(G_OBJECT(self), IDENTITY_KEY);
	g_autoptr(GError) error = NULL;

	g_clear_pointer(&self->ov_confirm, g_free);
	if (!yes || user_id == NULL)
	{
		set_ov_status(self, "Nothing changed");
		return;
	}
	lattice_tui_security_follow(self);
	if (self->security == NULL)
		set_ov_status(self, "Sign in first");
	else if (!lattice_security_center_acknowledge_identity(self->security, user_id, &error))
		set_ov_status(self, error->message);
	else
		set_ov_status(self, "Accepted; they are not verified until you compare emoji with them (v)");
}

static void
room_info_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(LatticeMember) member = NULL;

	if (self->ov_confirm != NULL)
	{
		identity_answer(self, !function_key && (ch == 'y' || ch == 'Y'));
		return;
	}
	g_clear_pointer(&self->ov_status, g_free);
	member = selected_member(self);
	/* the drawing clamps the selection */
	if (!function_key && (ch == 27 || ch == 'q'))
		lattice_tui_overlay_close(self);
	else if (is_down(ch, function_key))
		self->ov_sel++;
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(0, self->ov_sel - 1);
	else if (function_key && ch == KEY_NPAGE)
		self->ov_sel += 10;
	else if (function_key && ch == KEY_PPAGE)
		self->ov_sel = MAX(0, self->ov_sel - 10);
	else if (!function_key && ch == 'v' && member != NULL)
		lattice_tui_start_verify(self, self->room_id, lattice_member_get_user_id(member), NULL);
	else if (!function_key && ch == 'i' && member != NULL)
		identity_ask(self, member);
	self->members_reveal = TRUE;
}

/* ── the room directory ──────────────────────────────────────────────── */

static void
on_directory(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;
	GListModel *rooms;

	self = LATTICE_TUI_BACKEND(user_data);
	rooms = lattice_account_query_directory_finish(LATTICE_ACCOUNT(source), result, NULL, &error);
	if (rooms == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			set_ov_status(self, error->message);
		g_object_unref(self);
		return;
	}
	g_clear_object(&self->dir_rooms);
	self->dir_rooms = rooms;
	self->ov_sel = 0;
	self->ov_top = 0;
	set_ov_status(self, g_list_model_get_n_items(rooms) == 0 ? "no rooms found" : NULL);
	g_object_unref(self);
}

/* Runs the search typed in the directory's line. */
static void
directory_search(
	LatticeTuiBackend *self
){
	LatticeAccount *account;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
	{
		set_ov_status(self, "The room directory needs a signed-in account (the offline demo has none).");
		return;
	}
	if (self->dir_cancel != NULL)
		g_cancellable_cancel(self->dir_cancel);
	g_clear_object(&self->dir_cancel);
	self->dir_cancel = g_cancellable_new();
	set_ov_status(self, "searching\xe2\x80\xa6");
	lattice_account_query_directory_async(account, NULL, self->ov_edit->len > 0 ? self->ov_edit->str : NULL, 30,
	                                      NULL, self->dir_cancel, on_directory, g_object_ref(self));
}

/*
 * lattice_tui_directory_open:
 *
 * The directory overlay (/directory [search]): searches at once.
 */
void
lattice_tui_directory_open(
	LatticeTuiBackend *self,
	const gchar       *search
){
	lattice_tui_overlay_open(self, TUI_OVERLAY_DIRECTORY);
	g_string_assign(self->ov_edit, search != NULL ? search : "");
	g_clear_object(&self->dir_rooms);
	self->ov_editing = FALSE;
	directory_search(self);
}

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
		lattice_tui_set_status(self, error->message);
	else if (self->rooms != NULL && lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
		lattice_tui_open_room(self, room_id);
	else
	{
		/* open it when sync brings it */
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
		lattice_tui_set_status(self, "joined");
	}
	g_object_unref(self);
}

static void
draw_directory(
	LatticeTuiBackend *self
){
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	guint n;
	guint i;
	g_autofree gchar *search = NULL;

	w = 96;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Public rooms");
	search = g_strdup_printf("%s%s", self->ov_edit->str, self->ov_editing ? "_" : "");
	lattice_tui_draw_text(y + 3, x + 2, 8, "Search", A_BOLD, PAIR_POPUP);
	lattice_tui_fill(y + 3, x + 10, 1, w - 12, self->ov_editing ? PAIR_POPUP_SEL : PAIR_COMPOSER);
	lattice_tui_draw_text(y + 3, x + 11, w - 14, search, A_NORMAL, self->ov_editing ? PAIR_POPUP_SEL : PAIR_COMPOSER);
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + 5, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_WARNING);

	n = (self->dir_rooms != NULL) ? g_list_model_get_n_items(self->dir_rooms) : 0;
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX(0, (gint)n - 1));
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	while ((self->ov_sel - self->ov_top + 1) * 2 > h - 9)
		self->ov_top++;
	row = y + 7;
	for (i = (guint)self->ov_top; i < n && row + 1 < y + h - 2; i++, row += 2)
	{
		g_autoptr(LatticePublicRoom) room = g_list_model_get_item(self->dir_rooms, i);
		gboolean sel = ((gint)i == self->ov_sel && !self->ov_editing);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
		const gchar *name = lattice_public_room_get_name(room);
		const gchar *alias = lattice_public_room_get_canonical_alias(room);
		g_autofree gchar *line = NULL;

		line = g_strdup_printf("%s  %s  \xc2\xb7 %u members", name != NULL ? name : lattice_public_room_get_room_id(room),
		                       alias != NULL ? alias : "", lattice_public_room_get_member_count(room));
		lattice_tui_fill(row, x + 1, 2, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, w - 4, line, sel ? A_BOLD : A_NORMAL, pair);
		lattice_tui_draw_text(row + 1, x + 4, w - 6,
		                      lattice_public_room_get_topic(room) != NULL ? lattice_public_room_get_topic(room) : "",
		                      A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, self->ov_editing
	                      ? "Enter search \xc2\xb7 Tab results \xc2\xb7 Esc close"
	                      : "Enter join \xc2\xb7 j/k move \xc2\xb7 / or Tab search \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

static void
directory_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	guint n;

	n = (self->dir_rooms != NULL) ? g_list_model_get_n_items(self->dir_rooms) : 0;
	if (!function_key && ch == 27)
	{
		if (self->dir_cancel != NULL)
			g_cancellable_cancel(self->dir_cancel);
		lattice_tui_overlay_close(self);
		return;
	}
	if (!function_key && ch == '\t')
	{
		self->ov_editing = !self->ov_editing;
		return;
	}
	if (self->ov_editing)
	{
		if (is_enter(ch, function_key))
		{
			self->ov_editing = FALSE;
			directory_search(self);
		}
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, 256);
		return;
	}
	if (!function_key && ch == '/')
		self->ov_editing = TRUE;
	else if (is_down(ch, function_key))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(0, (gint)n - 1));
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(0, self->ov_sel - 1);
	else if (is_enter(ch, function_key) && n > 0 && lattice_app_get_active_account(self->app) != NULL)
	{
		g_autoptr(LatticePublicRoom) room = g_list_model_get_item(self->dir_rooms, (guint)self->ov_sel);
		const gchar *target = lattice_public_room_get_canonical_alias(room) != NULL
		                      ? lattice_public_room_get_canonical_alias(room) : lattice_public_room_get_room_id(room);

		lattice_account_join_room_async(lattice_app_get_active_account(self->app), target, NULL, on_joined,
		                                g_object_ref(self));
		lattice_tui_overlay_close(self);
		lattice_tui_set_status(self, "joining\xe2\x80\xa6");
	}
}

/* ── settings ────────────────────────────────────────────────────────── */

/* The selectable (non-section) row indexes, in order. */
static GArray *
settings_options(void)
{
	GArray *out;
	guint n;
	guint i;

	out = g_array_new(FALSE, FALSE, sizeof(guint));
	n = lattice_config_schema_get_n_options();
	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(i);

		if (opt->type != LATTICE_CONFIG_TYPE_SECTION && lattice_config_option_is_for_this_system(opt))
			g_array_append_val(out, i);
	}
	return out;
}

/* The rows of the list: the options and their sections' headers. */
static GArray *
settings_rows(void)
{
	GArray *out = g_array_new(FALSE, FALSE, sizeof(guint));
	guint n = lattice_config_schema_get_n_options();
	guint i;

	for (i = 0; i < n; i++)
		if (lattice_config_option_is_for_this_system(lattice_config_schema_get_option(i)))
			g_array_append_val(out, i);
	return out;
}

/* The current value as shown (and as the line editor starts). */
static gchar *
setting_value(
	LatticeTuiBackend         *self,
	const LatticeConfigOption *opt
){
	LatticeConfig *config;

	config = lattice_app_get_config(self->app);
	switch (opt->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		return g_strdup(lattice_config_get_boolean(config, opt->key) ? "true" : "false");
	case LATTICE_CONFIG_TYPE_INT:
		return g_strdup_printf("%" G_GINT64_FORMAT, lattice_config_get_int(config, opt->key));
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = lattice_config_get_string_list(config, opt->key);

		return (list != NULL) ? g_strjoinv(", ", list) : g_strdup("");
	}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_ENUM:
	case LATTICE_CONFIG_TYPE_SECTION:
	default:
	{
		gchar *value = lattice_config_get_string(config, opt->key);

		return (value != NULL) ? value : g_strdup("");
	}
	}
}

/*
 * apply_setting:
 *
 * Writes @value (YAML scalar text; comma-separated for lists) through
 * LatticeConfig, which validates it, and saves.
 */
static void
apply_setting(
	LatticeTuiBackend *self,
	const gchar       *key,
	const gchar       *value
){
	const LatticeConfigOption *opt;
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;
	gboolean ok;
	g_autofree gchar *done = NULL;

	opt = lattice_config_schema_lookup(key);
	config = lattice_app_get_config(self->app);
	if (opt == NULL)
		return;
	switch (opt->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		ok = lattice_config_set_boolean(config, key, g_strcmp0(value, "true") == 0, &error);
		break;
	case LATTICE_CONFIG_TYPE_INT:
	{
		gchar *end = NULL;
		gint64 n = g_ascii_strtoll(value, &end, 10);

		if (*value == '\0' || end == NULL || *end != '\0')
		{
			set_ov_status(self, "not a whole number");
			return;
		}
		ok = lattice_config_set_int(config, key, n, &error);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) parts = g_strsplit(value, ",", -1);
		g_autoptr(GPtrArray) items = g_ptr_array_new();
		guint i;

		for (i = 0; parts[i] != NULL; i++)
		{
			g_strstrip(parts[i]);
			if (*parts[i] != '\0')
				g_ptr_array_add(items, parts[i]);
		}
		g_ptr_array_add(items, NULL);
		ok = lattice_config_set_string_list(config, key, (const gchar * const *)items->pdata, &error);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_ENUM:
	default:
		ok = lattice_config_set_string(config, key, value, &error);
		break;
	}
	if (!ok)
	{
		set_ov_status(self, error->message);
		return;
	}
	done = g_strdup_printf("%s saved%s", key, (opt->flags & LATTICE_CONFIG_FLAG_RESTART) ? " (restart to apply)" : "");
	set_ov_status(self, "Saving\xe2\x80\xa6");
	lattice_tui_save_config(self, done);
}

/* The y/n line for the AI confirmation's current step: its heading, its
 * text, and what y does.  The second step's heading is "ARE YOU REALLY
 * SURE!?". */
static void
ai_confirm_text(
	LatticeTuiBackend *self
){
	LatticeAiConfirmation *c = self->ov_ai_confirm;
	guint n = lattice_ai_confirmation_get_n_steps(c);

	g_free(self->ov_confirm);
	self->ov_confirm = g_strdup_printf("%s%s %s \xe2\x80\x94 y: %s, n: cancel",
	                                   n > 1 ? (self->ov_ai_step == 0 ? "(1/2) " : "(2/2) ") : "",
	                                   lattice_ai_confirmation_get_heading(c, self->ov_ai_step),
	                                   lattice_ai_confirmation_get_body(c, self->ov_ai_step),
	                                   lattice_ai_confirmation_get_accept_label(c, self->ov_ai_step));
}

static void request_setting(LatticeTuiBackend *self, const gchar *key, const gchar *value);

typedef struct
{
	LatticeTuiBackend *self;
	gchar             *key;
} ChoiceAsk;

static void
on_tui_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	ChoiceAsk *a = data;
	g_autoptr(GError) error = NULL;
	GStrv choices = lattice_ai_list_choices_finish(LATTICE_AI(source), result, &error);

	if (choices == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *why = g_strdup_printf("%s (kept as it is)", error->message);

			set_ov_status(a->self, why);
		}
	}
	else if (a->self->overlay == TUI_OVERLAY_SETTINGS)
	{
		g_autofree gchar *current = lattice_config_get_string(lattice_app_get_config(a->self->app), a->key);

		/* a model can always go back to the provider's default */
		if (g_str_has_suffix(a->key, ".model") && !g_strv_contains((const gchar * const *)choices, ""))
		{
			GStrvBuilder *b = g_strv_builder_new();

			g_strv_builder_add(b, "");
			g_strv_builder_addv(b, (const gchar **)choices);
			g_strfreev(choices);
			choices = g_strv_builder_end(b);
			g_strv_builder_unref(b);
		}
		lattice_tui_pick_open(a->self, a->key, choices, current);
	}
	else
		g_strfreev(choices);
	lattice_tui_queue_redraw(a->self);
	g_free(a->key);
	g_free(a);
}

/*
 * dynamic_pick:
 *
 * A dynamic option (an AI model or effort) is a drop-down in GTK; here a
 * list to choose from (lattice-tui-ai.c), never free text.  The provider
 * is asked for the list each time (off the main loop); the picker opens
 * when it answers.
 */
static void
dynamic_pick(
	LatticeTuiBackend         *self,
	const LatticeConfigOption *opt
){
	ChoiceAsk *a;

	if (self->ov_choices_cancel != NULL)
		g_cancellable_cancel(self->ov_choices_cancel);
	g_clear_object(&self->ov_choices_cancel);
	self->ov_choices_cancel = g_cancellable_new();
	a = g_new0(ChoiceAsk, 1);
	a->self = self;
	a->key = g_strdup(opt->key);
	set_ov_status(self, "Asking the provider for its list\xe2\x80\xa6");
	lattice_ai_list_choices_async(lattice_app_get_ai(self->app), opt->key, self->ov_choices_cancel,
	                              on_tui_choices, a);
}

/**
 * lattice_tui_settings_request:
 * @self: the backend
 * @key: an option
 * @value: its new value
 *
 * A settings write from the picker, through the same confirmations as
 * the settings overlay's own.
 */
void
lattice_tui_settings_request(
	LatticeTuiBackend *self,
	const gchar       *key,
	const gchar       *value
){
	request_setting(self, key, value);
}

/* Applies at once, or first asks when it loosens a protection. */
static void
request_setting(
	LatticeTuiBackend *self,
	const gchar       *key,
	const gchar       *value
){
	LatticeAiConfirmation *ai = lattice_ai_confirmation_for_change(lattice_app_get_config(self->app), key, value);

	/* an AI destination or switch: its own one or two steps first */
	if (ai != NULL)
	{
		g_free(self->ov_pending_key);
		g_free(self->ov_pending_value);
		self->ov_pending_key = g_strdup(key);
		self->ov_pending_value = g_strdup(value);
		g_clear_pointer(&self->ov_ai_confirm, lattice_ai_confirmation_unref);
		self->ov_ai_confirm = ai;
		self->ov_ai_step = 0;
		ai_confirm_text(self);
		lattice_tui_queue_redraw(self);
		return;
	}
	if (lattice_config_needs_confirmation(lattice_app_get_config(self->app), key, value))
	{
		g_free(self->ov_pending_key);
		g_free(self->ov_pending_value);
		self->ov_pending_key = g_strdup(key);
		self->ov_pending_value = g_strdup(value);
		g_free(self->ov_confirm);
		self->ov_confirm = g_strdup_printf("Lower a privacy protection (%s = %s)? y/n", key, value);
		lattice_tui_queue_redraw(self);
		return;
	}
	apply_setting(self, key, value);
}

static void
draw_settings(
	LatticeTuiBackend *self
){
	g_autoptr(GArray) options = NULL;
	g_autoptr(GArray) rows = NULL;
	guint selected;
	gint at = 0;
	gint y;
	gint x;
	gint h;
	gint w;
	gint body;
	gint i;
	gint title_w;
	gint value_w;

	w = MIN(self->cols - 2, 120);
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Settings (every option of config.yaml)");
	/* every schema entry is a row: sections are the headers */
	rows = settings_rows();
	options = settings_options();
	self->ov_sel = CLAMP(self->ov_sel, 0, (gint)options->len - 1);
	selected = g_array_index(options, guint, self->ov_sel);
	while (at + 1 < (gint)rows->len && g_array_index(rows, guint, at) != selected)
		at++;

	/* keep the selection (and its section header) in view */
	body = h - 7;
	if (at - 1 < self->ov_top)
		self->ov_top = MAX(0, at - 1);
	if (at >= self->ov_top + body)
		self->ov_top = at - body + 1;

	title_w = 26;
	value_w = MIN(28, w / 4);
	for (i = 0; i < body && self->ov_top + i < (gint)rows->len; i++)
	{
		guint index = g_array_index(rows, guint, self->ov_top + i);
		const LatticeConfigOption *opt = lattice_config_schema_get_option(index);
		gint row = y + 3 + i;

		if (opt->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			lattice_tui_draw_text(row, x + 2, w - 4, opt->key, A_BOLD | A_UNDERLINE, PAIR_POPUP);
			continue;
		}
		{
			gboolean sel = (index == selected);
			gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
			g_autofree gchar *title = lattice_config_option_get_title(opt);
			g_autofree gchar *value = setting_value(self, opt);
			g_autofree gchar *summary = lattice_config_option_get_summary(opt);
			g_autofree gchar *shown = NULL;
			g_autofree gchar *marks = NULL;

			marks = g_strdup_printf("%s%s", (opt->flags & LATTICE_CONFIG_FLAG_SECURITY) ? "\xe2\x9a\xa0" : " ",
			                        (opt->flags & LATTICE_CONFIG_FLAG_RESTART) ? "\xe2\x86\xbb" : " ");
			shown = (*value == '\0') ? g_strdup("(empty)") : g_steal_pointer(&value);
			lattice_tui_fill(row, x + 1, 1, w - 2, pair);
			lattice_tui_draw_text(row, x + 2, 2, marks, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_WARNING);
			lattice_tui_draw_text(row, x + 5, title_w, title, sel ? A_BOLD : A_NORMAL, pair);
			lattice_tui_draw_text(row, x + 5 + title_w, value_w, shown, A_BOLD, sel ? PAIR_POPUP_SEL : PAIR_ACCENT);
			lattice_tui_draw_text(row, x + 6 + title_w + value_w, w - 8 - title_w - value_w, summary, A_NORMAL,
			                      sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
		}
	}

	/* the editor, a question, or feedback; then the keys */
	if (self->ov_editing)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(selected);
		g_autofree gchar *label = g_strdup_printf("%s%s:", opt->key,
		                                          opt->type == LATTICE_CONFIG_TYPE_STRING_LIST ? " (comma-separated)"
		                                                                                       : "");
		g_autofree gchar *text = g_strdup_printf("%s_", self->ov_edit->str);
		gint lw = MIN(lattice_tui_text_width(label) + 1, w / 2);

		lattice_tui_draw_text(y + h - 3, x + 2, lw, label, A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 2 + lw, 1, w - 4 - lw, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 3 + lw, w - 6 - lw, text, A_NORMAL, PAIR_COMPOSER);
	}
	else if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (self->ov_finding)
	{
		g_autofree gchar *find = g_strdup_printf("/%s", self->ov_edit->str);

		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, find, A_BOLD, PAIR_POPUP);
	}
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      self->ov_editing ? "Enter save \xc2\xb7 Esc cancel"
	                      : self->ov_finding ? "type what it is about \xc2\xb7 Up/Down other matches \xc2\xb7 Enter stay there \xc2\xb7 Esc cancel"
	                      : "j/k move \xc2\xb7 / find \xc2\xb7 Enter toggle/choose/edit \xc2\xb7 \xe2\x9a\xa0 privacy \xc2\xb7 "
	                        "\xe2\x86\xbb needs restart \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* Selects the option @step results further on for what is typed. */
static void
find_setting(
	LatticeTuiBackend *self,
	GArray            *options,
	gint               step
){
	g_auto(GStrv) found = lattice_config_schema_search(self->ov_edit->str);
	gint n = (gint)g_strv_length(found);
	guint i;

	if (n == 0)
		return;
	self->ov_find_at = (self->ov_find_at + step + n) % n;
	for (i = 0; i < options->len; i++)
		if (strcmp(lattice_config_schema_get_option(g_array_index(options, guint, i))->key, found[self->ov_find_at]) == 0)
			self->ov_sel = (gint)i;
}

static void
settings_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GArray) options = NULL;
	const LatticeConfigOption *opt;

	options = settings_options();
	self->ov_sel = CLAMP(self->ov_sel, 0, (gint)options->len - 1);
	opt = lattice_config_schema_get_option(g_array_index(options, guint, self->ov_sel));

	/* an AI confirmation: y goes to the next step, then applies; anything else drops it */
	if (self->ov_confirm != NULL && self->ov_ai_confirm != NULL)
	{
		if (!function_key && (ch == 'y' || ch == 'Y'))
		{
			self->ov_ai_step++;
			if (self->ov_ai_step < lattice_ai_confirmation_get_n_steps(self->ov_ai_confirm))
			{
				ai_confirm_text(self);
				return;
			}
			lattice_ai_confirmation_accept(self->ov_ai_confirm, lattice_app_get_config(self->app));
			apply_setting(self, self->ov_pending_key, self->ov_pending_value);
		}
		else
			set_ov_status(self, "kept as it was");
		g_clear_pointer(&self->ov_confirm, g_free);
		g_clear_pointer(&self->ov_ai_confirm, lattice_ai_confirmation_unref);
		g_clear_pointer(&self->ov_pending_key, g_free);
		g_clear_pointer(&self->ov_pending_value, g_free);
		return;
	}
	/* a pending question: y applies, anything else drops it */
	if (self->ov_confirm != NULL)
	{
		if (!function_key && (ch == 'y' || ch == 'Y') && self->ov_pending_key != NULL)
			apply_setting(self, self->ov_pending_key, self->ov_pending_value);
		else
			set_ov_status(self, "kept as it was");
		g_clear_pointer(&self->ov_confirm, g_free);
		g_clear_pointer(&self->ov_pending_key, g_free);
		g_clear_pointer(&self->ov_pending_value, g_free);
		return;
	}
	/* "/": the best option for what is typed, as it is typed; Down and Up
	 * go through the others */
	if (self->ov_finding)
	{
		if (!function_key && ch == 27)
			self->ov_finding = FALSE;
		else if (is_enter(ch, function_key))
		{
			g_auto(GStrv) found = lattice_config_schema_search(self->ov_edit->str);

			self->ov_finding = FALSE;
			if (found[0] == NULL && self->ov_edit->len > 0)
				set_ov_status(self, "no option matches");
		}
		else if (function_key && (ch == KEY_DOWN || ch == KEY_UP))
			find_setting(self, options, ch == KEY_DOWN ? 1 : -1);
		else
		{
			lattice_tui_field_key(self->ov_edit, ch, function_key, 64);
			self->ov_find_at = 0;
			find_setting(self, options, 0);
		}
		return;
	}
	if (self->ov_editing)
	{
		if (!function_key && ch == 27)
			self->ov_editing = FALSE;
		else if (is_enter(ch, function_key))
		{
			self->ov_editing = FALSE;
			request_setting(self, opt->key, self->ov_edit->str);
		}
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, EDIT_MAX);
		return;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return;
	}
	if (!function_key && ch == '/')
	{
		g_string_truncate(self->ov_edit, 0);
		self->ov_finding = TRUE;
		self->ov_find_at = 0;
	}
	else if (is_down(ch, function_key))
		self->ov_sel = MIN(self->ov_sel + 1, (gint)options->len - 1);
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(0, self->ov_sel - 1);
	else if (function_key && ch == KEY_NPAGE)
		self->ov_sel = MIN(self->ov_sel + 10, (gint)options->len - 1);
	else if (function_key && ch == KEY_PPAGE)
		self->ov_sel = MAX(0, self->ov_sel - 10);
	else if ((function_key && ch == KEY_HOME) || (!function_key && ch == 'g'))
		self->ov_sel = 0;
	else if ((function_key && ch == KEY_END) || (!function_key && ch == 'G'))
		self->ov_sel = (gint)options->len - 1;
	else if (is_enter(ch, function_key) || (!function_key && ch == ' '))
	{
		g_autofree gchar *current = setting_value(self, opt);

		g_clear_pointer(&self->ov_status, g_free);
		if ((opt->flags & LATTICE_CONFIG_FLAG_DYNAMIC) != 0)
			dynamic_pick(self, opt);
		else if (opt->type == LATTICE_CONFIG_TYPE_ENUM && g_str_has_prefix(opt->key, "ai."))
			lattice_tui_pick_open(self, opt->key, lattice_config_option_get_choices(opt), current);
		else if (opt->type == LATTICE_CONFIG_TYPE_BOOLEAN)
			request_setting(self, opt->key, g_strcmp0(current, "true") == 0 ? "false" : "true");
		else if (opt->type == LATTICE_CONFIG_TYPE_ENUM)
		{
			g_auto(GStrv) choices = lattice_config_option_get_choices(opt);
			guint n = g_strv_length(choices);
			guint i;
			guint next = 0;

			for (i = 0; i < n; i++)
				if (g_strcmp0(choices[i], current) == 0)
					next = (i + 1) % n;
			if (n > 0)
				request_setting(self, opt->key, choices[next]);
		}
		else
		{
			g_string_assign(self->ov_edit, current);
			self->ov_editing = TRUE;
		}
	}
}

/* ── dispatch ────────────────────────────────────────────────────────── */

/* Draws whichever overlay is up (after the panes). */
void
lattice_tui_overlay_draw(
	LatticeTuiBackend *self
){
	switch (self->overlay)
	{
	case TUI_OVERLAY_ROOM_INFO:
		draw_room_info(self);
		break;
	case TUI_OVERLAY_DIRECTORY:
		draw_directory(self);
		break;
	case TUI_OVERLAY_SETTINGS:
		draw_settings(self);
		break;
	case TUI_OVERLAY_LOGIN:
	case TUI_OVERLAY_PASSPHRASE:
	case TUI_OVERLAY_ACCOUNTS:
		lattice_tui_account_overlay_draw(self);
		break;
	case TUI_OVERLAY_SECURITY:
	case TUI_OVERLAY_VERIFY:
	case TUI_OVERLAY_SEND_CONFIRM:
		lattice_tui_security_draw(self);
		break;
	case TUI_OVERLAY_EXPORT_CONFIRM:
		lattice_tui_export_draw(self);
		break;
	case TUI_OVERLAY_NOTIFICATIONS:
		lattice_tui_notifications_draw(self);
		break;
	case TUI_OVERLAY_QR_LOGIN:
	case TUI_OVERLAY_ACCOUNT_ADMIN:
		lattice_tui_qr_login_draw(self);
		break;
	case TUI_OVERLAY_THREADS:
		lattice_tui_threads_draw(self);
		break;
	case TUI_OVERLAY_SPACES:
		lattice_tui_spaces_draw(self);
		break;
	case TUI_OVERLAY_CALL:
		lattice_tui_call_draw(self);
		break;
	case TUI_OVERLAY_HELD:
		lattice_tui_held_draw(self);
		break;
	case TUI_OVERLAY_PLUGINS:
		lattice_tui_plugins_draw(self);
		break;
	case TUI_OVERLAY_PUSHERS:
		lattice_tui_pushers_draw(self);
		break;
	case TUI_OVERLAY_MODERATION:
		lattice_tui_moderation_draw(self);
		break;
	case TUI_OVERLAY_STICKERS:
		lattice_tui_stickers_draw(self);
		break;
	case TUI_OVERLAY_MEDIA_PICKER:
		lattice_tui_media_picker_draw(self);
		break;
	case TUI_OVERLAY_QUERY:
		lattice_tui_query_draw(self);
		break;
	case TUI_OVERLAY_TEXT:
		lattice_tui_reader_draw(self);
		break;
	case TUI_OVERLAY_ROOM_SIDEBAR:
		lattice_tui_room_sidebar_overlay_draw(self);
		break;
	case TUI_OVERLAY_WIDGET:
		lattice_tui_widget_overlay_draw(self);
		break;
	case TUI_OVERLAY_AI:
		lattice_tui_ai_draw(self);
		break;
	case TUI_OVERLAY_PICK:
		lattice_tui_pick_draw(self);
		break;
	case TUI_OVERLAY_NONE:
	default:
		break;
	}
}

/*
 * lattice_tui_overlay_key:
 *
 * The keys while an overlay is up: it has them all (Ctrl+C still quits,
 * in the caller).  Returns FALSE when no overlay is up.
 */
gboolean
lattice_tui_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	switch (self->overlay)
	{
	case TUI_OVERLAY_ROOM_INFO:
		room_info_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_DIRECTORY:
		directory_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_SETTINGS:
		settings_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_LOGIN:
	case TUI_OVERLAY_PASSPHRASE:
	case TUI_OVERLAY_ACCOUNTS:
		return lattice_tui_account_overlay_key(self, ch, function_key, alt);
	case TUI_OVERLAY_SECURITY:
	case TUI_OVERLAY_VERIFY:
	case TUI_OVERLAY_SEND_CONFIRM:
		return lattice_tui_security_key(self, ch, function_key);
	case TUI_OVERLAY_EXPORT_CONFIRM:
		return lattice_tui_export_key(self, ch, function_key);
	case TUI_OVERLAY_NOTIFICATIONS:
		return lattice_tui_notifications_key(self, ch, function_key);
	case TUI_OVERLAY_QR_LOGIN:
	case TUI_OVERLAY_ACCOUNT_ADMIN:
		return lattice_tui_qr_login_key(self, ch, function_key);
	case TUI_OVERLAY_THREADS:
		return lattice_tui_threads_key(self, ch, function_key);
	case TUI_OVERLAY_SPACES:
		return lattice_tui_spaces_key(self, ch, function_key);
	case TUI_OVERLAY_CALL:
		return lattice_tui_call_key(self, ch, function_key);
	case TUI_OVERLAY_HELD:
		return lattice_tui_held_key(self, ch, function_key);
	case TUI_OVERLAY_PLUGINS:
		return lattice_tui_plugins_key(self, ch, function_key);
	case TUI_OVERLAY_PUSHERS:
		return lattice_tui_pushers_key(self, ch, function_key);
	case TUI_OVERLAY_MODERATION:
		return lattice_tui_moderation_key(self, ch, function_key);
	case TUI_OVERLAY_STICKERS:
		return lattice_tui_stickers_key(self, ch, function_key, alt);
	case TUI_OVERLAY_MEDIA_PICKER:
		return lattice_tui_media_picker_key(self, ch, function_key);
	case TUI_OVERLAY_QUERY:
		return lattice_tui_query_key(self, ch, function_key, alt);
	case TUI_OVERLAY_TEXT:
		return lattice_tui_reader_key(self, ch, function_key);
	case TUI_OVERLAY_ROOM_SIDEBAR:
		return lattice_tui_room_info_key(self, ch, function_key);
	case TUI_OVERLAY_WIDGET:
		return lattice_tui_widget_overlay_key(self, ch, function_key);
	case TUI_OVERLAY_AI:
		return lattice_tui_ai_key(self, ch, function_key);
	case TUI_OVERLAY_PICK:
		return lattice_tui_pick_key(self, ch, function_key);
	case TUI_OVERLAY_NONE:
	default:
		return FALSE;
	}
}
