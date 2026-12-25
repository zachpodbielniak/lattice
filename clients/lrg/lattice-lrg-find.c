/* lattice-lrg-find.c - finding, joining and making rooms; the space browser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   directory   the public rooms of the user's homeserver, a page at a time
 *   preview     what a room is, before joining or asking to join it; an
 *               invitation is the same page with other buttons
 *   new         a room, a space, a direct chat
 *   space       what is in a space, joined or not; adding and removing
 *
 * Every name, topic and count here is a stranger's: they are only ever a
 * row's plain text, and a picture is only ever an mxc:// one.  A room that
 * is joined or made opens once the room list has it (lattice_lrg_wait_for_room()).
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* How many rooms a page of the directory or of a space asks for. */
#define PAGE_ROOMS (50)

/* The signed-in account, or NULL with a word about it. */
static LatticeAccount *
signed_in(
	LatticeLrgBackend *self,
	LatticeLrgForm    *form
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);

	if (account != NULL && lattice_account_get_signed_in(account))
		return account;
	if (form != NULL)
		lattice_lrg_form_say(form, lattice_app_get_demo(self->app) ? "The offline demo has no server to ask" : "Sign in first");
	else
		lattice_lrg_set_status(self, lattice_app_get_demo(self->app) ? "The offline demo has no server to ask"
		                                                             : "Sign in first");
	return NULL;
}

/* Opens @room_id, now or once the room list has it as a room one is in. */
void
lattice_lrg_open_when_there(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, room_id);
	g_autofree gchar *id = g_strdup(room_id);

	lattice_lrg_close_forms(self);
	if (item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) == 0)
	{
		lattice_lrg_open_room(self, id);
		return;
	}
	lattice_lrg_wait_for_room(self, id, NULL);
	lattice_lrg_set_status(self, "Waiting for the room\xe2\x80\xa6");
}

/* A room was joined or made. */
static void
on_room(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);

	if (room_id == NULL)
	{
		lattice_lrg_form_say(form, error->message);
		lattice_lrg_form_update(form);
	}
	/* the page was put away meanwhile: the user is doing something else */
	else if (!form->closed)
		lattice_lrg_open_when_there(form->self, room_id);
	lattice_lrg_form_unref(form);
}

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

/* ── what a room is, before joining it ────────────────────────────────── */

typedef struct
{
	gchar              *target;    /* an address or an id */
	gchar              *room_id;   /* of an invitation, or NULL */
	LatticeRoomPreview *preview;   /* NULL until it came, or without one */
	gchar              *trouble;   /* why there is none */
	gchar              *reason;
	gboolean            busy;
} Preview;

static void
preview_free(
	gpointer data
){
	Preview *p = data;

	g_free(p->target);
	g_free(p->room_id);
	g_clear_object(&p->preview);
	g_free(p->trouble);
	g_free(p->reason);
	g_free(p);
}

