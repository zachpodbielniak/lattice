/* test-model-completion.c - composer completion and the emoji table
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>
#include <string.h>

/* A member as a membership list would hold it: two string properties. */
#define TEST_TYPE_MEMBER (test_member_get_type())
G_DECLARE_FINAL_TYPE(TestMember, test_member, TEST, MEMBER, GObject)

struct _TestMember
{
	GObject  parent_instance;
	gchar   *user_id;
	gchar   *display_name;
};

G_DEFINE_FINAL_TYPE(TestMember, test_member, G_TYPE_OBJECT)

static void
test_member_finalize(
	GObject *object
){
	TestMember *self;

	self = TEST_MEMBER(object);
	g_free(self->user_id);
	g_free(self->display_name);
	G_OBJECT_CLASS(test_member_parent_class)->finalize(object);
}

static void
test_member_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	TestMember *self;

	self = TEST_MEMBER(object);
	if (prop_id == 1)
		g_value_set_string(value, self->user_id);
	else
		g_value_set_string(value, self->display_name);
}

static void
test_member_class_init(
	TestMemberClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = test_member_finalize;
	object_class->get_property = test_member_get_property;
	g_object_class_install_property(object_class, 1,
	                                g_param_spec_string("user-id", NULL, NULL, NULL, G_PARAM_READABLE));
	g_object_class_install_property(object_class, 2,
	                                g_param_spec_string("display-name", NULL, NULL, NULL, G_PARAM_READABLE));
}

static void
test_member_init(
	TestMember *self
){
}

static void
add_member(
	GListStore  *store,
	const gchar *id,
	const gchar *name
){
	TestMember *m;

	m = g_object_new(TEST_TYPE_MEMBER, NULL);
	m->user_id = g_strdup(id);
	m->display_name = g_strdup(name);
	g_list_store_append(store, m);
	g_object_unref(m);
}

static const gchar *
label_at(
	GListModel *list,
	guint       pos
){
	LatticeCompletionItem *item;

	item = g_list_model_get_item(list, pos);
	g_object_unref(item);
	return lattice_completion_item_get_label(item);
}

/* ── detection ───────────────────────────────────────────────────────── */

static void
check_detect(
	const gchar           *text,
	gint                   cursor,
	LatticeCompletionKind  kind,
	gint                   start,
	const gchar           *query
){
	g_autofree gchar *q = NULL;
	gint s;

	g_assert_cmpint(lattice_composer_completion_detect(text, cursor, &s, &q), ==, kind);
	if (kind == LATTICE_COMPLETION_KIND_NONE)
	{
		g_assert_cmpint(s, ==, -1);
		g_assert_null(q);
		return;
	}
	g_assert_cmpint(s, ==, start);
	g_assert_cmpstr(q, ==, query);
}

