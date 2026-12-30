/* lattice-people.c - people the user already knows, for fields that name one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * "Invite", "New room" and "Start a direct chat" take Matrix ids, which
 * nobody remembers.  This is what they offer instead: the people the
 * account shares a room with (LatticePeopleGatherer orders them), what of
 * them matches the text at the cursor, and what the text becomes when one
 * is chosen.  Everything is local: nothing typed is sent to a server.
 *
 * A field holds one id or several, with commas or spaces between.  A name
 * may have a space in it, so what is being typed starts after the last
 * comma or the last finished id, not after the last space.
 */

#include "lattice.h"
#include "bridge/lattice-event-convert-private.h"
#include "model/lattice-people-private.h"

#include <string.h>

/* a stranger's name is cut to this many characters */
#define PEOPLE_NAME_CHARS (80)

/* ── gathering ───────────────────────────────────────────────────────── */

typedef struct
{
	gchar    *user_id;
	gchar    *name;        /* cleaned, or NULL */
	gchar    *avatar_mxc;
	guint     name_room;   /* size of the room @name is from */
	guint     smallest;    /* size of the smallest room shared */
	guint     shared;      /* rooms shared */
	gint64    activity_ms; /* of the latest direct chat */
	gboolean  direct;
} Person;

struct _LatticePeopleGatherer
{
	gchar      *own_user_id;
	GStrv       ignored;
	GHashTable *people;      /* Person:user_id -> Person */
};

static void
person_free(
	gpointer data
){
	Person *p = data;

	g_free(p->user_id);
	g_free(p->name);
	g_free(p->avatar_mxc);
	g_free(p);
}

/*
 * lattice_people_gatherer_new:
 * @own_user_id: (nullable): the account's own id, never listed
 * @ignored: (nullable) (array zero-terminated=1): ignored users, never listed
 */
LatticePeopleGatherer *
lattice_people_gatherer_new(
	const gchar         *own_user_id,
	const gchar * const *ignored
){
	LatticePeopleGatherer *self = g_new0(LatticePeopleGatherer, 1);

	self->own_user_id = g_strdup(own_user_id);
	self->ignored = g_strdupv((gchar **)ignored);
	self->people = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, person_free);
	return self;
}

void
lattice_people_gatherer_free(
	LatticePeopleGatherer *self
){
	g_free(self->own_user_id);
	g_strfreev(self->ignored);
	g_hash_table_unref(self->people);
	g_free(self);
}

/* the entry of @user_id, made when it is new; NULL for who is never listed */
static Person *
person_of(
	LatticePeopleGatherer *self,
	const gchar           *user_id
){
	Person *p;

	if (user_id == NULL || *user_id == '\0' || g_strcmp0(user_id, self->own_user_id) == 0)
		return NULL;
	p = g_hash_table_lookup(self->people, user_id);
	if (p != NULL)
		return p;
	if (self->ignored != NULL && g_strv_contains((const gchar * const *)self->ignored, user_id))
		return NULL;
	p = g_new0(Person, 1);
	p->user_id = g_strdup(user_id);
	p->name_room = G_MAXUINT;
	p->smallest = G_MAXUINT;
	g_hash_table_insert(self->people, p->user_id, p);
	return p;
}

/*
 * lattice_people_gatherer_add:
 *
 * @user_id is in a room of @room_size people.  A name can differ from
 * room to room: the smallest room's is kept, where people know each other.
 */
void
lattice_people_gatherer_add(
	LatticePeopleGatherer *self,
	const gchar           *user_id,
	const gchar           *display_name,
	const gchar           *avatar_mxc,
	guint                  room_size
){
	Person *p = person_of(self, user_id);

	if (p == NULL)
		return;
	p->shared++;
	p->smallest = MIN(p->smallest, room_size);
	if (display_name != NULL && *display_name != '\0' && (p->name == NULL || room_size < p->name_room))
	{
		g_autofree gchar *name = lattice_convert_clean_line(display_name, PEOPLE_NAME_CHARS);

		if (*name != '\0')
		{
			g_free(p->name);
			p->name = g_steal_pointer(&name);
			p->name_room = room_size;
			g_free(p->avatar_mxc);
			p->avatar_mxc = g_strdup(avatar_mxc);
		}
	}
}

