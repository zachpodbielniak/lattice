/* lattice-tui-moderation.c - server ACL, restricted joins, upgrade (/acl)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The terminal's editors for what GTK edits in Room settings > Moderation
 * (lattice-gtk-moderation.c), on the same library calls:
 *
 *   Server ACL       allow: *            (a edits)
 *                    deny:  evil.example (d edits)
 *                    IP literals: no     (i toggles)      s saves
 *   Restricted join  rooms: !space:x     (r edits)
 *                    knock too: no       (k toggles)      J applies
 *   Upgrade          (u, then the version, then y)
 *
 * Lists are typed as text (spaces or commas); the library parses and
 * validates every entry (lattice_server_acl_parse_list(), room ids) and
 * refuses an ACL that would lock out the own server, a change without
 * the power to make it, or a room version without restricted joins,
 * before anything is sent.  /acl, /restricted and /upgrade open it.
 */

#include "lattice-tui-private.h"

#include <string.h>

typedef enum
{
	EDIT_NONE,
	EDIT_ALLOW,
	EDIT_DENY,
	EDIT_ROOMS,
	EDIT_VERSION
} EditField;

static LatticeRoom *
open_room(
	LatticeTuiBackend *self
){
	return (self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

/* Loads the room's current ACL and allowed rooms into the editor. */
static void
load(
	LatticeTuiBackend *self
){
	LatticeRoom *room = open_room(self);
	gchar **allow = NULL;
	gchar **deny = NULL;
	gboolean ip = FALSE;

	g_clear_pointer(&self->mod_allow, g_strfreev);
	g_clear_pointer(&self->mod_deny, g_strfreev);
	g_clear_pointer(&self->mod_rooms, g_strfreev);
	if (room == NULL)
		return;
	if (!lattice_room_get_server_acl(room, &allow, &deny, &ip))
	{
		allow = g_new0(gchar *, 2);
		allow[0] = g_strdup("*");
		deny = g_new0(gchar *, 1);
	}
	self->mod_allow = allow;
	self->mod_deny = deny;
	self->mod_ip = ip;
	self->mod_rooms = lattice_room_get_allowed_rooms(room);
	if (self->mod_rooms == NULL)
		self->mod_rooms = g_new0(gchar *, 1);
}

void
lattice_tui_moderation_open(
	LatticeTuiBackend *self
){
	{
		LatticeRoom *room = open_room(self);

		/* an editor filled in before the details came would save nothing over them */
		if (room != NULL && !lattice_room_get_ready(room))
		{
			set_status(self, "The room is still loading; try again");
			return;
		}
	}
	load(self);
	self->mod_edit = EDIT_NONE;
	self->mod_knock = FALSE;
	lattice_tui_overlay_open(self, TUI_OVERLAY_MODERATION);
	if (open_room(self) == NULL)
		set_status(self, "Open a room first");
}

static gchar *
joined(
	gchar **list
){
	return (list != NULL && list[0] != NULL) ? g_strjoinv(", ", list) : g_strdup("(none)");
}

void
lattice_tui_moderation_draw(
	LatticeTuiBackend *self
){
	g_autofree gchar *allow = joined(self->mod_allow);
	g_autofree gchar *deny = joined(self->mod_deny);
	g_autofree gchar *rooms = joined(self->mod_rooms);
	LatticeRoom *room = open_room(self);
	gint y;
	gint x;
	gint h;
	gint w;
	gint r;

	w = 100;
	h = 22;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Moderation");
	r = y + 2;
	lattice_tui_draw_text(r++, x + 2, w - 4, "Server ACL (which servers may take part)", A_BOLD | A_UNDERLINE, PAIR_POPUP);
	lattice_tui_draw_text(r, x + 4, 14, "allow (a)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(r++, x + 18, w - 20, allow, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(r, x + 4, 14, "deny (d)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(r++, x + 18, w - 20, deny, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(r, x + 4, 14, "IP literals (i)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(r++, x + 20, w - 22, self->mod_ip ? "allowed" : "denied", A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(r++, x + 4, w - 6, "s saves the ACL (your own server cannot be denied)", A_NORMAL,
	                      PAIR_POPUP_DIM);
	r++;
	lattice_tui_draw_text(r++, x + 2, w - 4, "Restricted join (members of these rooms or spaces join freely)",
	                      A_BOLD | A_UNDERLINE, PAIR_POPUP);
	lattice_tui_draw_text(r, x + 4, 14, "rooms (r)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(r++, x + 18, w - 20, rooms, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(r, x + 4, 14, "knock too (k)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(r++, x + 20, w - 22, self->mod_knock ? "yes" : "no", A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(r++, x + 4, w - 6, "J applies the restricted join rule", A_NORMAL, PAIR_POPUP_DIM);
	r++;
	lattice_tui_draw_text(r++, x + 2, w - 4, "Upgrade", A_BOLD | A_UNDERLINE, PAIR_POPUP);
	lattice_tui_draw_text(r++, x + 4, w - 6,
	                      room != NULL && lattice_room_get_tombstoned(room)
	                      ? "This room was replaced; it cannot be upgraded again"
	                      : "u: a new room of the version you type replaces this one (members follow by joining)",
	                      A_NORMAL, PAIR_POPUP_DIM);
	if (self->mod_edit != EDIT_NONE)
	{
		static const gchar *const labels[] = { "", "Allow:", "Deny:", "Rooms:", "Version:" };
		g_autofree gchar *text = g_strdup_printf("%s_", self->ov_edit->str);

		lattice_tui_draw_text(y + h - 3, x + 2, 10, labels[self->mod_edit], A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 12, 1, w - 14, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 13, w - 16, text, A_NORMAL, PAIR_COMPOSER);
	}
	else if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "a/d/i ACL \xc2\xb7 s save \xc2\xb7 r/k rooms \xc2\xb7 J apply \xc2\xb7 u upgrade \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

static void
on_action(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		set_status(self, error->message);
	else
		set_status(self, "Saved");
	g_object_unref(self);
}

static void
on_upgraded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	room_id = lattice_room_upgrade_finish(LATTICE_ROOM(source), result, &error);
	if (room_id == NULL)
		set_status(self, error->message);
	else
	{
		g_autofree gchar *line = g_strdup_printf("Upgraded: the new room is %s", room_id);

		set_status(self, line);
	}
	g_object_unref(self);
}

/* A typed list: the library parses ACL entries; room ids are split here. */
static void
finish_edit(
	LatticeTuiBackend *self
){
	g_autoptr(GError) error = NULL;
	gchar **list;

	switch (self->mod_edit)
	{
	case EDIT_ALLOW:
	case EDIT_DENY:
		list = lattice_server_acl_parse_list(self->ov_edit->str, &error);
		if (list == NULL)
		{
			set_status(self, error->message);
			break;
		}
		if (self->mod_edit == EDIT_ALLOW)
		{
			g_strfreev(self->mod_allow);
			self->mod_allow = list;
		}
		else
		{
			g_strfreev(self->mod_deny);
			self->mod_deny = list;
		}
		set_status(self, "s saves the ACL");
		break;
	case EDIT_ROOMS:
	{
		g_auto(GStrv) parts = g_strsplit_set(self->ov_edit->str, ", \t", -1);
		GPtrArray *ids = g_ptr_array_new();
		guint i;

		for (i = 0; parts[i] != NULL; i++)
			if (*parts[i] != '\0')
				g_ptr_array_add(ids, g_strdup(parts[i]));
		g_ptr_array_add(ids, NULL);
		g_strfreev(self->mod_rooms);
		self->mod_rooms = (gchar **)g_ptr_array_free(ids, FALSE);
		set_status(self, "J applies the restricted join rule");
		break;
	}
	case EDIT_VERSION:
		g_free(self->mod_version);
		self->mod_version = g_strstrip(g_strdup(self->ov_edit->str));
		g_free(self->ov_confirm);
		self->ov_confirm = g_strdup_printf("Upgrade this room to version %s? Members must join the new room (y/n)",
		                                   self->mod_version);
		break;
	case EDIT_NONE:
	default:
		break;
	}
	self->mod_edit = EDIT_NONE;
	g_string_truncate(self->ov_edit, 0);
}

static void
start_edit(
	LatticeTuiBackend *self,
	EditField          field,
	gchar            **current
){
	g_autofree gchar *text = (current != NULL && current[0] != NULL) ? g_strjoinv(" ", current) : g_strdup("");

	self->mod_edit = field;
	g_string_assign(self->ov_edit, text);
}

gboolean
lattice_tui_moderation_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeRoom *room = open_room(self);
	gboolean enter = (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));

	if (self->mod_edit != EDIT_NONE)
	{
		if (!function_key && ch == 27)
		{
			self->mod_edit = EDIT_NONE;
			g_string_truncate(self->ov_edit, 0);
		}
		else if (enter)
			finish_edit(self);
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, 8192);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (self->ov_confirm != NULL)
	{
		if (!function_key && (ch == 'y' || ch == 'Y') && room != NULL && self->mod_version != NULL)
		{
			set_status(self, "Upgrading\xe2\x80\xa6");
			lattice_room_upgrade_async(room, self->mod_version, NULL, on_upgraded, g_object_ref(self));
		}
		g_clear_pointer(&self->ov_confirm, g_free);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if (function_key || room == NULL)
		return TRUE;
	switch (ch)
	{
	case 'a':
		start_edit(self, EDIT_ALLOW, self->mod_allow);
		break;
	case 'd':
		start_edit(self, EDIT_DENY, self->mod_deny);
		break;
	case 'i':
		self->mod_ip = !self->mod_ip;
		break;
	case 's':
		set_status(self, "Saving the ACL\xe2\x80\xa6");
		lattice_room_set_server_acl_async(room, (const gchar * const *)self->mod_allow,
		                                  (const gchar * const *)self->mod_deny, self->mod_ip, NULL, on_action,
		                                  g_object_ref(self));
		break;
	case 'r':
		start_edit(self, EDIT_ROOMS, self->mod_rooms);
		break;
	case 'k':
		self->mod_knock = !self->mod_knock;
		break;
	case 'J':
		set_status(self, "Applying\xe2\x80\xa6");
		lattice_room_set_restricted_join_async(room, (const gchar * const *)self->mod_rooms, self->mod_knock, NULL,
		                                       on_action, g_object_ref(self));
		break;
	case 'u':
		self->mod_edit = EDIT_VERSION;
		g_string_assign(self->ov_edit, "11");
		break;
	default:
		break;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