static void
preview_fill(
	LatticeLrgForm *form
){
	Preview *p = form->data;
	LatticeLrgFormRow *row;

	if (p->preview != NULL)
	{
		g_autofree gchar *line = lattice_room_preview_describe(p->preview);
		const gchar *name = lattice_room_preview_get_name(p->preview);
		const gchar *mxc = lattice_room_preview_get_avatar_mxc(p->preview);
		const gchar *topic = lattice_room_preview_get_topic(p->preview);

		if (name == NULL)
			name = lattice_room_preview_get_canonical_alias(p->preview);
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "who", name != NULL ? name : p->target, line, NULL);
		row->mxc = g_strdup(mxc != NULL ? mxc : "");
		if (topic != NULL)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, topic, NULL);
	}
	else
	{
		g_autofree gchar *text = p->trouble != NULL ? g_strdup_printf("No preview of this room: %s", p->trouble)
		                                            : g_strdup("Asking what this room is\xe2\x80\xa6");

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, p->target, NULL);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, text, NULL);
	}
	if (p->room_id != NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "You were invited to this room.", NULL);
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "accept", "Accept the invitation", NULL,
		                     "Accept")->enabled = !p->busy;
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "decline", "Decline it", NULL, "Decline");
		row->danger = TRUE;
		row->enabled = !p->busy;
		return;
	}
	if (p->preview != NULL && lattice_room_preview_get_membership(p->preview) == LATTICE_MEMBERSHIP_JOIN)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "open", "You are in this room", NULL, "Open");
	else if (p->preview != NULL && lattice_room_preview_get_can_knock(p->preview))
	{
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "reason", "Why you want to join",
		                     "For its moderators; may stay empty.", p->reason)->draft = TRUE;
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "knock", "Ask to join", "A moderator lets you in.",
		                     "Ask")->enabled = !p->busy;
	}
	else if (p->preview != NULL || p->trouble != NULL)
	{
		gboolean open = p->preview != NULL && lattice_room_preview_get_can_join(p->preview);

		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "join", open ? "Join this room" : "Join it anyway",
		                     open ? NULL : "It may refuse.", open ? "Join" : "Try to join")->enabled = !p->busy;
	}
}

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Preview *p = form->data;
	g_autoptr(GError) error = NULL;

	p->preview = lattice_app_preview_room_finish(LATTICE_APP(source), result, &error);
	if (p->preview == NULL)
		p->trouble = g_strdup(error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_knocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);

	if (room_id == NULL)
	{
		((Preview *)form->data)->busy = FALSE;
		lattice_lrg_form_say(form, error->message);
	}
	else
		lattice_lrg_form_say(form, "Asked; a moderator will let you in");
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;

	((Preview *)form->data)->busy = FALSE;
	on_room(source, result, form);
}

static void
on_accepted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Preview *p = form->data;
	g_autoptr(GError) error = NULL;

	p->busy = FALSE;
	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
	{
		lattice_lrg_form_say(form, error->message);
		lattice_lrg_form_update(form);
	}
	else if (!form->closed)
		lattice_lrg_open_when_there(form->self, p->room_id);
	lattice_lrg_form_unref(form);
}

static void
on_declined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	((Preview *)form->data)->busy = FALSE;
	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
	{
		lattice_lrg_form_say(form, error->message);
		lattice_lrg_form_update(form);
	}
	else if (!form->closed)
		lattice_lrg_close_form(form);
	lattice_lrg_form_unref(form);
}

static void
preview_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Preview *p = form->data;

	if (strcmp(id, "reason") == 0)
	{
		g_free(p->reason);
		p->reason = g_strdup(value);
	}
	lattice_lrg_form_update(form);
}

static void
preview_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Preview *p = form->data;
	LatticeAccount *account;

	if (strcmp(id, "who") == 0 || p->busy)
		return;
	if (strcmp(id, "open") == 0)
	{
		lattice_lrg_open_when_there(self, lattice_room_preview_get_room_id(p->preview));
		return;
	}
	if (p->room_id != NULL)
	{
		LatticeRoom *room = lattice_app_get_room(self->app, p->room_id);

		if (room == NULL)
		{
			lattice_lrg_form_say(form, "The invitation is gone");
			return;
		}
		p->busy = TRUE;
		if (strcmp(id, "accept") == 0)
			lattice_room_accept_invite_async(room, NULL, on_accepted, lattice_lrg_form_ref(form));
		else
			lattice_room_decline_invite_async(room, NULL, on_declined, lattice_lrg_form_ref(form));
	}
	else if ((account = signed_in(self, form)) != NULL)
	{
		p->busy = TRUE;
		if (strcmp(id, "knock") == 0)
			lattice_account_knock_room_async(account, p->target, p->reason != NULL && *p->reason != '\0' ? p->reason : NULL,
			                                 NULL, NULL, on_knocked, lattice_lrg_form_ref(form));
		else
			lattice_account_join_room_async(account, p->target, NULL, on_joined, lattice_lrg_form_ref(form));
	}
	lattice_lrg_form_update(form);
}

