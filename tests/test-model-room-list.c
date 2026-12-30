/* test-model-room-list.c - LatticeRoomListModel ordering and filtering
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <string.h>

#include "lattice-test-spy.h"

static void
put(
	LatticeRoomListModel *m,
	const gchar          *id,
	const gchar          *name,
	gint64                activity,
	LatticeRoomFlags      flags,
	guint                 unread
){
	g_autoptr(LatticeRoomData) d = lattice_room_data_new(id, name);

	lattice_room_data_set_activity(d, activity, "last");
	lattice_room_data_set_flags(d, flags);
	lattice_room_data_set_counts(d, unread, 0);
	lattice_room_list_model_update_room(m, d);
}

/* The room ids in display order, joined by spaces. */
static gchar *
order(
	LatticeRoomListModel *m
){
	GString *s;
	guint i;

	s = g_string_new(NULL);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(m)); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(G_LIST_MODEL(m), i);

		if (i > 0)
			g_string_append_c(s, ' ');
		g_string_append(s, lattice_room_list_item_get_room_id(item));
	}
	return g_string_free(s, FALSE);
}

static void
assert_order(
	LatticeRoomListModel *m,
	const gchar          *expected
){
	g_autofree gchar *got = order(m);

	g_assert_cmpstr(got, ==, expected);
}

static void
test_ordering(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	Spy spy;

	spy_init(&spy, G_LIST_MODEL(m));
	put(m, "!a", "Alpha", 100, LATTICE_ROOM_FLAGS_NONE, 0);
	spy_expect(&spy, 0, 0, 1);
	put(m, "!b", "Beta", 300, LATTICE_ROOM_FLAGS_NONE, 0);
	spy_expect(&spy, 0, 0, 1);
	put(m, "!c", "Gamma", 200, LATTICE_ROOM_FLAGS_FAVOURITE, 0);
	put(m, "!d", "Delta", 900, LATTICE_ROOM_FLAGS_LOW_PRIORITY, 0);
	put(m, "!e", "epsilon", 300, LATTICE_ROOM_FLAGS_NONE, 0); /* ties with Beta: by name */
	assert_order(m, "!c !b !e !a !d");
	spy_check(&spy);

	/* new activity moves a room up: removed where it was, inserted where
	 * it goes (two signals, the model consistent after each; one span over
	 * the rows in between would make a list view lose its scroll place) */
	spy.calls = 0;
	put(m, "!a", "Alpha", 1000, LATTICE_ROOM_FLAGS_NONE, 2);
	assert_order(m, "!c !a !b !e !d");
	spy_expect(&spy, 1, 0, 1);
	g_assert_cmpuint(spy.calls, ==, 2);

	/* and down again: the same, the other way */
	spy.calls = 0;
	put(m, "!a", "Alpha", 250, LATTICE_ROOM_FLAGS_NONE, 2);
	assert_order(m, "!c !b !e !a !d");
	spy_expect(&spy, 3, 0, 1);
	g_assert_cmpuint(spy.calls, ==, 2);
	put(m, "!a", "Alpha", 1000, LATTICE_ROOM_FLAGS_NONE, 2);
	assert_order(m, "!c !a !b !e !d");

	/* a count change in place is one row */
	put(m, "!a", "Alpha", 1000, LATTICE_ROOM_FLAGS_NONE, 3);
	spy_expect(&spy, 1, 1, 1);
	/* an identical update reports nothing */
	spy.calls = 0;
	put(m, "!a", "Alpha", 1000, LATTICE_ROOM_FLAGS_NONE, 3);
	g_assert_cmpuint(spy.calls, ==, 0);

	g_assert_cmpuint(lattice_room_list_model_get_total_unread(m), ==, 3);
	g_assert_true(lattice_room_list_model_remove_room(m, "!b"));
	spy_expect(&spy, 2, 1, 0);
	g_assert_false(lattice_room_list_model_remove_room(m, "!b"));
	g_assert_cmpuint(lattice_room_list_model_get_n_rooms(m), ==, 4);
	spy_clear(&spy);
}

static void
on_total(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(*(guint *)user_data)++;
}

/* The total is every room's, and is announced when it changes, also by a
 * room the filters hide. */