/*
 * lattice_people_gatherer_add_direct:
 *
 * The user has a direct chat with @user_id, last active at @activity_ms.
 */
void
lattice_people_gatherer_add_direct(
	LatticePeopleGatherer *self,
	const gchar           *user_id,
	gint64                 activity_ms
){
	Person *p = person_of(self, user_id);

	if (p == NULL)
		return;
	p->direct = TRUE;
	p->activity_ms = MAX(p->activity_ms, activity_ms);
}

/* Direct chats first, the latest one before the others; then who shares
 * the most rooms; then the smaller room; then by name. */
static gint
compare_people(
	gconstpointer a,
	gconstpointer b
){
	const Person *x = *(const Person * const *)a;
	const Person *y = *(const Person * const *)b;
	gint by_name;

	if (x->direct != y->direct)
		return x->direct ? -1 : 1;
	if (x->activity_ms != y->activity_ms)
		return x->activity_ms > y->activity_ms ? -1 : 1;
	if (x->shared != y->shared)
		return x->shared > y->shared ? -1 : 1;
	if (x->smallest != y->smallest)
		return x->smallest < y->smallest ? -1 : 1;
	by_name = g_utf8_collate(x->name != NULL ? x->name : x->user_id, y->name != NULL ? y->name : y->user_id);
	return by_name != 0 ? by_name : strcmp(x->user_id, y->user_id);
}

/*
 * lattice_people_gatherer_finish:
 *
 * Returns: (transfer full): a #GListModel of #LatticeMember, the likeliest
 *   first, at most %LATTICE_PEOPLE_MAX
 */
GListModel *
lattice_people_gatherer_finish(
	LatticePeopleGatherer *self
){
	GListStore *store = g_list_store_new(LATTICE_TYPE_MEMBER);
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	g_autoptr(GPtrArray) members = g_ptr_array_new_with_free_func(g_object_unref);
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, self->people);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(sorted, value);
	g_ptr_array_sort(sorted, compare_people);
	for (i = 0; i < sorted->len && i < LATTICE_PEOPLE_MAX; i++)
	{
		const Person *p = g_ptr_array_index(sorted, i);

		g_ptr_array_add(members, lattice_member_new(p->user_id, p->name, p->avatar_mxc));
	}
	g_list_store_splice(store, 0, 0, members->pdata, members->len);
	return G_LIST_MODEL(store);
}

/* ── the text of a field ─────────────────────────────────────────────── */