static const LatticeLrgFormFuncs preview_funcs = {
	.name = "preview", .fill = preview_fill, .set = preview_set, .act = preview_act
};

static void
show_preview(
	LatticeLrgBackend *self,
	const gchar       *target,
	const gchar       *invited_to,
	const gchar       *title
){
	Preview *p = g_new0(Preview, 1);
	LatticeLrgForm *form;

	p->target = g_strstrip(g_strdup(target));
	p->room_id = g_strdup(invited_to);
	form = lattice_lrg_open_form(self, &preview_funcs, title, p, preview_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	lattice_app_preview_room_async(self->app, p->target, form->cancel, on_preview, lattice_lrg_form_ref(form));
}

/* What @target (an address or an id) is, and how to get in. */
void
lattice_lrg_open_preview(
	LatticeLrgBackend *self,
	const gchar       *target
){
	show_preview(self, target, NULL, "A room");
}

/* The invitation to @room_id. */
void
lattice_lrg_open_invitation(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	LatticeLrgForm *top = lattice_lrg_form_top(self);

	/* the daemon may ask for the same one again */
	if (top != NULL && top->funcs == &preview_funcs && g_strcmp0(((Preview *)top->data)->room_id, room_id) == 0)
		return;
	show_preview(self, room_id, room_id, "An invitation");
}

/* ── the directory ────────────────────────────────────────────────────── */

typedef struct
{
	gchar        *term;
	gchar        *next;       /* another page, or NULL */
	GPtrArray    *rooms;      /* LatticePublicRoom */
	GCancellable *cancel;     /* the search under way */
	gboolean      busy;
	gboolean      asked;
} Directory;

static void
directory_free(
	gpointer data
){
	Directory *d = data;

	g_cancellable_cancel(d->cancel);
	g_object_unref(d->cancel);
	g_ptr_array_unref(d->rooms);
	g_free(d->term);
	g_free(d->next);
	g_free(d);
}

static void
directory_fill(
	LatticeLrgForm *form
){
	Directory *d = form->data;
	guint i;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "term", "Search public rooms",
	                           "The ones your homeserver lists.", d->term);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "address", "Or go to an address", "#room:server", NULL);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL,
	                           d->busy ? "Searching\xe2\x80\xa6" : d->rooms->len == 0 && d->asked ? "No rooms found" : "Rooms", NULL);
	for (i = 0; i < d->rooms->len; i++)
	{
		LatticePublicRoom *room = g_ptr_array_index(d->rooms, i);
		const gchar *alias = lattice_public_room_get_canonical_alias(room);
		const gchar *name = lattice_public_room_get_name(room);
		const gchar *topic = lattice_public_room_get_topic(room);
		const gchar *mxc = lattice_public_room_get_avatar_mxc(room);
		g_autofree gchar *id = g_strdup_printf("room:%u", i);
		g_autofree gchar *count = g_strdup_printf("%u", lattice_public_room_get_member_count(room));
		LatticeLrgFormRow *row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id,
		                                              name != NULL ? name : alias != NULL ? alias : lattice_public_room_get_room_id(room),
		                                              topic != NULL ? topic : alias, count);

		row->mxc = g_strdup(mxc != NULL ? mxc : "");
	}
	if (d->next != NULL)
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "more", "There are more", NULL, "More")->enabled = !d->busy;
}