static void
test_total_unread(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	guint notifies = 0;
	guint total = 1;

	g_signal_connect(m, "notify::total-unread", G_CALLBACK(on_total), &notifies);
	put(m, "!a", "Alpha", 100, LATTICE_ROOM_FLAGS_NONE, 0);
	g_assert_cmpuint(notifies, ==, 0);
	g_object_get(m, "total-unread", &total, NULL);
	g_assert_cmpuint(total, ==, 0);
	put(m, "!b", "Beta", 200, LATTICE_ROOM_FLAGS_NONE, 2);
	g_assert_cmpuint(notifies, ==, 1);
	lattice_room_list_model_set_filter_text(m, "alpha");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(m)), ==, 1);
	g_assert_cmpuint(notifies, ==, 1);
	put(m, "!b", "Beta", 300, LATTICE_ROOM_FLAGS_NONE, 5);
	g_assert_cmpuint(notifies, ==, 2);
	g_object_get(m, "total-unread", &total, NULL);
	g_assert_cmpuint(total, ==, 5);
	/* other news leaves it alone */
	put(m, "!b", "Beta", 400, LATTICE_ROOM_FLAGS_NONE, 5);
	g_assert_cmpuint(notifies, ==, 2);
	g_assert_true(lattice_room_list_model_remove_room(m, "!b"));
	g_assert_cmpuint(notifies, ==, 3);
	g_object_get(m, "total-unread", &total, NULL);
	g_assert_cmpuint(total, ==, 0);
	/* a space's own count is in no list: "mark all read" could not clear it */
	put(m, "!s", "Space", 500, LATTICE_ROOM_FLAGS_SPACE, 1);
	g_assert_cmpuint(notifies, ==, 3);
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(m), ==, 0);
	put(m, "!s", "Space", 500, LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE, 1);
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(m), ==, 0);
	/* an invitation to a room is a row there */
	put(m, "!i", "Invited", 600, LATTICE_ROOM_FLAGS_INVITE, 1);
	g_assert_cmpuint(lattice_room_list_model_get_total_unread(m), ==, 1);
}

/*
 * Content changes far apart are separate rows, never one span over the
 * rows between them; a move with a content change elsewhere is the move
 * plus that one row.
 */
static void
test_precise_changes(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	Spy spy;

	put(m, "!a", "A", 600, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!b", "B", 500, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!c", "C", 400, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!d", "D", 300, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!e", "E", 200, LATTICE_ROOM_FLAGS_NONE, 0);
	assert_order(m, "!a !b !c !d !e");
	spy_init(&spy, G_LIST_MODEL(m));

	/* the first and the last row change in place */
	put(m, "!a", "A", 600, LATTICE_ROOM_FLAGS_NONE, 1);
	spy_expect(&spy, 0, 1, 1);
	put(m, "!e", "E", 200, LATTICE_ROOM_FLAGS_NONE, 1);
	spy_expect(&spy, 4, 1, 1);

	/* a room from the bottom to the top: two signals, nothing else */
	spy.calls = 0;
	put(m, "!e", "E", 900, LATTICE_ROOM_FLAGS_NONE, 2);
	assert_order(m, "!e !a !b !c !d");
	g_assert_cmpuint(spy.calls, ==, 2);
	spy_expect(&spy, 0, 0, 1);
	spy_check(&spy);
	spy_clear(&spy);
}