static gboolean
is_space(
	gchar c
){
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* "@name:server", as far as a field can tell; the library checks the rest */
static gboolean
looks_like_id(
	const gchar *text,
	gsize        len
){
	const gchar *colon;

	if (len < 4 || text[0] != '@')
		return FALSE;
	colon = memchr(text, ':', len);
	return colon != NULL && colon > text + 1 && colon < text + len - 1;
}

/* Where the text being typed at byte @at starts: after the last comma or
 * finished id before it, past the spaces. */
static gsize
typed_start(
	const gchar *text,
	gsize        at
){
	gsize start = 0;
	gsize word = 0;
	gsize i;

	for (i = 0; i < at; i++)
	{
		if (text[i] == ',')
			start = word = i + 1;
		else if (is_space(text[i]))
		{
			if (looks_like_id(text + word, i - word))
				start = i + 1;
			word = i + 1;
		}
	}
	while (start < at && is_space(text[start]))
		start++;
	return start;
}

/* the byte a cursor in characters is at; -1 and too far are the end */
static gsize
cursor_byte(
	const gchar *text,
	gint         cursor
){
	if (cursor < 0 || (glong)cursor > g_utf8_strlen(text, -1))
		return strlen(text);
	return (gsize)(g_utf8_offset_to_pointer(text, cursor) - text);
}

/**
 * lattice_people_split:
 * @text: (nullable): what a field holds
 *
 * The ids in a field that takes several, with commas or spaces between.
 * Nothing is checked here: what sends the invitations does.
 *
 * Returns: (transfer full) (array zero-terminated=1): the words
 */
gchar **
lattice_people_split(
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

/**
 * lattice_people_is_complete:
 * @text: what a field holds
 * @cursor: the cursor, in characters; -1 for the end
 *
 * Whether the user typed a whole id at the cursor (or nothing yet).  A
 * frontend then picks no match by itself: Return sends what was typed.
 *
 * Returns: %TRUE when nothing should be highlighted
 */
gboolean
lattice_people_is_complete(
	const gchar *text,
	gint         cursor
){
	gsize at;
	gsize start;

	g_return_val_if_fail(text != NULL, TRUE);
	at = cursor_byte(text, cursor);
	start = typed_start(text, at);
	return start == at || looks_like_id(text + start, at - start);
}

/*
 * lattice_people_rank_internal:
 *
 * 0: a word of @primary starts with the query; 1: @secondary (an id,
 * past its sigil) starts with it; 2: either contains it; -1: no match.
 * @folded_query is case-folded.
 */
gint
lattice_people_rank_internal(
	const gchar *folded_query,
	const gchar *primary,
	const gchar *secondary
){
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	const gchar *p;

	a = (primary != NULL) ? g_utf8_casefold(primary, -1) : g_strdup("");
	b = (secondary != NULL) ? g_utf8_casefold(secondary, -1) : g_strdup("");
	if (*folded_query == '\0')
		return 0;
	for (p = a; p != NULL && *p != '\0'; )
	{
		if (g_str_has_prefix(p, folded_query))
			return 0;
		p = strchr(p, ' ');
		if (p != NULL)
			p++;
	}
	if (g_str_has_prefix(b, folded_query) || (b[0] != '\0' && g_str_has_prefix(b + 1, folded_query)))
		return 1;
	if (strstr(a, folded_query) != NULL || strstr(b, folded_query) != NULL)
		return 2;
	return -1;
}

/* ids nobody has to be asked for: already typed, or in the room */
static GHashTable *
left_out(
	const gchar *text,
	GListModel  *present
){
	GHashTable *out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) typed = lattice_people_split(text);
	guint n = present != NULL ? g_list_model_get_n_items(present) : 0;
	guint i;

	for (i = 0; typed[i] != NULL; i++)
		g_hash_table_add(out, g_strdup(typed[i]));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(present, i);
		LatticeMembership membership = lattice_member_get_membership(member);

		if (membership == LATTICE_MEMBERSHIP_JOIN || membership == LATTICE_MEMBERSHIP_INVITE)
			g_hash_table_add(out, g_strdup(lattice_member_get_user_id(member)));
	}
	return out;
}

/**
 * lattice_people_match:
 * @people: (nullable): a #GListModel of #LatticeMember, the likeliest
 *   first (lattice_app_get_people())
 * @text: what the field holds
 * @cursor: the cursor, in characters; -1 for the end
 * @present: (nullable): a #GListModel of #LatticeMember: the room's
 *   members; who is in it or invited is left out
 * @max_results: the most to return; 0 for %LATTICE_PEOPLE_MAX_MATCHES
 *
 * Whom to offer for what is typed at the cursor (a leading '@' may be
 * left out): a word of the name starts with it, then the id does, then
 * either contains it; within each, in @people's order.  An empty field
 * offers the first of @people; after a comma nothing is offered until a
 * letter is typed.  Who is in the field already is left out.
 *
 * Returns: (transfer full): a #GListModel of #LatticeMember
 */