static void
test_detect(void)
{
	check_detect("/me", -1, LATTICE_COMPLETION_KIND_COMMAND, 0, "me");
	check_detect("/", -1, LATTICE_COMPLETION_KIND_COMMAND, 0, "");
	check_detect("a /me", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("/usr/bin", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("hello @al world", 9, LATTICE_COMPLETION_KIND_MENTION, 6, "al");
	check_detect("hello @al world", 7, LATTICE_COMPLETION_KIND_MENTION, 6, "");
	check_detect("hello @al world", 15, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("mail a@b", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("(@bo", -1, LATTICE_COMPLETION_KIND_MENTION, 1, "bo");
	check_detect("join #lat", -1, LATTICE_COMPLETION_KIND_ROOM, 5, "lat");
	check_detect("nice :sm", -1, LATTICE_COMPLETION_KIND_EMOJI, 5, "sm");
	check_detect("nice :s", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("at 12:30", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("see http://x", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect(":)", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect(":smile:", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	/* character offsets, not bytes */
	check_detect("h\xc3\xa9llo @\xc3\xa5s more", 9, LATTICE_COMPLETION_KIND_MENTION, 6, "\xc3\xa5s");
	check_detect("\xf0\x9f\x98\x80 :ta", -1, LATTICE_COMPLETION_KIND_EMOJI, 2, "ta");
	check_detect("x\xe2\x80\x83@a", -1, LATTICE_COMPLETION_KIND_MENTION, 2, "a"); /* em space */
	/* hostile input */
	check_detect(NULL, 0, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("\xff@a", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
	check_detect("@a", 999, LATTICE_COMPLETION_KIND_MENTION, 0, "a");
	check_detect("", -1, LATTICE_COMPLETION_KIND_NONE, 0, NULL);
}

static void
test_apply(void)
{
	g_autoptr(LatticeCompletionItem) alice = lattice_completion_item_new(LATTICE_COMPLETION_KIND_MENTION, "Alice",
	                                                                     "@alice:example.org", "@alice:example.org");
	g_autoptr(LatticeCompletionItem) party = lattice_completion_item_new(LATTICE_COMPLETION_KIND_EMOJI,
	                                                                     "\xf0\x9f\x8e\x89", NULL, "\xf0\x9f\x8e\x89");
	gchar *out;
	gint cursor;

	out = lattice_composer_completion_apply("hi @al", -1, alice, &cursor);
	g_assert_cmpstr(out, ==, "hi @alice:example.org ");
	g_assert_cmpint(cursor, ==, 22);
	g_free(out);

	/* in the middle: the rest of the text is kept, no double space */
	out = lattice_composer_completion_apply("hi @al there", 6, alice, &cursor);
	g_assert_cmpstr(out, ==, "hi @alice:example.org there");
	g_assert_cmpint(cursor, ==, 22);
	g_free(out);

	/* unicode before the trigger, cursor counted in characters */
	out = lattice_composer_completion_apply("\xc3\xa9t\xc3\xa9 :tad!", 8, party, &cursor);
	g_assert_cmpstr(out, ==, "\xc3\xa9t\xc3\xa9 \xf0\x9f\x8e\x89 !");
	g_assert_cmpint(cursor, ==, 6);
	g_free(out);

	/* no trigger: unchanged */
	out = lattice_composer_completion_apply("plain", -1, alice, &cursor);
	g_assert_cmpstr(out, ==, "plain");
	g_free(out);
}

/* ── providers ───────────────────────────────────────────────────────── */

static void
test_commands(void)
{
	g_autoptr(LatticeComposerCompletion) c = lattice_composer_completion_new();
	g_autoptr(GListModel) sh = lattice_composer_completion_complete(c, "/sh", -1, 0);
	g_autoptr(GListModel) all = lattice_composer_completion_complete(c, "/", -1, 5);
	g_autoptr(GListModel) none = lattice_composer_completion_complete(c, "x /sh", -1, 0);
	g_autoptr(GListModel) custom = NULL;
	const gchar *names[] = { "weather", "wave", NULL };
	const gchar *descs[] = { "Show the weather", "Wave", NULL };
	LatticeCompletionItem *item;

	/* the name that starts with it first (fuzzy ones after) */
	g_assert_cmpuint(g_list_model_get_n_items(sh), >=, 1);
	item = g_list_model_get_item(sh, 0);
	g_assert_cmpstr(lattice_completion_item_get_replacement(item), ==, "/shrug");
	g_assert_nonnull(lattice_completion_item_get_detail(item));
	g_assert_cmpint(lattice_completion_item_get_kind(item), ==, LATTICE_COMPLETION_KIND_COMMAND);
	g_object_unref(item);
	g_assert_cmpuint(g_list_model_get_n_items(all), ==, 5);
	g_assert_cmpuint(g_list_model_get_n_items(none), ==, 0);

	lattice_composer_completion_set_commands(c, names, descs);
	custom = lattice_composer_completion_complete(c, "/w", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(custom), ==, 2);
	g_assert_cmpstr(label_at(custom, 0), ==, "/weather");
	lattice_composer_completion_set_commands(c, NULL, NULL);

	/* fuzzy: /tick finds venture-tickets and venture-ticket (inside the
	 * name), the closer one first; a prefix still comes before them */
	{
		const gchar *suite[] = { "venture-ticket", "venture-tickets", "tickle", "venture-invoice", NULL };
		const gchar *helps[] = { "One ticket", "Open tickets", "Tickle", "An invoice", NULL };
		g_autoptr(GListModel) tick = NULL;
		g_autoptr(GListModel) vinv = NULL;
		g_autoptr(GListModel) nothing = NULL;
		guint k;
		gboolean found = FALSE;

		lattice_composer_completion_set_commands(c, suite, helps);
		tick = lattice_composer_completion_complete(c, "/tick", -1, 0);
		g_assert_cmpstr(label_at(tick, 0), ==, "/tickle");
		for (k = 0; k < g_list_model_get_n_items(tick); k++)
			found = found || g_strcmp0(label_at(tick, k), "/venture-tickets") == 0;
		g_assert_true(found);
		vinv = lattice_composer_completion_complete(c, "/vinv", -1, 0);
		g_assert_cmpstr(label_at(vinv, 0), ==, "/venture-invoice");
		nothing = lattice_composer_completion_complete(c, "/zzz", -1, 0);
		g_assert_cmpuint(g_list_model_get_n_items(nothing), ==, 0);
		lattice_composer_completion_set_commands(c, NULL, NULL);
	}
}

static void
test_members(void)
{
	g_autoptr(LatticeComposerCompletion) c = lattice_composer_completion_new();
	g_autoptr(GListStore) members = g_list_store_new(TEST_TYPE_MEMBER);
	g_autoptr(GListModel) al = NULL;
	g_autoptr(GListModel) ux = NULL;
	g_autoptr(GListModel) empty = NULL;
	g_autoptr(GListModel) wrong = NULL;
	g_autoptr(GListStore) not_members = g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM);

	add_member(members, "@zed:example.org", "Albert Zed");
	add_member(members, "@alice:example.org", "Wonderland");
	add_member(members, "@bob:example.org", "Bob \xc3\x84lvarez");
	add_member(members, "@carl:example.org", NULL);
	add_member(members, "@kalamari:example.org", "Squid");
	lattice_composer_completion_set_members(c, G_LIST_MODEL(members));

	/* display-name words first, then user ids, then substrings */
	al = lattice_composer_completion_complete(c, "hey @al", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(al), ==, 3);
	g_assert_cmpstr(label_at(al, 0), ==, "Albert Zed");
	g_assert_cmpstr(label_at(al, 1), ==, "Wonderland");
	g_assert_cmpstr(label_at(al, 2), ==, "Squid");

	/* case-folded unicode */
	ux = lattice_composer_completion_complete(c, "@\xc3\xa4lv", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(ux), ==, 1);

	empty = lattice_composer_completion_complete(c, "@", -1, 2);
	g_assert_cmpuint(g_list_model_get_n_items(empty), ==, 2);

	/* objects without the properties are skipped, not crashed on */
	lattice_composer_completion_set_members(c, G_LIST_MODEL(not_members));
	{
		g_autoptr(LatticeCompletionItem) odd = lattice_completion_item_new(LATTICE_COMPLETION_KIND_NONE, "x", NULL, "x");

		g_list_store_append(not_members, odd);
	}
	wrong = lattice_composer_completion_complete(c, "@x", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(wrong), ==, 0);
	lattice_composer_completion_set_members(c, NULL);
}

static void
test_rooms(void)
{
	g_autoptr(LatticeComposerCompletion) c = lattice_composer_completion_new();
	g_autoptr(LatticeRoomListModel) rooms = lattice_room_list_model_new();
	g_autoptr(GListModel) got = NULL;
	g_autoptr(LatticeRoomData) a = lattice_room_data_new("!a", "Lattice Dev");
	g_autoptr(LatticeRoomData) b = lattice_room_data_new("!b", "No alias");
	LatticeCompletionItem *item;
	gchar *out;

	lattice_room_data_set_alias(a, "#lattice:example.org");
	lattice_room_list_model_update_room(rooms, a);
	lattice_room_list_model_update_room(rooms, b);
	lattice_composer_completion_set_rooms(c, G_LIST_MODEL(rooms));
	got = lattice_composer_completion_complete(c, "see #lat", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(got), ==, 1);
	item = g_list_model_get_item(got, 0);
	g_assert_cmpstr(lattice_completion_item_get_replacement(item), ==, "#lattice:example.org");
	out = lattice_composer_completion_apply("see #lat", -1, item, NULL);
	g_assert_cmpstr(out, ==, "see #lattice:example.org ");
	g_free(out);
	g_object_unref(item);
}

/* ── emoji ───────────────────────────────────────────────────────────── */

static void
test_emoji(void)
{
	g_autoptr(LatticeComposerCompletion) c = lattice_composer_completion_new();
	g_autoptr(GListModel) thu = lattice_composer_completion_complete(c, "nice :thu", -1, 0);
	g_autoptr(GListModel) off = NULL;
	g_autoptr(GListModel) word = lattice_emoji_search("tears of joy", 3);
	g_autofree gchar *expanded = lattice_emoji_expand_shortcodes(":smile: hi :nope: :+1::tada: 12:30 ::");
	LatticeCompletionItem *first;

	{
		/* what a reaction is called: skin tones and U+FE0F do not matter */
		static const struct { const gchar *emoji; const gchar *name; } names[] = {
			{ "\xf0\x9f\x91\x8d", ":thumbs_up:" },
			{ "\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd", ":thumbs_up:" },
			{ "\xe2\x9d\xa4\xef\xb8\x8f", ":red_heart:" },
			{ "\xe2\x9d\xa4", ":red_heart:" },
			{ "\xf0\x9f\x87\xba\xf0\x9f\x87\xb8", ":flag_united_states:" },
			{ "\xf0\x9f\x91\x8d\xf0\x9f\x91\x8d", NULL },
			{ "\xf0\x9f\x91\x8d!", NULL },
			{ "\xef\xb8\x8f", NULL },
			{ "\xf0\x9f", NULL },
			{ "+1", NULL },
			{ "", NULL },
			{ NULL, NULL }
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(names); i++)
		{
			g_autofree gchar *name = lattice_emoji_describe(names[i].emoji);

			g_assert_cmpstr(name, ==, names[i].name);
		}
	}
	g_assert_cmpuint(lattice_emoji_get_n_emoji(), >, 1800);
	g_assert_cmpstr(lattice_emoji_lookup("thumbs_up"), ==, "\xf0\x9f\x91\x8d");
	g_assert_cmpstr(lattice_emoji_lookup(":+1:"), ==, "\xf0\x9f\x91\x8d");
	g_assert_cmpstr(lattice_emoji_lookup("grinning_face"), ==, "\xf0\x9f\x98\x80");
	g_assert_cmpstr(lattice_emoji_lookup("flag_united_states"), ==, "\xf0\x9f\x87\xba\xf0\x9f\x87\xb8");
	g_assert_null(lattice_emoji_lookup("thumbs"));
	g_assert_null(lattice_emoji_lookup(""));
	g_assert_null(lattice_emoji_lookup(NULL));

	g_assert_cmpstr(expanded, ==, "\xf0\x9f\x98\x84 hi :nope: \xf0\x9f\x91\x8d\xf0\x9f\x8e\x89 12:30 ::");

	g_assert_cmpuint(g_list_model_get_n_items(thu), >, 0);
	first = g_list_model_get_item(thu, 0);
	g_assert_cmpstr(lattice_completion_item_get_replacement(first), ==, "\xf0\x9f\x91\x8d");
	g_assert_cmpint(lattice_completion_item_get_kind(first), ==, LATTICE_COMPLETION_KIND_EMOJI);
	g_assert_true(g_str_has_prefix(lattice_completion_item_get_detail(first), ":thumbs_up: "));
	g_object_unref(first);
	g_assert_cmpuint(g_list_model_get_n_items(word), >=, 1);
	g_assert_cmpuint(g_list_model_get_n_items(word), <=, 3);

	lattice_composer_completion_set_emoji_enabled(c, FALSE);
	off = lattice_composer_completion_complete(c, "nice :thu", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(off), ==, 0);
	{
		g_autoptr(GListModel) nothing = lattice_emoji_search("", 0);

		g_assert_cmpuint(g_list_model_get_n_items(nothing), ==, 0);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/completion/detect", test_detect);
	g_test_add_func("/completion/apply", test_apply);
	g_test_add_func("/completion/commands", test_commands);
	g_test_add_func("/completion/members", test_members);
	g_test_add_func("/completion/rooms", test_rooms);
	g_test_add_func("/completion/emoji", test_emoji);
	return g_test_run();
}