static void
on_directory(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Directory *d = form->data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;
	g_autoptr(GListModel) rooms = lattice_account_query_directory_finish(LATTICE_ACCOUNT(source), result, &next, &error);
	guint i;

	/* a newer search took its place */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		lattice_lrg_form_unref(form);
		return;
	}
	d->busy = FALSE;
	if (rooms == NULL)
		lattice_lrg_form_say(form, error->message);
	else
	{
		d->asked = TRUE;
		for (i = 0; i < g_list_model_get_n_items(rooms); i++)
			g_ptr_array_add(d->rooms, g_list_model_get_item(rooms, i));
		g_free(d->next);
		d->next = g_steal_pointer(&next);
	}
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
directory_ask(
	LatticeLrgForm *form,
	gboolean        more
){
	Directory *d = form->data;
	LatticeAccount *account = signed_in(form->self, form);

	if (account == NULL)
		return;
	if (!more)
	{
		g_cancellable_cancel(d->cancel);
		g_object_unref(d->cancel);
		d->cancel = g_cancellable_new();
		g_ptr_array_set_size(d->rooms, 0);
		g_clear_pointer(&d->next, g_free);
	}
	d->busy = TRUE;
	lattice_account_query_directory_async(account, NULL, *d->term != '\0' ? d->term : NULL, PAGE_ROOMS, more ? d->next : NULL,
	                                      d->cancel, on_directory, lattice_lrg_form_ref(form));
	lattice_lrg_form_update(form);
}

static void
directory_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Directory *d = form->data;

	if (strcmp(id, "address") == 0)
	{
		if (*value != '\0')
			lattice_lrg_open_preview(form->self, value);
		return;
	}
	g_free(d->term);
	d->term = g_strstrip(g_strdup(value));
	directory_ask(form, FALSE);
}

static void
directory_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Directory *d = form->data;

	if (strcmp(id, "more") == 0 && !d->busy)
		directory_ask(form, TRUE);
	else if (g_str_has_prefix(id, "room:"))
	{
		guint i = (guint)g_ascii_strtoull(id + 5, NULL, 10);

		if (i < d->rooms->len)
		{
			LatticePublicRoom *room = g_ptr_array_index(d->rooms, i);
			const gchar *alias = lattice_public_room_get_canonical_alias(room);

			/* an address also says which server to ask */
			lattice_lrg_open_preview(form->self, alias != NULL ? alias : lattice_public_room_get_room_id(room));
		}
	}
}

static const LatticeLrgFormFuncs directory_funcs = {
	.name = "directory", .fill = directory_fill, .set = directory_set, .act = directory_act
};

void
lattice_lrg_open_directory(
	LatticeLrgBackend *self,
	const gchar       *term
){
	Directory *d = g_new0(Directory, 1);
	LatticeLrgForm *form;

	d->term = g_strstrip(g_strdup(term != NULL ? term : ""));
	d->rooms = g_ptr_array_new_with_free_func(g_object_unref);
	d->cancel = g_cancellable_new();
	form = lattice_lrg_open_form(self, &directory_funcs, "Public rooms", d, directory_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	directory_ask(form, FALSE);
}

/* ── a new room, space or chat ────────────────────────────────────────── */

typedef struct
{
	LatticeLrgNew  kind;
	gchar         *name;
	gchar         *topic;
	gchar         *people;
	gboolean       everybody;    /* public */
	gboolean       encrypted;
	gboolean       busy;
	GHashTable    *rooms;        /* ids put into a new space */
} New;

static void
new_free(
	gpointer data
){
	New *n = data;

	g_free(n->name);
	g_free(n->topic);
	g_free(n->people);
	g_hash_table_unref(n->rooms);
	g_free(n);
}

static void
new_fill(
	LatticeLrgForm *form
){
	New *n = form->data;
	guint i;

	if (n->kind == LATTICE_LRG_NEW_CHAT)
	{
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "people", "With whom", "An id: @name:server",
		                     n->people)->draft = TRUE;
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "make", "Start an encrypted chat", NULL,
		                     "Start")->enabled = !n->busy;
		return;
	}
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "name", "Name", NULL, n->name)->draft = TRUE;
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "topic", "Topic", NULL, n->topic)->draft = TRUE;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "public", "Public", "Anyone can find and join it.",
	                           n->everybody ? "true" : "false");
	if (n->kind == LATTICE_LRG_NEW_ROOM)
	{
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "encrypted", "End-to-end encryption",
		                           "Recommended; it cannot be turned off later.", n->encrypted ? "true" : "false");
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "people", "Invite",
		                     "Ids, with commas between: @name:server", n->people)->draft = TRUE;
	}
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "make",
	                     n->kind == LATTICE_LRG_NEW_ROOM ? "Make the room" : "Make the space", NULL, "Create")->enabled = !n->busy;
	if (n->kind == LATTICE_LRG_NEW_SPACE)
	{
		/* all of them, not only those the room list shows just now */
		g_autoptr(GListModel) all = lattice_room_list_model_list_rooms(form->self->rooms);

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Rooms to put in it", "More can come later.");
		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(all, i);
			const gchar *room_id = lattice_room_list_item_get_room_id(item);
			g_autofree gchar *id = g_strconcat("in:", room_id, NULL);

			if ((lattice_room_list_item_get_flags(item) &
			     (LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_SMART_FOLDER)) == 0)
				(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, id, lattice_room_list_item_get_name(item),
				                           NULL, g_hash_table_contains(n->rooms, room_id) ? "true" : "false");
		}
	}
}