/* AI triage's mark: set in place (one row changed), cleared once read */
static void
test_ai_mark(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	LatticeRoomListItem *b;
	Spy spy;

	put(m, "!a", "A", 600, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!b", "B", 500, LATTICE_ROOM_FLAGS_NONE, 3);
	b = lattice_room_list_model_lookup(m, "!b");
	g_assert_null(lattice_room_list_item_get_ai_mark(b));
	spy_init(&spy, G_LIST_MODEL(m));

	g_assert_true(lattice_room_list_model_set_ai_mark(m, "!b", "reply"));
	g_assert_cmpstr(lattice_room_list_item_get_ai_mark(b), ==, "reply");
	spy_expect(&spy, 1, 1, 1);
	/* the same mark again: nothing changes */
	spy.calls = 0;
	g_assert_true(lattice_room_list_model_set_ai_mark(m, "!b", "reply"));
	g_assert_cmpuint(spy.calls, ==, 0);
	/* a room not in the list */
	g_assert_false(lattice_room_list_model_set_ai_mark(m, "!nope", "spam"));
	/* still unread: kept; read: cleared */
	put(m, "!b", "B", 500, LATTICE_ROOM_FLAGS_NONE, 4);
	g_assert_cmpstr(lattice_room_list_item_get_ai_mark(b), ==, "reply");
	put(m, "!b", "B", 500, LATTICE_ROOM_FLAGS_NONE, 0);
	g_assert_null(lattice_room_list_item_get_ai_mark(b));
	/* "" clears too */
	g_assert_true(lattice_room_list_model_set_ai_mark(m, "!a", "spam"));
	g_assert_true(lattice_room_list_model_set_ai_mark(m, "!a", ""));
	g_assert_null(lattice_room_list_item_get_ai_mark(lattice_room_list_model_lookup(m, "!a")));
	spy_clear(&spy);
}

static void
test_filters(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	const gchar *in_space[] = { "!space", NULL };
	Spy spy;

	put(m, "!dm", "Alice", 500, LATTICE_ROOM_FLAGS_DM | LATTICE_ROOM_FLAGS_ENCRYPTED, 1);
	put(m, "!grp", "Gr\xc3\xbcppe", 400, LATTICE_ROOM_FLAGS_NONE, 0);
	put(m, "!fav", "Favourite", 300, LATTICE_ROOM_FLAGS_FAVOURITE, 4);
	put(m, "!inv", "Invited", 200, LATTICE_ROOM_FLAGS_INVITE, 0);
	put(m, "!space", "A Space", 100, LATTICE_ROOM_FLAGS_SPACE, 0);
	{
		g_autoptr(LatticeRoomData) d = lattice_room_data_new("!child", NULL);

		lattice_room_data_set_alias(d, "#child:example.org");
		lattice_room_data_set_spaces(d, in_space);
		lattice_room_data_set_activity(d, 50, NULL);
		lattice_room_list_model_update_room(m, d);
	}
	spy_init(&spy, G_LIST_MODEL(m));

	/* spaces are not rooms in the default view */
	assert_order(m, "!inv !fav !dm !grp !child");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_DMS);
	assert_order(m, "!dm");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_GROUPS);
	assert_order(m, "!inv !fav !grp !child");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_UNREAD);
	assert_order(m, "!fav !dm");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_FAVOURITES);
	assert_order(m, "!fav");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_INVITES);
	assert_order(m, "!inv");
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_SPACES);
	assert_order(m, "!space");
	g_assert_cmpint(lattice_room_list_model_get_filter(m), ==, LATTICE_ROOM_FILTER_SPACES);
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_ALL);

	lattice_room_list_model_set_space(m, "!space");
	assert_order(m, "!child");
	g_assert_cmpstr(lattice_room_list_model_get_space(m), ==, "!space");
	lattice_room_list_model_set_space(m, NULL);

	/* search: case-insensitive over name, alias and id */
	lattice_room_list_model_set_filter_text(m, "GR\xc3\x9cP");
	assert_order(m, "!grp");
	lattice_room_list_model_set_filter_text(m, "child:EXAMPLE");
	assert_order(m, "!child");
	lattice_room_list_model_set_filter_text(m, "!dm");
	assert_order(m, "!dm");
	lattice_room_list_model_set_filter_text(m, "\xff");
	assert_order(m, "");
	lattice_room_list_model_set_filter_text(m, "");
	g_assert_null(lattice_room_list_model_get_filter_text(m));
	assert_order(m, "!inv !fav !dm !grp !child");
	spy_check(&spy);

	/* an update that moves a room out of the filter removes its row */
	lattice_room_list_model_set_filter(m, LATTICE_ROOM_FILTER_UNREAD);
	put(m, "!dm", "Alice", 600, LATTICE_ROOM_FLAGS_DM, 0);
	assert_order(m, "!fav");
	spy_check(&spy);
	spy_clear(&spy);
}