GListModel *
lattice_people_match(
	GListModel  *people,
	const gchar *text,
	gint         cursor,
	GListModel  *present,
	guint        max_results
){
	GListStore *store;
	g_autoptr(GHashTable) out = NULL;
	g_autofree gchar *query = NULL;
	g_autofree gchar *folded = NULL;
	GPtrArray *buckets[3];
	gsize at;
	gsize start;
	guint n;
	guint i;
	guint b;

	g_return_val_if_fail(people == NULL || G_IS_LIST_MODEL(people), NULL);
	g_return_val_if_fail(text != NULL, NULL);
	g_return_val_if_fail(present == NULL || G_IS_LIST_MODEL(present), NULL);

	store = g_list_store_new(LATTICE_TYPE_MEMBER);
	if (people == NULL)
		return G_LIST_MODEL(store);
	if (max_results == 0)
		max_results = LATTICE_PEOPLE_MAX_MATCHES;
	at = cursor_byte(text, cursor);
	start = typed_start(text, at);
	if (start == at && *text != '\0')
		return G_LIST_MODEL(store);
	query = g_strndup(text + start, at - start);
	folded = g_utf8_casefold(*query == '@' ? query + 1 : query, -1);
	out = left_out(text, present);

	for (b = 0; b < G_N_ELEMENTS(buckets); b++)
		buckets[b] = g_ptr_array_new_with_free_func(g_object_unref);
	n = g_list_model_get_n_items(people);
	/* nothing later can go before a full first bucket */
	for (i = 0; i < n && buckets[0]->len < max_results; i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(people, i);
		const gchar *user_id = lattice_member_get_user_id(member);
		gint rank;

		if (user_id == NULL || g_hash_table_contains(out, user_id))
			continue;
		rank = lattice_people_rank_internal(folded, lattice_member_get_display_name(member), user_id);
		if (rank >= 0 && buckets[rank]->len < max_results)
			g_ptr_array_add(buckets[rank], g_steal_pointer(&member));
	}
	for (b = 0; b < G_N_ELEMENTS(buckets); b++)
	{
		for (i = 0; i < buckets[b]->len && g_list_model_get_n_items(G_LIST_MODEL(store)) < max_results; i++)
			g_list_store_append(store, g_ptr_array_index(buckets[b], i));
		g_ptr_array_unref(buckets[b]);
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_people_apply:
 * @text: what the field holds
 * @cursor: the cursor, in characters; -1 for the end
 * @user_id: who was chosen
 * @many: whether the field takes several ids
 * @new_cursor: (out) (optional): the cursor afterwards, in characters
 *
 * The field's text once somebody was chosen: their id takes the place of
 * what was being typed.  With @many a comma follows, for the next one;
 * without, the id is all the field holds.
 *
 * Returns: (transfer full): the new text
 */
gchar *
lattice_people_apply(
	const gchar *text,
	gint         cursor,
	const gchar *user_id,
	gboolean     many,
	gint        *new_cursor
){
	GString *result;
	gsize at;
	gsize start;
	const gchar *rest;

	g_return_val_if_fail(text != NULL, NULL);
	g_return_val_if_fail(user_id != NULL, NULL);

	if (!many)
	{
		if (new_cursor != NULL)
			*new_cursor = (gint)g_utf8_strlen(user_id, -1);
		return g_strdup(user_id);
	}
	at = cursor_byte(text, cursor);
	start = typed_start(text, at);
	/* the rest of a word the cursor is inside goes with it */
	rest = text + at;
	while (*rest != '\0' && *rest != ',' && !is_space(*rest))
		rest++;
	while (*rest == ',' || is_space(*rest))
		rest++;
	result = g_string_new_len(text, (gssize)start);
	g_string_append(result, user_id);
	g_string_append(result, ", ");
	if (new_cursor != NULL)
		*new_cursor = (gint)g_utf8_strlen(result->str, -1);
	g_string_append(result, rest);
	return g_string_free(result, FALSE);
}