static void
new_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	New *n = form->data;
	gboolean on = strcmp(value, "true") == 0;
	gchar **text = strcmp(id, "name") == 0 ? &n->name : strcmp(id, "topic") == 0 ? &n->topic
	               : strcmp(id, "people") == 0 ? &n->people : NULL;

	if (text != NULL)
	{
		g_free(*text);
		*text = g_strstrip(g_strdup(value));
	}
	else if (strcmp(id, "public") == 0)
	{
		n->everybody = on;
		/* a room anybody may read gains nothing from it */
		if (n->kind == LATTICE_LRG_NEW_ROOM)
			n->encrypted = !on;
	}
	else if (strcmp(id, "encrypted") == 0)
		n->encrypted = on;
	else if (g_str_has_prefix(id, "in:"))
	{
		if (on)
			g_hash_table_add(n->rooms, g_strdup(id + 3));
		else
			g_hash_table_remove(n->rooms, id + 3);
	}
	lattice_lrg_form_update(form);
}

static void
on_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;

	((New *)form->data)->busy = FALSE;
	on_room(source, result, form);
}

static void
new_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	New *n = form->data;
	LatticeAccount *account;
	const gchar *name = n->name != NULL && *n->name != '\0' ? n->name : NULL;
	const gchar *topic = n->topic != NULL && *n->topic != '\0' ? n->topic : NULL;

	if (strcmp(id, "make") != 0 || n->busy || (account = signed_in(form->self, form)) == NULL)
		return;
	/* the library checks the ids and names before anything is asked of the server */
	if (n->kind == LATTICE_LRG_NEW_CHAT)
	{
		if (n->people == NULL || *n->people == '\0')
		{
			lattice_lrg_form_say(form, "Type whom to talk to first");
			return;
		}
		n->busy = TRUE;
		lattice_account_create_dm_async(account, n->people, TRUE, NULL, on_made, lattice_lrg_form_ref(form));
	}
	else if (n->kind == LATTICE_LRG_NEW_ROOM)
	{
		g_auto(GStrv) people = split_ids(n->people);

		n->busy = TRUE;
		lattice_account_create_room_async(account, name, topic, n->everybody, n->encrypted, (const gchar * const *)people, NULL,
		                                  on_made, lattice_lrg_form_ref(form));
	}
	else
	{
		g_autofree const gchar **rooms = (const gchar **)g_hash_table_get_keys_as_array(n->rooms, NULL);

		n->busy = TRUE;
		lattice_account_create_space_async(account, n->name != NULL ? n->name : "", topic, n->everybody, rooms, NULL, on_made,
		                                   lattice_lrg_form_ref(form));
	}
	lattice_lrg_form_update(form);
}

static const LatticeLrgFormFuncs new_funcs = {
	.name = "new", .fill = new_fill, .set = new_set, .act = new_act
};