static void
test_items(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	g_autoptr(LatticeRoomData) d = lattice_room_data_new("!r:example.org", "Evil\xe2\x80\xae" "gpj.exe\x1b[2J");
	g_autoptr(LatticeRoomData) copy = NULL;
	LatticeRoomListItem *item;
	gboolean is_dm;
	const gchar *spaces[] = { "!s1", NULL };

	lattice_room_data_set_alias(d, "#r:example.org");
	lattice_room_data_set_details(d, "mxc://example.org/av", "topic\nline");
	lattice_room_data_set_activity(d, 42, "hello\x07");
	lattice_room_data_set_counts(d, 5, 2);
	lattice_room_data_set_flags(d, LATTICE_ROOM_FLAGS_DM);
	lattice_room_data_set_spaces(d, spaces);
	copy = lattice_room_data_copy(d);
	lattice_room_list_model_update_room(m, copy);

	item = lattice_room_list_model_lookup(m, "!r:example.org");
	g_assert_nonnull(item);
	g_assert_cmpstr(lattice_room_list_item_get_name(item), ==, "Evilgpj.exe[2J");
	g_assert_cmpstr(lattice_room_list_item_get_canonical_alias(item), ==, "#r:example.org");
	g_assert_cmpstr(lattice_room_list_item_get_avatar_mxc(item), ==, "mxc://example.org/av");
	g_assert_cmpstr(lattice_room_list_item_get_topic(item), ==, "topic\nline");
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), ==, "hello");
	g_assert_cmpint(lattice_room_list_item_get_last_activity(item), ==, 42);
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(item), ==, 5);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(item), ==, 2);
	g_assert_cmpuint(lattice_room_list_item_get_flags(item), ==, LATTICE_ROOM_FLAGS_DM);
	g_assert_true(lattice_room_list_item_in_space(item, "!s1"));
	g_assert_false(lattice_room_list_item_in_space(item, "!s2"));
	g_object_get(item, "is-dm", &is_dm, NULL);
	g_assert_true(is_dm);
	g_assert_null(lattice_room_list_model_lookup(m, "!missing"));

	/* name falls back to the alias, then the id */
	{
		g_autoptr(LatticeRoomData) a = lattice_room_data_new("!x", "");
		g_autoptr(LatticeRoomData) b = lattice_room_data_new("!y", NULL);

		lattice_room_data_set_alias(a, "#alias:x");
		lattice_room_list_model_update_room(m, a);
		lattice_room_list_model_update_room(m, b);
		g_assert_cmpstr(lattice_room_list_item_get_name(lattice_room_list_model_lookup(m, "!x")), ==, "#alias:x");
		g_assert_cmpstr(lattice_room_list_item_get_name(lattice_room_list_model_lookup(m, "!y")), ==, "!y");
	}
}

static void
on_flags(
	GObject    *item,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	/* the listener reads them from the item: the new ones by now */
	*(LatticeTrustLevel *)user_data = lattice_room_flags_get_trust(lattice_room_list_item_get_flags(LATTICE_ROOM_LIST_ITEM(item)));
}

/* An open room's header follows its shield by "notify::flags": without it a
 * room opened before everybody was verified kept the amber lock. */
static void
test_flags_notify(void)
{
	g_autoptr(LatticeRoomListModel) m = lattice_room_list_model_new();
	LatticeRoomListItem *item;
	LatticeTrustLevel told = LATTICE_TRUST_LEVEL_NONE;

	put(m, "!a", "Alpha", 100, LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_UNVERIFIED, 0);
	item = lattice_room_list_model_lookup(m, "!a");
	g_signal_connect(item, "notify::flags", G_CALLBACK(on_flags), &told);
	put(m, "!a", "Alpha", 100, LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_VERIFIED, 0);
	g_assert_cmpint(told, ==, LATTICE_TRUST_LEVEL_VERIFIED);
	put(m, "!a", "Alpha", 100, LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_IDENTITY_CHANGED, 0);
	g_assert_cmpint(told, ==, LATTICE_TRUST_LEVEL_IDENTITY_CHANGED);
	/* something else changed: nothing is said of the flags */
	told = LATTICE_TRUST_LEVEL_NONE;
	put(m, "!a", "Alpha", 200, LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_IDENTITY_CHANGED, 1);
	g_assert_cmpint(told, ==, LATTICE_TRUST_LEVEL_NONE);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/room-list/ordering", test_ordering);
	g_test_add_func("/room-list/total-unread", test_total_unread);
	g_test_add_func("/room-list/precise-changes", test_precise_changes);
	g_test_add_func("/room-list/filters", test_filters);
	g_test_add_func("/room-list/ai-mark", test_ai_mark);
	g_test_add_func("/room-list/items", test_items);
	g_test_add_func("/room-list/flags-notify", test_flags_notify);
	return g_test_run();
}