void
lattice_lrg_open_new(
	LatticeLrgBackend *self,
	LatticeLrgNew      kind
){
	static const gchar *titles[] = { "New room", "New space", "New chat" };
	New *n = g_new0(New, 1);
	LatticeLrgForm *form;

	n->kind = kind;
	n->encrypted = TRUE;
	n->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	form = lattice_lrg_open_form(self, &new_funcs, titles[kind], n, new_free);
	if (form != NULL)
		form->small = kind != LATTICE_LRG_NEW_SPACE;
}

/* ── what is in a space ───────────────────────────────────────────────── */

typedef struct
{
	gchar     *space_id;
	GPtrArray *children;    /* LatticeSpaceChild */
	gchar     *next;
	gboolean   busy;
	gboolean   asked;
} Space;

static void
space_free(
	gpointer data
){
	Space *s = data;

	g_free(s->space_id);
	g_free(s->next);
	g_ptr_array_unref(s->children);
	g_free(s);
}

/* The space when the user may change what is in it. */
static LatticeRoom *
managed(
	LatticeLrgForm *form
){
	Space *s = form->data;
	LatticeRoom *room = lattice_app_get_room(form->self->app, s->space_id);

	return room != NULL && lattice_room_get_ready(room) && lattice_app_get_active_account(form->self->app) != NULL &&
	       lattice_room_can(room, LATTICE_ROOM_PERMISSION_MANAGE_SPACE) ? room : NULL;
}

static void
space_fill(
	LatticeLrgForm *form
){
	Space *s = form->data;
	LatticeRoom *room = managed(form);
	LatticeLrgFormRow *row;
	guint i;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "rooms", NULL,
	                           s->busy ? "Asking for its rooms\xe2\x80\xa6" : s->children->len == 0 && s->asked
	                           ? "This space has no rooms yet" : "Rooms", NULL);
	for (i = 0; i < s->children->len; i++)
	{
		LatticeSpaceChild *child = g_ptr_array_index(s->children, i);
		const gchar *name = lattice_space_child_get_name(child);
		const gchar *mxc = lattice_space_child_get_avatar_mxc(child);
		g_autofree gchar *what = lattice_space_child_describe(child);
		g_autofree gchar *id = g_strdup_printf("child:%u", i);

		if (name == NULL)
			name = lattice_space_child_get_canonical_alias(child);
		if (name == NULL)
			name = lattice_space_child_get_room_id(child);
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, "rooms", id, name, what,
		                           lattice_space_child_get_joined(child) ? "open" : "join");
		row->mxc = g_strdup(mxc != NULL ? mxc : "");
	}
	if (s->next != NULL)
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "rooms", "more", "There are more", NULL,
		                     "More")->enabled = !s->busy;
	if (room == NULL)
		return;
	lattice_lrg_form_section(form, "rooms", "Rooms");
	lattice_lrg_form_section(form, "manage", "Manage");
	{
		g_auto(GStrv) have = lattice_room_get_space_children(room);
		g_autoptr(GListModel) all = lattice_room_list_model_list_rooms(form->self->rooms);
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) names = g_strv_builder_new();

		g_strv_builder_add(ids, "");
		g_strv_builder_add(names, "Choose a room");
		for (i = 0; i < g_list_model_get_n_items(all); i++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(all, i);
			const gchar *id = lattice_room_list_item_get_room_id(item);

			if ((lattice_room_list_item_get_flags(item) & (LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_DM)) != 0 ||
			    strcmp(id, s->space_id) == 0 || (have != NULL && g_strv_contains((const gchar * const *)have, id)))
				continue;
			g_strv_builder_add(ids, id);
			g_strv_builder_add(names, lattice_room_list_item_get_name(item));
		}
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, "manage", "add", "Put a room in", NULL, "");
		row->picks = TRUE;
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(names);
	}
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "manage", NULL, "Take a room out",
	                           "The room itself stays, and so does everybody in it.");
	for (i = 0; i < s->children->len; i++)
	{
		LatticeSpaceChild *child = g_ptr_array_index(s->children, i);
		const gchar *name = lattice_space_child_get_name(child);
		g_autofree gchar *id = g_strconcat("remove:", lattice_space_child_get_room_id(child), NULL);

		if (g_strcmp0(lattice_space_child_get_parent_id(child), s->space_id) != 0)
			continue;
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "manage", id,
		                           name != NULL ? name : lattice_space_child_get_room_id(child), NULL, "Take out");
		row->danger = TRUE;
	}
}

static void
on_hierarchy(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Space *s = form->data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;
	g_autoptr(GListModel) children = lattice_app_get_space_hierarchy_finish(LATTICE_APP(source), result, &next, &error);
	guint i;

	s->busy = FALSE;
	if (children == NULL)
		lattice_lrg_form_say(form, error->message);
	else
	{
		s->asked = TRUE;
		for (i = 0; i < g_list_model_get_n_items(children); i++)
			g_ptr_array_add(s->children, g_list_model_get_item(children, i));
		g_free(s->next);
		s->next = g_steal_pointer(&next);
	}
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
space_ask(
	LatticeLrgForm *form,
	gboolean        more
){
	Space *s = form->data;

	if (s->busy)
		return;
	if (!more)
	{
		g_ptr_array_set_size(s->children, 0);
		g_clear_pointer(&s->next, g_free);
	}
	s->busy = TRUE;
	lattice_app_get_space_hierarchy_async(form->self->app, s->space_id, more ? s->next : NULL, PAGE_ROOMS, form->cancel,
	                                      on_hierarchy, lattice_lrg_form_ref(form));
	lattice_lrg_form_update(form);
}

static void
on_space_changed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else
	{
		lattice_lrg_form_say(form, "Done");
		if (!form->closed)
			space_ask(form, FALSE);
	}
	lattice_lrg_form_unref(form);
}

static void
space_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeRoom *room = managed(form);

	if (strcmp(id, "add") == 0 && *value != '\0' && room != NULL)
		lattice_room_add_space_child_async(room, value, NULL, FALSE, NULL, on_space_changed, lattice_lrg_form_ref(form));
	lattice_lrg_form_update(form);
}

static void
space_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Space *s = form->data;
	LatticeSpaceChild *child;
	LatticeAccount *account;
	LatticeRoom *room;
	guint i;

	if (strcmp(id, "more") == 0)
	{
		space_ask(form, TRUE);
		return;
	}
	if (g_str_has_prefix(id, "remove:"))
	{
		if ((room = managed(form)) != NULL)
			lattice_room_remove_space_child_async(room, id + 7, NULL, on_space_changed, lattice_lrg_form_ref(form));
		return;
	}
	i = (guint)g_ascii_strtoull(id + 6, NULL, 10);
	if (i >= s->children->len)
		return;
	child = g_ptr_array_index(s->children, i);
	if (lattice_space_child_get_joined(child))
	{
		if (lattice_space_child_get_is_space(child))
			lattice_lrg_open_space(self, lattice_space_child_get_room_id(child));
		else
			lattice_lrg_open_when_there(self, lattice_space_child_get_room_id(child));
	}
	else if ((account = signed_in(self, form)) != NULL)
	{
		lattice_lrg_form_say(form, "Joining\xe2\x80\xa6");
		lattice_account_join_room_via_async(account, lattice_space_child_get_room_id(child), lattice_space_child_get_via(child),
		                                    NULL, on_room, lattice_lrg_form_ref(form));
	}
}

static const LatticeLrgFormFuncs space_funcs = {
	.name = "space", .fill = space_fill, .set = space_set, .act = space_act
};

/* The rooms of a space, joined or not. */
void
lattice_lrg_open_space(
	LatticeLrgBackend *self,
	const gchar       *space_id
){
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, space_id);
	Space *s = g_new0(Space, 1);
	LatticeLrgForm *form;

	s->space_id = g_strdup(space_id);
	s->children = g_ptr_array_new_with_free_func(g_object_unref);
	form = lattice_lrg_open_form(self, &space_funcs, item != NULL ? lattice_room_list_item_get_name(item) : "Space", s, space_free);
	if (form != NULL)
		space_ask(form, FALSE);
}
