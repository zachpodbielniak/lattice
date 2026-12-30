/* test-lrg-models.c - the libregnum frontend's decisions, without libregnum
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The model files of clients/lrg hold what the frontend decides: colours that stay
 * readable, the rows of the room list, key names, what a message row
 * shows.  They include no libregnum header, so this runs in every build.
 */

#include <lattice.h>
#include <string.h>

#include "lattice-lrg-look-model.c"
#include "lattice-lrg-sidebar-model.c"
#include "lattice-lrg-frame-model.c"
#include "lattice-lrg-keys-model.c"
#include "lattice-lrg-timeline-model.c"
#include "lattice-lrg-picture-model.c"
#include "lattice-lrg-picker-model.c"
#include "lattice-lrg-form-model.c"
#include "lattice-lrg-room-model.c"
#include "lattice-lrg-pane-model.c"
#include "lattice-lrg-call-model.c"

/* ── colours ──────────────────────────────────────────────────────────── */

static void
test_contrast(void)
{
	const LatticeLrgRgb black = { 0, 0, 0 };
	const LatticeLrgRgb white = { 255, 255, 255 };
	const LatticeLrgRgb grey = { 119, 119, 119 };

	g_assert_cmpfloat_with_epsilon(lattice_lrg_contrast(black, white), 21.0, 0.01);
	g_assert_cmpfloat_with_epsilon(lattice_lrg_contrast(white, black), 21.0, 0.01);
	g_assert_cmpfloat_with_epsilon(lattice_lrg_contrast(grey, grey), 1.0, 0.001);
	/* text that cannot be read is moved; text that can is left alone */
	g_assert_cmpfloat(lattice_lrg_contrast(lattice_lrg_readable(grey, grey, 4.5), grey), >=, 4.48);
	g_assert_cmpint(lattice_lrg_readable(white, black, 4.5).r, ==, 255);
	g_assert_cmpfloat(lattice_lrg_panel_opacity(white, black, white, 0.2, 4.5), >, 0.2);
	g_assert_cmpfloat(lattice_lrg_panel_opacity(white, black, black, 0.2, 4.5), ==, 0.2);
}

/* Every theme with every scene: whatever is drawn as text can be read. */
static void
test_every_look_is_readable(void)
{
	g_autoptr(GListModel) themes = lattice_theme_list("/nonexistent");
	g_autoptr(GListModel) scenes = lattice_scene_list("/nonexistent");
	guint i;
	guint k;
	guint c;

	g_assert_cmpuint(g_list_model_get_n_items(themes), >=, 7);
	for (i = 0; i < g_list_model_get_n_items(themes); i++)
		for (k = 0; k < g_list_model_get_n_items(scenes); k++)
		{
			g_autoptr(LatticeTheme) theme = g_list_model_get_item(themes, i);
			g_autoptr(LatticeScene) scene = g_list_model_get_item(scenes, k);
			LatticeLrgPalette p;

			g_test_message("%s, %s", lattice_theme_get_nick(theme), lattice_scene_get_nick(scene));
			lattice_lrg_palette_init(&p, theme, scene);
			for (c = 0; c < 3; c++)
			{
				LatticeLrgRgb seen = lattice_lrg_mix(lattice_lrg_mix(p.background[0], p.background[c], EFFECT_SHARE),
				                                     p.panel, p.panel_opacity);

				g_assert_cmpfloat(lattice_lrg_contrast(p.text, seen), >=, 4.45);
				g_assert_cmpfloat(lattice_lrg_contrast(p.dim, seen), >=, 4.0);
			}
			g_assert_cmpfloat(lattice_lrg_contrast(p.on_accent, p.accent), >=, 4.45);
			g_assert_cmpfloat(lattice_lrg_contrast(p.bubble_text, p.bubble), >=, 4.45);
			g_assert_cmpfloat(p.panel_opacity, <=, 1.0);
			g_assert_cmpfloat(lattice_lrg_contrast(lattice_lrg_sender_color(&p, "@alice:example.org"), p.panel), >=, 4.45);
		}
}

static void
effects(
	const gchar       *level,
	gboolean           animations,
	LatticeLrgEffects *out
){
	g_autoptr(LatticeConfig) config = lattice_config_new();

	g_assert_true(lattice_config_set_string(config, "lrg.effects", level, NULL));
	g_assert_true(lattice_config_set_boolean(config, "ui.animations", animations, NULL));
	lattice_lrg_effects_init(out, config);
}

static void
test_effects(void)
{
	static const gchar *levels[] = { "off", "subtle", "balanced", "full" };
	LatticeLrgEffects e;
	guint i;

	effects("off", TRUE, &e);
	g_assert_false(e.glass || e.bloom || e.moving || e.animations);
	g_assert_cmpfloat(e.particles, ==, 0.0);
	effects("subtle", TRUE, &e);
	g_assert_true(e.glass && e.animations);
	g_assert_false(e.moving || e.bloom);
	effects("balanced", TRUE, &e);
	g_assert_true(e.glass && e.bloom && e.moving && e.animations);
	g_assert_cmpfloat(e.particles, <, 1.0);
	g_assert_cmpfloat(e.fps, ==, 30.0);
	effects("full", TRUE, &e);
	g_assert_cmpfloat(e.particles, ==, 1.0);
	g_assert_cmpfloat(e.fps, ==, 0.0);

	/* reduced motion wins over any level */
	for (i = 0; i < G_N_ELEMENTS(levels); i++)
	{
		effects(levels[i], FALSE, &e);
		g_assert_false(e.moving || e.animations);
		g_assert_cmpfloat(e.particles, ==, 0.0);
	}
}

/* ── the sidebar ──────────────────────────────────────────────────────── */

static void
add_room(
	LatticeRoomListModel *rooms,
	const gchar          *id,
	const gchar          *name,
	gint64                activity,
	LatticeRoomFlags      flags
){
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, name);

	lattice_room_data_set_activity(data, activity, "hello");
	lattice_room_data_set_flags(data, flags);
	lattice_room_list_model_update_room(rooms, data);
}

typedef struct
{
	guint n;
	guint position;
	guint removed;
	guint added;
} Changes;

static void
on_changes(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	Changes *c = user_data;

	(void)model;
	c->n++;
	c->position = position;
	c->removed = removed;
	c->added = added;
}

/* The list as text: headings in brackets. */
static gchar *
describe(
	LatticeLrgSidebarModel *model
){
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(model)); i++)
	{
		g_autoptr(LatticeLrgSidebarEntry) e = g_list_model_get_item(G_LIST_MODEL(model), i);
		LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(e);

		if (room != NULL)
			g_string_append_printf(out, "%s ", lattice_room_list_item_get_name(room));
		else
			g_string_append_printf(out, "[%s%s] ", lattice_lrg_sidebar_entry_get_folded(e) ? "+" : "",
			                       lattice_lrg_sidebar_entry_get_group(e));
	}
	return g_string_free(out, FALSE);
}

static void
test_sidebar(void)
{
	g_autoptr(LatticeRoomListModel) rooms = lattice_room_list_model_new();
	g_autoptr(LatticeLrgSidebarModel) model = lattice_lrg_sidebar_model_new(rooms);
	g_autofree gchar *all = NULL;
	Changes c = { 0, 0, 0, 0 };
	guint n;

	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 0);
	g_assert_null(lattice_lrg_sidebar_model_step(model, NULL, 1));
	add_room(rooms, "!a:x", "A", 300, LATTICE_ROOM_FLAGS_FAVOURITE);
	add_room(rooms, "!b:x", "B", 200, LATTICE_ROOM_FLAGS_NONE);
	add_room(rooms, "!c:x", "C", 100, LATTICE_ROOM_FLAGS_NONE);
	all = describe(model);
	g_test_message("%s", all);
	n = g_list_model_get_n_items(G_LIST_MODEL(model));
	g_assert_cmpuint(n, ==, 5);
	g_assert_cmpint(lattice_lrg_sidebar_model_find_room(model, "!a:x"), ==, 1);
	g_assert_cmpint(lattice_lrg_sidebar_model_find_room(model, "!nope:x"), ==, -1);
	g_assert_cmpint(lattice_lrg_sidebar_model_find_room(model, NULL), ==, -1);

	/* stepping skips headings and stops at the ends */
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, NULL, 1), ==, "!a:x");
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, NULL, -1), ==, "!c:x");
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, "!a:x", 1), ==, "!b:x");
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, "!a:x", 2), ==, "!c:x");
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, "!a:x", 50), ==, "!c:x");
	g_assert_cmpstr(lattice_lrg_sidebar_model_step(model, "!a:x", -1), ==, "!a:x");

	/* a room that says something new is one row, not a new list */
	g_signal_connect(model, "items-changed", G_CALLBACK(on_changes), &c);
	add_room(rooms, "!b:x", "B2", 200, LATTICE_ROOM_FLAGS_NONE);
	g_assert_cmpuint(c.removed, ==, 1);
	g_assert_cmpuint(c.added, ==, 1);
	g_assert_cmpint((gint)c.position, ==, lattice_lrg_sidebar_model_find_room(model, "!b:x"));

	/* nothing to say, nothing said */
	c.n = 0;
	lattice_lrg_sidebar_model_refresh(model);
	g_assert_cmpuint(c.n, ==, 0);

	lattice_room_list_model_set_filter_text(rooms, "no such room");
	g_assert_null(lattice_lrg_sidebar_model_step(model, NULL, 1));
}

static void
test_sidebar_folding(void)
{
	g_autoptr(LatticeRoomListModel) rooms = lattice_room_list_model_new();
	g_autoptr(LatticeLrgSidebarModel) model = lattice_lrg_sidebar_model_new(rooms);
	g_autoptr(LatticeLrgSidebarEntry) heading = NULL;
	const gchar *collapsed[2] = { NULL, NULL };

	add_room(rooms, "!a:x", "A", 300, LATTICE_ROOM_FLAGS_FAVOURITE);
	add_room(rooms, "!b:x", "B", 200, LATTICE_ROOM_FLAGS_NONE);
	heading = g_list_model_get_item(G_LIST_MODEL(model), 0);
	collapsed[0] = lattice_lrg_sidebar_entry_get_group(heading);
	lattice_room_list_model_set_collapsed_groups(rooms, collapsed);
	lattice_lrg_sidebar_model_refresh(model);
	/* the heading stays, its rooms go */
	g_assert_cmpint(lattice_lrg_sidebar_model_find_room(model, "!a:x"), ==, -1);
	g_assert_cmpint(lattice_lrg_sidebar_model_find_room(model, "!b:x"), >, 0);
	g_clear_object(&heading);
	heading = g_list_model_get_item(G_LIST_MODEL(model), 0);
	g_assert_null(lattice_lrg_sidebar_entry_get_room(heading));
	g_assert_true(lattice_lrg_sidebar_entry_get_folded(heading));
}

/* ── keys ─────────────────────────────────────────────────────────────── */

static void
test_key_names(void)
{
	static const struct
	{
		gint         code;
		const gchar *layout;
		gboolean     ctrl;
		gboolean     alt;
		gboolean     shift;
		const gchar *name;
	} cases[] = {
		{ 257, NULL, FALSE, FALSE, FALSE, "RET" }, { 335, NULL, FALSE, FALSE, FALSE, "RET" },
		{ 256, NULL, FALSE, FALSE, FALSE, "ESC" }, { 259, NULL, FALSE, FALSE, FALSE, "DEL" },
		{ 265, NULL, FALSE, FALSE, FALSE, "Up" }, { 267, NULL, FALSE, FALSE, FALSE, "Page_Down" },
		{ 294, NULL, FALSE, FALSE, FALSE, "F5" }, { 88, "x", TRUE, FALSE, FALSE, "C-x" },
		{ 88, "x", FALSE, TRUE, FALSE, "M-x" }, { 32, NULL, TRUE, FALSE, FALSE, "C-SPC" },
		/* the letter printed on the key, not where it sits (AZERTY) */
		{ 81, "a", TRUE, FALSE, FALSE, "C-a" },
		/* Cyrillic: the key where the k is */
		{ 75, "\xd0\xbb", TRUE, FALSE, FALSE, "C-k" },
		/* signs and digits with Shift, and a letter */
		{ 52, "4", FALSE, TRUE, TRUE, "M-$" }, { 44, ",", FALSE, TRUE, TRUE, "M-<" }, { 87, "w", TRUE, FALSE, TRUE, "C-W" },
		/* these type a character, which comes by itself */
		{ 65, "a", FALSE, FALSE, FALSE, NULL }, { 32, NULL, FALSE, FALSE, FALSE, NULL },
		/* modifiers and keys nobody knows */
		{ 341, NULL, TRUE, FALSE, FALSE, NULL }, { 9999, NULL, TRUE, FALSE, FALSE, NULL }, { 0, NULL, TRUE, TRUE, FALSE, NULL },
		{ 88, "\xff", TRUE, FALSE, FALSE, "C-x" }
	};
	g_autofree gchar *super = lattice_lrg_key_name(88, "x", TRUE, FALSE, FALSE, TRUE);
	g_autofree gchar *space = lattice_lrg_char_name(' ', FALSE);
	g_autofree gchar *umlaut = lattice_lrg_char_name(0xe4, FALSE);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *name = lattice_lrg_key_name(cases[i].code, cases[i].layout, cases[i].ctrl, cases[i].alt,
		                                              cases[i].shift, FALSE);

		g_assert_cmpstr(name, ==, cases[i].name);
	}
	/* Super belongs to the desktop */
	g_assert_null(super);
	g_assert_cmpstr(space, ==, "SPC");
	g_assert_cmpstr(umlaut, ==, "\xc3\xa4");
	g_assert_null(lattice_lrg_char_name(0x1b, FALSE));
}

static void
test_counts(void)
{
	guint count = 0;

	g_assert_false(lattice_lrg_count_feed(&count, "0"));
	g_assert_false(lattice_lrg_count_feed(&count, "j"));
	g_assert_false(lattice_lrg_count_feed(&count, "12"));
	g_assert_false(lattice_lrg_count_feed(&count, NULL));
	g_assert_true(lattice_lrg_count_feed(&count, "1"));
	g_assert_true(lattice_lrg_count_feed(&count, "0"));
	g_assert_cmpuint(count, ==, 10);
	while (count < 9999)
		g_assert_true(lattice_lrg_count_feed(&count, "9"));
	g_assert_true(lattice_lrg_count_feed(&count, "9"));
	g_assert_cmpuint(count, ==, 9999);
}

/* The normal-mode table every window shares: only in modal profiles. */
static void
test_message_keys(void)
{
	g_autoptr(LatticeKeymap) doom = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	g_autoptr(LatticeKeymap) none = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_NONE);

	lattice_keymap_bind_messages(doom);
	lattice_keymap_bind_messages(none);
	g_assert_cmpstr(lattice_keymap_lookup(doom, LATTICE_KEYMAP_STATE_NORMAL, "j"), ==, "select-next");
	g_assert_cmpstr(lattice_keymap_lookup(doom, LATTICE_KEYMAP_STATE_NORMAL, "d d"), ==, "message-remove");
	g_assert_null(lattice_keymap_lookup(none, LATTICE_KEYMAP_STATE_NORMAL, "j"));
}

/* ── rows ─────────────────────────────────────────────────────────────── */

/* One message shows so many different custom emoji and no more. */
static void
test_emote_limit(void)
{
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	guint shown = 0;
	guint i;

	for (i = 0; i < 900; i++)
	{
		g_autofree gchar *mxc = g_strdup_printf("mxc://many.test/%u", i);

		if (lattice_lrg_emote_allowed(seen, mxc))
			shown++;
	}
	g_assert_cmpuint(shown, ==, LATTICE_LRG_MESSAGE_EMOTES);
	/* the same one again is no other one */
	g_assert_true(lattice_lrg_emote_allowed(seen, "mxc://many.test/0"));
	g_assert_false(lattice_lrg_emote_allowed(seen, "mxc://many.test/899"));
	g_assert_false(lattice_lrg_emote_allowed(seen, NULL));
}

/* Why a message is not sent: what an earlier run left behind says so. */
static void
test_unsent(void)
{
	g_autoptr(LatticeTimelineModel) model = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeEventData) data = lattice_event_data_new(NULL, "@me:mock.test", 1000, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_autoptr(LatticeTimelineItem) item = NULL;

	lattice_event_data_set_txn_id(data, "t1");
	lattice_event_data_set_body(data, "hello", NULL);
	g_assert_true(lattice_timeline_model_add_local_echo(model, data));
	item = g_list_model_get_item(G_LIST_MODEL(model), g_list_model_get_n_items(G_LIST_MODEL(model)) - 1);
	g_assert_true(lattice_timeline_model_set_send_failed(model, "t1", "The server is away"));
	g_assert_cmpstr(lattice_lrg_row_unsent(item), ==, "The server is away");
	g_assert_true(lattice_timeline_model_set_held(model, "t1", LATTICE_HELD_STATE_UNSENT));
	g_assert_cmpstr(lattice_lrg_row_unsent(item), ==, "Not sent before lattice closed");
	g_assert_true(lattice_timeline_model_set_held(model, "t1", LATTICE_HELD_STATE_MAYBE_SENT));
	g_assert_nonnull(strstr(lattice_lrg_row_unsent(item), "May have been sent already"));
}

/* Every row of the demo's showcase room gets a shape and never crashes. */
static void
test_rows(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeTimelineModel *timeline;
	guint seen[4] = { 0, 0, 0, 0 };
	guint cards = 0;
	guint i;

	lattice_app_activate_demo(app);
	timeline = lattice_app_get_timeline(app, "!lattice-dev:lattice.demo");
	g_assert_nonnull(timeline);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		const gchar *icon = NULL;
		g_autofree gchar *detail = NULL;
		g_autofree gchar *card = lattice_lrg_row_card(item, &icon, &detail);
		gboolean bad = FALSE;
		const gchar *shield = lattice_lrg_row_shield(item, &bad);

		seen[lattice_lrg_row_kind(item)]++;
		if (card != NULL)
		{
			cards++;
			g_assert_nonnull(detail);
		}
		/* a tick means verified, and nothing else does */
		if (g_strcmp0(shield, "check") == 0)
			g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);
		if (lattice_timeline_item_get_verification(item) == LATTICE_VERIFICATION_VERIFIED)
			g_assert_false(bad);
	}
	g_assert_cmpuint(seen[LATTICE_LRG_ROW_MESSAGE], >, 5);
	g_assert_cmpuint(seen[LATTICE_LRG_ROW_DIVIDER], >, 0);
	g_assert_cmpuint(cards, >, 1);
}

static void
test_sizes(void)
{
	static const struct { guint w; guint h; } wild[] = {
		{ 0, 0 }, { 1, 1 }, { 100000, 1 }, { 1, 100000 }, { G_MAXUINT, G_MAXUINT }, { 20000, 20000 }, { 800, 600 }
	};
	gdouble w;
	gdouble h;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(wild); i++)
	{
		lattice_lrg_fit_size(wild[i].w, wild[i].h, 440.0, 340.0, &w, &h);
		g_assert_cmpfloat(w, <=, 440.001);
		g_assert_cmpfloat(h, <=, 340.001);
		g_assert_cmpfloat(w, >=, 24.0);
		g_assert_cmpfloat(h, >=, 24.0);
	}
	/* never enlarged */
	lattice_lrg_fit_size(200, 100, 440.0, 340.0, &w, &h);
	g_assert_cmpfloat(w, ==, 200.0);
}

static void
test_initials(void)
{
	static const struct { const gchar *name; const gchar *want; } cases[] = {
		{ "Alice Chen", "AC" }, { "bob", "B" }, { "lattice-dev", "LD" }, { "\xc3\xa4nne m\xc3\xbcller", "\xc3\x84M" },
		{ "  ", "#" }, { "", "#" }, { NULL, "#" }, { "\xf0\x9f\x9a\x80", "#" }, { "a b c d", "AB" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *got = lattice_lrg_initials(cases[i].name);

		g_assert_cmpstr(got, ==, cases[i].want);
	}
}

/* A mention of two words is one run, the user id the library puts after it
 * another; two mentions beside each other stay apart */
static void
test_span_runs(void)
{
	static const struct
	{
		const gchar *html;
		guint        runs;
	} cases[] = {
		{ "<a href=\"https://matrix.to/#/@carol:x.org\">Carol Diaz</a> hi", 2 },
		{ "<a href=\"https://matrix.to/#/@carol:x.org\">Carol</a> <a href=\"https://matrix.to/#/@bob:x.org\">Bob</a>", 4 },
		{ "<b>one two three</b> four <b>five</b>", 2 },
		{ "nothing special", 0 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(LatticeRichText) rich = lattice_html_sanitize(cases[i].html, -1, NULL);
		GListModel *spans = lattice_rich_text_get_spans(rich);
		const gchar *text = lattice_rich_text_get_text(rich);
		guint runs = 0;
		guint k;

		for (k = 0; k < g_list_model_get_n_items(spans); k++)
		{
			g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, k);
			guint end = lattice_lrg_span_run(spans, text, &k);

			g_assert_cmpuint(end, >, lattice_text_span_get_start(span));
			g_assert_cmpuint(end, <=, strlen(text));
			runs++;
		}
		g_assert_cmpuint(runs, ==, cases[i].runs);
	}
}

/* Marking over a covered spoiler does not copy what it covers */
static void
test_copied_text(void)
{
	g_autoptr(LatticeRichText) rich = lattice_html_sanitize("the killer is <span data-mx-spoiler>the kind butler</span>, sorry",
	                                                        -1, NULL);
	const gchar *text = lattice_rich_text_get_text(rich);
	g_autofree gchar *covered = lattice_lrg_copied_text(rich, text, 0, G_MAXSIZE, FALSE);
	g_autofree gchar *open = lattice_lrg_copied_text(rich, text, 0, G_MAXSIZE, TRUE);
	g_autofree gchar *part = lattice_lrg_copied_text(rich, text, 4, 10, FALSE);
	g_autofree gchar *plain = lattice_lrg_copied_text(NULL, "plain", 1, 3, FALSE);
	const gchar *word;

	g_assert_cmpstr(open, ==, text);
	g_assert_nonnull(strstr(open, "kind"));
	g_assert_null(strstr(covered, "kind"));
	g_assert_null(strstr(covered, "butler"));
	g_assert_nonnull(strstr(covered, "sorry"));
	g_assert_cmpstr(part, ==, "killer");
	g_assert_cmpstr(plain, ==, "la");
	/* starting inside of it */
	word = strstr(text, "butler");
	g_assert_nonnull(word);
	{
		g_autofree gchar *inside = lattice_lrg_copied_text(rich, text, (gsize)(word - text) + 1, G_MAXSIZE, FALSE);

		g_assert_null(strstr(inside, "utler"));
	}
}

/* media.auto_download_max_mb, as GTK takes it */
static void
test_auto_load(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();

	g_assert_true(lattice_config_set_int(config, "media.auto_download_max_mb", 2, NULL));
	g_assert_true(lattice_lrg_auto_load(config, 0));
	g_assert_true(lattice_lrg_auto_load(config, 2 * 1024 * 1024));
	g_assert_false(lattice_lrg_auto_load(config, 2 * 1024 * 1024 + 1));
	g_assert_true(lattice_config_set_int(config, "media.auto_download_max_mb", 0, NULL));
	g_assert_false(lattice_lrg_auto_load(config, 0));
	g_assert_false(lattice_lrg_auto_load(config, 1));
}

/* ── pictures ─────────────────────────────────────────────────────────── */

static void
on_media(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GBytes **)user_data = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, NULL);
}

/* Frames follow their delays; a long pause goes on where it was. */
static void
test_animation(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GBytes) data = NULL;
	g_autoptr(LatticeAnimation) a = NULL;
	g_autoptr(GError) error = NULL;
	guint64 left = 0;
	guint n;
	guint delay;
	guint spins = 0;

	/* what plays when: the setting, the pointer, a click */
	g_assert_true(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_ALWAYS, FALSE, FALSE));
	g_assert_false(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_HOVER, FALSE, TRUE));
	g_assert_true(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_HOVER, TRUE, FALSE));
	g_assert_false(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_CLICK, TRUE, FALSE));
	g_assert_true(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_CLICK, FALSE, TRUE));
	g_assert_false(lattice_lrg_animation_wanted(LATTICE_GIF_AUTOPLAY_NEVER, TRUE, TRUE));

	if (!lattice_media_can_decode_animation())
	{
		g_test_skip("built without glycin");
		return;
	}
	lattice_app_activate_demo(app);
	lattice_app_download_media_async(app, "mxc://lattice.demo/lattice-drift", 0, 0, NULL, on_media, &data);
	while (data == NULL && spins++ < 5000)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_nonnull(data);
	a = lattice_media_decode_animation(data, 64, 64, &error);
	if (a == NULL)
	{
		g_test_skip(error->message);
		return;
	}
	n = lattice_animation_get_n_frames(a);
	delay = lattice_animation_get_delay_ms(a, 0);
	g_assert_cmpuint(n, >, 2);
	g_assert_cmpuint(lattice_lrg_animation_step(a, 0, 0, &left), ==, 0);
	g_assert_cmpuint(left, ==, delay);
	g_assert_cmpuint(lattice_lrg_animation_step(a, 0, delay - 1, &left), ==, 0);
	g_assert_cmpuint(left, ==, 1);
	g_assert_cmpuint(lattice_lrg_animation_step(a, 0, delay, &left), ==, 1);
	g_assert_cmpuint(lattice_lrg_animation_step(a, n - 1, lattice_animation_get_delay_ms(a, n - 1), &left), ==, 0);
	/* an hour out of sight, or a frame number that cannot be */
	g_assert_cmpuint(lattice_lrg_animation_step(a, 1, 3600 * 1000, &left), ==, 2);
	g_assert_cmpuint(left, >, 0);
	g_assert_cmpuint(lattice_lrg_animation_step(a, n * 5, 0, &left), ==, 0);
}

/* The viewer's picture: fitted, zoomed at a point, never lost. */
static void
test_viewport(void)
{
	LatticeLrgViewport v;
	guint i;

	/* never enlarged by itself */
	lattice_lrg_viewport_fit(&v, 100, 50, 1000, 800);
	g_assert_cmpfloat_with_epsilon(v.zoom, 1.0, 1e-9);
	lattice_lrg_viewport_pan(&v, 500, 500);
	g_assert_cmpfloat_with_epsilon(v.x, 0.0, 1e-9);

	lattice_lrg_viewport_fit(&v, 4000, 1000, 1000, 800);
	g_assert_cmpfloat_with_epsilon(v.zoom, 0.25, 1e-9);

	/* the point under the pointer stays under it, where there is room to */
	lattice_lrg_viewport_zoom(&v, 8.0, 100.0, 0.0);
	g_assert_cmpfloat_with_epsilon(v.zoom, 2.0, 1e-9);
	g_assert_cmpfloat_with_epsilon((100.0 - v.x) / v.zoom, 100.0 / 0.25, 1e-6);

	/* the window is covered however far it is dragged */
	lattice_lrg_viewport_pan(&v, 1e9, -1e9);
	g_assert_cmpfloat_with_epsilon(v.x, (4000 * 2.0 - 1000) / 2, 1e-6);
	g_assert_cmpfloat_with_epsilon(v.y, -(1000 * 2.0 - 800) / 2, 1e-6);
	for (i = 0; i < 100; i++)
		lattice_lrg_viewport_zoom(&v, 2.0, 10.0, 10.0);
	g_assert_cmpfloat_with_epsilon(v.zoom, 16.0, 1e-9);
	for (i = 0; i < 100; i++)
		lattice_lrg_viewport_zoom(&v, 0.5, 10.0, 10.0);
	g_assert_cmpfloat(v.zoom, >, 0.0);
	g_assert_cmpfloat_with_epsilon(v.x, 0.0, 1e-9);

	/* a window made smaller: what was fitted still is */
	lattice_lrg_viewport_fit(&v, 4000, 1000, 1000, 800);
	lattice_lrg_viewport_resize(&v, 400, 300);
	g_assert_cmpfloat_with_epsilon(v.zoom, 0.1, 1e-9);

	/* sizes that cannot be */
	lattice_lrg_viewport_fit(&v, 0, 0, 0, 0);
	g_assert_cmpfloat(v.zoom, >, 0.0);
}

/* Left and Right in the viewer: pictures only, and only mxc:// ones. */
static void
test_next_picture(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new("@me:example.org");
	static const struct { const gchar *id; LatticeTimelineItemKind kind; const gchar *mxc; } all[] = {
		{ "$a", LATTICE_TIMELINE_ITEM_KIND_IMAGE, "mxc://example.org/a" },
		{ "$b", LATTICE_TIMELINE_ITEM_KIND_TEXT, NULL },
		{ "$c", LATTICE_TIMELINE_ITEM_KIND_IMAGE, "https://example.org/track.png" },
		{ "$d", LATTICE_TIMELINE_ITEM_KIND_FILE, "mxc://example.org/d" },
		{ "$e", LATTICE_TIMELINE_ITEM_KIND_STICKER, "mxc://example.org/e" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(all); i++)
	{
		g_autoptr(LatticeEventData) d = lattice_event_data_new(all[i].id, "@bob:example.org", 1000 + i, all[i].kind);

		lattice_event_data_set_body(d, "x", NULL);
		if (all[i].mxc != NULL)
			lattice_event_data_set_media(d, all[i].mxc, "image/png", 10, 10, 10, NULL);
		lattice_timeline_model_append_event(m, d);
	}
	g_assert_cmpint(lattice_lrg_next_picture(G_LIST_MODEL(m), "$a", 1), ==,
	                lattice_timeline_cursor_find(G_LIST_MODEL(m), "$e"));
	g_assert_cmpint(lattice_lrg_next_picture(G_LIST_MODEL(m), "$e", -1), ==,
	                lattice_timeline_cursor_find(G_LIST_MODEL(m), "$a"));
	g_assert_cmpint(lattice_lrg_next_picture(G_LIST_MODEL(m), "$a", -1), ==, -1);
	g_assert_cmpint(lattice_lrg_next_picture(G_LIST_MODEL(m), "$gone", 1), ==, -1);
}

/* ── the picker ───────────────────────────────────────────────────────── */

/* Up and down keep the column; nothing leaves the grid. */
static void
test_grid(void)
{
	gint action;
	gint n;
	gint at;

	/* 0 1 2 / 3 4 5 / 6 7 */
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_DOWN, 1, 8, 3, 2), ==, 4);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_DOWN, 5, 8, 3, 2), ==, 7);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_DOWN, 7, 8, 3, 2), ==, 7);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_UP, 1, 8, 3, 2), ==, 1);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_PAGE_DOWN, 1, 8, 3, 9), ==, 7);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_PAGE_UP, 7, 8, 3, 9), ==, 1);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_LEFT, 0, 8, 3, 2), ==, 0);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_RIGHT, 2, 8, 3, 2), ==, 3);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_LAST, 0, 8, 3, 2), ==, 7);
	g_assert_cmpint(lattice_lrg_grid_move(LATTICE_PICKER_DOWN, 0, 0, 3, 2), ==, -1);
	for (action = LATTICE_PICKER_PASS; action <= LATTICE_PICKER_CLOSE; action++)
		for (n = 1; n < 12; n++)
			for (at = -2; at < n + 2; at++)
			{
				gint to = lattice_lrg_grid_move((LatticePickerAction)action, at, n, 3, 2);

				g_assert_cmpint(to, >=, 0);
				g_assert_cmpint(to, <, n);
			}
}

static void
test_picks(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GPtrArray) all = NULL;
	g_autoptr(GPtrArray) some = NULL;
	g_autoptr(GPtrArray) react = NULL;
	g_autoptr(GPtrArray) none = NULL;
	guint custom = 0;
	guint i;

	lattice_app_activate_demo(app);
	all = lattice_lrg_picks(app, "!lattice-dev:lattice.demo", LATTICE_LRG_PICK_EMOJI, "");
	g_assert_cmpuint(all->len, >=, lattice_emoji_get_n_emoji());
	some = lattice_lrg_picks(app, "!lattice-dev:lattice.demo", LATTICE_LRG_PICK_EMOJI, " :Rocket: ");
	g_assert_cmpuint(some->len, >, 0);
	g_assert_cmpuint(some->len, <, 10);
	g_assert_nonnull(strstr(((LatticeLrgPick *)g_ptr_array_index(some, some->len - 1))->name, "rocket"));

	/* a reaction can be a custom emoji, which the server must have */
	react = lattice_lrg_picks(app, "!lattice-dev:lattice.demo", LATTICE_LRG_PICK_REACTION, "");
	g_assert_cmpuint(react->len, ==, all->len);
	for (i = 0; i < react->len; i++)
	{
		const LatticeLrgPick *pick = g_ptr_array_index(react, i);

		custom += pick->sticker != NULL ? 1 : 0;
		g_assert_true(pick->sticker == NULL || lattice_reaction_key_is_valid(lattice_sticker_get_url(pick->sticker)));
	}
	g_assert_cmpuint(custom, ==, 3);
	none = lattice_lrg_picks(app, "!lattice-dev:lattice.demo", LATTICE_LRG_PICK_STICKER, "no such thing at all");
	g_assert_cmpuint(none->len, ==, 0);
}

/* ── forms ────────────────────────────────────────────────────────────── */

/* Every option of the schema has a row, with a value it would take back. */
static void
test_prefs_rows(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GListModel) themes = lattice_app_list_themes(app);
	g_autoptr(GPtrArray) rows = lattice_lrg_form_rows_new();
	guint wanted = 0;
	guint i;

	lattice_lrg_prefs_rows(rows, config, themes);
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
		if (lattice_config_option_is_for_this_system(lattice_config_schema_get_option(i)))
			wanted++;
	g_assert_cmpuint(rows->len, ==, wanted);
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *option = lattice_config_schema_get_option(i);
		LatticeLrgFormRow *row;
		g_autoptr(GError) error = NULL;

		if (!lattice_config_option_is_for_this_system(option))
		{
			g_assert_null(lattice_lrg_form_find(rows, option->key));
			continue;
		}
		if (option->type == LATTICE_CONFIG_TYPE_SECTION)
			continue;
		row = lattice_lrg_form_find(rows, option->key);
		g_assert_nonnull(row);
		g_assert_cmpstr(row->title, !=, "");
		g_assert_cmpint(row->protects, ==, (option->flags & LATTICE_CONFIG_FLAG_SECURITY) != 0);
		if (row->kind == LATTICE_LRG_FORM_CHOICE)
			g_assert_true(g_strv_contains((const gchar * const *)row->choices, row->value));
		/* writing back what is shown changes nothing and never fails */
		if (*row->value != '\0')
		{
			g_assert_true(lattice_lrg_option_write(config, option->key, row->value, &error));
			g_assert_no_error(error);
		}
	}
	{
		g_autoptr(GError) error = NULL;

		g_assert_false(lattice_lrg_option_write(config, "ui.zoom", "1O0", &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_false(lattice_lrg_option_write(config, "ui.no_such_option", "1", &error));
		g_assert_nonnull(error);
	}
}

/* What a search finds, and where the keys go among it. */
static void
test_form_moves(void)
{
	g_autoptr(GPtrArray) rows = lattice_lrg_form_rows_new();
	g_autoptr(GArray) one = NULL;
	g_autoptr(GArray) found = NULL;
	g_autoptr(GArray) none = NULL;
	LatticeLrgFormRow *row;
	g_autofree gchar *moved = NULL;

	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "a", NULL, "Colours", NULL);
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_ENTRY, "a", "a.one", "Ground", "what is behind");
	row = lattice_lrg_form_add(rows, LATTICE_LRG_FORM_BUTTON, "a", "a.off", "Not now", NULL);
	row->enabled = FALSE;
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_SWITCH, "a", "a.two", "Glow", NULL);
	(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, "b", NULL, "Motion", NULL);
	row = lattice_lrg_form_add(rows, LATTICE_LRG_FORM_NUMBER, "b", "b.speed", "Speed", "how fast the ground moves");
	row->value = g_strdup("0.95");
	row->min = 0;
	row->max = 1;
	row->step = 0.1;

	one = lattice_lrg_form_visible(rows, "a", NULL);
	g_assert_cmpuint(one->len, ==, 4);
	/* not on a heading, not on what is switched off */
	g_assert_cmpint(lattice_lrg_form_step(rows, one, -1, 1), ==, 1);
	g_assert_cmpint(lattice_lrg_form_step(rows, one, 1, 1), ==, 3);
	g_assert_cmpint(lattice_lrg_form_step(rows, one, 3, 1), ==, 3);
	g_assert_cmpint(lattice_lrg_form_step(rows, one, 3, -9), ==, 1);
	g_assert_cmpint(lattice_lrg_form_step(rows, one, 0, -1), ==, 1);
	g_assert_cmpint(lattice_lrg_form_step(rows, one, 99, -1), ==, 3);

	/* across sections, each find under its heading */
	found = lattice_lrg_form_visible(rows, "a", "GROUND");
	g_assert_cmpuint(found->len, ==, 4);
	g_assert_cmpuint(g_array_index(found, guint, 2), ==, 4);
	none = lattice_lrg_form_visible(rows, "a", "nothing like it");
	g_assert_cmpuint(none->len, ==, 0);
	g_assert_cmpint(lattice_lrg_form_step(rows, none, 0, 1), ==, -1);

	moved = lattice_lrg_form_nudge(row, 1);
	g_assert_cmpstr(moved, ==, "1.0");
	g_free(row->value);
	row->value = g_strdup("1.0");
	g_assert_null(lattice_lrg_form_nudge(row, 1));
	g_free(moved);
	moved = lattice_lrg_form_slide(row, 0.52);
	g_assert_cmpstr(moved, ==, "0.5");
	g_free(moved);
	moved = lattice_lrg_format_number(-0.001, 0.01);
	g_assert_cmpstr(moved, ==, "0.00");
}

/* What the scene editor writes is a scene that reads back the same. */
static void
test_scene_yaml(void)
{
	g_autoptr(GListModel) scenes = lattice_scene_list("/nonexistent");
	g_autoptr(LatticeScene) parent = lattice_scene_find(scenes, "deep-space");
	g_autoptr(GHashTable) changed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autoptr(GPtrArray) rows = lattice_lrg_form_rows_new();
	g_autoptr(LatticeScene) made = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *nick = NULL;
	g_auto(GStrv) warnings = NULL;

	lattice_lrg_scene_rows(rows, parent, NULL);
	g_assert_cmpuint(rows->len, ==, lattice_scene_get_n_keys());
	g_hash_table_insert(changed, g_strdup("background.color2"), g_strdup("#ff5fa2"));
	g_hash_table_insert(changed, g_strdup("background.effect"), g_strdup("caustics"));
	g_hash_table_insert(changed, g_strdup("panel.opacity"), g_strdup("0.90"));
	yaml = lattice_lrg_scene_yaml("My \"loud\": space", "deep-space", changed);
	made = lattice_scene_new_from_yaml("mine", yaml, -1, parent, NULL, &error);
	g_assert_no_error(error);
	warnings = lattice_scene_get_warnings(made);
	g_assert_null(warnings[0]);
	g_assert_cmpstr(lattice_scene_get_label(made), ==, "My \"loud\": space");
	g_assert_cmpstr(lattice_scene_get_text(made, "background.color2"), ==, "#ff5fa2");
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(made, "panel.opacity"), 0.9, 1e-6);
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(made, "panel.blur"),
	                               lattice_scene_get_number(parent, "panel.blur"), 1e-6);

	/* a name becomes a file name that stays in the folder */
	nick = lattice_lrg_scene_nick("../../My \"loud\": space ");
	g_assert_cmpstr(nick, ==, "my-loud-space");
	g_assert_null(lattice_lrg_scene_nick("../.."));
}

/*
 * A room's pages in the demo, where the user is an admin: every row is
 * there and on (what the demo cannot do, it says when asked to).  Rows that
 * are off are /lrgui-live/room-page's.
 */
static void
test_room_rows(void)
{
	static const gchar *all[] = {
		"name", "topic", "avatar", "encryption", "join", "history", "guests", "invite", "acl-allow", "acl-deny", "acl-ip",
		"acl-apply", "spaces", "spaces-knock", "spaces-apply", "version", "upgrade"
	};
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GPtrArray) rows = lattice_lrg_form_rows_new();
	LatticeLrgRoomDraft draft = { (gchar *)"*", (gchar *)"", (gchar *)"", (gchar *)"", (gchar *)"", FALSE, FALSE };
	GListModel *rooms;
	LatticeRoom *room = NULL;
	GListModel *members;
	guint i;

	lattice_app_activate_demo(app);
	rooms = G_LIST_MODEL(lattice_app_get_rooms(app));
	for (i = 0; room == NULL && i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);

		room = lattice_app_get_room(app, lattice_room_list_item_get_room_id(item));
		if (room != NULL && (lattice_room_get_membership(room) != LATTICE_MEMBERSHIP_JOIN ||
		                     g_list_model_get_n_items(lattice_room_get_members(room)) < 2))
			room = NULL;
	}
	g_assert_nonnull(room);
	lattice_lrg_room_settings_rows(rows, room, NULL);
	lattice_lrg_room_people_rows(rows, room);
	lattice_lrg_room_moderation_rows(rows, room, &draft);
	for (i = 0; i < G_N_ELEMENTS(all); i++)
	{
		LatticeLrgFormRow *row = lattice_lrg_form_find(rows, all[i]);
		gboolean on = strcmp(all[i], "encryption") != 0 || !lattice_room_get_encrypted(room);

		if (row == NULL || row->enabled != on)
			g_error("row %s is %s", all[i], row == NULL ? "missing" : on ? "off" : "on");
	}
	/* signed out: no notification level to show */
	g_assert_null(lattice_lrg_form_find(rows, "notify"));
	for (i = 0; i < rows->len; i++)
	{
		const LatticeLrgFormRow *row = g_ptr_array_index(rows, i);

		if (row->kind == LATTICE_LRG_FORM_CHOICE)
			g_assert_true(g_strv_contains((const gchar * const *)row->choices, row->value));
		g_assert_cmpstr(row->section, !=, "");
	}

	members = lattice_room_get_members(room);
	for (i = 0; i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
		const gchar *user_id = lattice_member_get_user_id(member);
		g_autoptr(GPtrArray) one = lattice_lrg_form_rows_new();
		g_autoptr(GPtrArray) me = lattice_lrg_form_rows_new();

		lattice_lrg_member_rows(one, room, member, "@somebody:else.example", TRUE, "why");
		g_assert_cmpstr(lattice_lrg_form_find(one, "ignore")->value, ==, "true");
		g_assert_cmpstr(lattice_lrg_form_find(one, "reason")->value, ==, "why");
		if (lattice_member_get_membership(member) == LATTICE_MEMBERSHIP_BAN)
		{
			g_assert_nonnull(lattice_lrg_form_find(one, "unban"));
			g_assert_null(lattice_lrg_form_find(one, "kick"));
			g_assert_null(lattice_lrg_form_find(one, "ban"));
		}
		else
		{
			/* taking somebody out is marked as what it is */
			g_assert_true(lattice_lrg_form_find(one, "kick")->danger);
			g_assert_true(lattice_lrg_form_find(one, "ban")->danger);
			g_assert_null(lattice_lrg_form_find(one, "unban"));
			g_assert_true(g_strv_contains((const gchar * const *)lattice_lrg_form_find(one, "role")->choices,
			                              lattice_lrg_form_find(one, "role")->value));
		}
		/* nobody does anything to oneself */
		lattice_lrg_member_rows(me, room, member, user_id, FALSE, NULL);
		g_assert_null(lattice_lrg_form_find(me, "ignore"));
		g_assert_null(lattice_lrg_form_find(me, "kick"));
		g_assert_null(lattice_lrg_form_find(me, "role"));
		g_assert_null(lattice_lrg_form_find(me, "report"));
	}
}

static void
test_room_choices(void)
{
	LatticeJoinRule rule = LATTICE_JOIN_RULE_UNKNOWN;
	LatticeHistoryVisibility history = LATTICE_HISTORY_VISIBILITY_SHARED;

	g_assert_true(lattice_lrg_join_rule_from_id("knock", &rule));
	g_assert_cmpint(rule, ==, LATTICE_JOIN_RULE_KNOCK);
	/* what is only shown cannot be set */
	g_assert_false(lattice_lrg_join_rule_from_id("as-is", &rule));
	g_assert_false(lattice_lrg_join_rule_from_id(NULL, &rule));
	g_assert_true(lattice_lrg_history_from_id("joined", &history));
	g_assert_cmpint(history, ==, LATTICE_HISTORY_VISIBILITY_JOINED);
	g_assert_false(lattice_lrg_history_from_id("everyone", &history));
	g_assert_cmpstr(lattice_lrg_role_label(100), ==, "Admin");
	g_assert_cmpstr(lattice_lrg_role_label(99), ==, "Moderator");
	g_assert_null(lattice_lrg_role_label(49));
}

/* The room's panel takes no more than leaves the panes readable. */
static void
test_info_width(void)
{
	static const gchar *names[] = { "columns", "rows", "grid", "main", "no-such-layout" };
	gfloat width;
	guint l;
	guint n;
	guint i;

	g_assert_cmpfloat(lattice_lrg_info_width("columns", 1, 0.0f, 10.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 0, 2000.0f, 10.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 99, 2000.0f, 10.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 1, 700.0f, 10.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 1, 710.0f, 10.0f), ==, LATTICE_LRG_INFO_MIN);
	/* one above another they need no more than one */
	g_assert_cmpfloat(lattice_lrg_info_width("rows", 3, 710.0f, 10.0f), ==, LATTICE_LRG_INFO_MIN);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 2, 710.0f, 10.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 3, 954.0f, 12.0f), ==, 0.0f);
	g_assert_cmpfloat(lattice_lrg_info_width("columns", 3, 4000.0f, 10.0f), ==, LATTICE_LRG_INFO_MAX);
	for (l = 0; l < G_N_ELEMENTS(names); l++)
		for (n = 1; n <= LATTICE_LRG_MAX_PANES; n++)
			for (width = 0.0f; width < 3000.0f; width += 13.0f)
			{
				gfloat wide = lattice_lrg_info_width(names[l], n, width, 10.0f);

				if (wide == 0.0f)
					continue;
				g_assert_cmpfloat(width - wide - 10.0f, >=, LATTICE_LRG_INFO_LEAVE);
				for (i = 0; n > 1 && i < n; i++)
					g_assert_cmpfloat(lattice_lrg_tiles_place(names[l], NULL, n, i, width - wide - 10.0f, 1000.0, 10.0).width, >=,
					                  LATTICE_LRG_PANE_MIN_WIDTH);
			}
}

/* In every layout and number the panes fill the area, inside it, without lying over each other. */
static void
test_tiles(void)
{
	static const gchar *names[] = { "columns", "rows", "grid", "main", "no-such-layout" };
	const gdouble w = 1200.0;
	const gdouble h = 800.0;
	const gdouble gap = 10.0;
	guint l;
	guint n;
	guint i;
	guint k;

	for (l = 0; l < G_N_ELEMENTS(names); l++)
		for (n = 1; n <= LATTICE_LRG_MAX_PANES; n++)
		{
			gdouble right = 0.0;
			gdouble bottom = 0.0;

			for (i = 0; i < n; i++)
			{
				LatticeLrgTile a = lattice_lrg_tiles_place(names[l], NULL, n, i, w, h, gap);

				g_assert_cmpfloat(a.width, >, 0.0);
				g_assert_cmpfloat(a.height, >, 0.0);
				g_assert_cmpfloat(a.x, >=, 0.0);
				g_assert_cmpfloat(a.y, >=, 0.0);
				right = MAX(right, a.x + a.width);
				bottom = MAX(bottom, a.y + a.height);
				for (k = 0; k < i; k++)
				{
					LatticeLrgTile b = lattice_lrg_tiles_place(names[l], NULL, n, k, w, h, gap);

					g_assert_true(a.x >= b.x + b.width + gap - 0.01 || b.x >= a.x + a.width + gap - 0.01 ||
					              a.y >= b.y + b.height + gap - 0.01 || b.y >= a.y + a.height + gap - 0.01);
				}
			}
			g_assert_cmpfloat_with_epsilon(right, w, 0.01);
			g_assert_cmpfloat_with_epsilon(bottom, h, 0.01);
		}
	/* less space than the gaps alone: nothing is negative */
	g_assert_cmpfloat(lattice_lrg_tiles_place("columns", NULL, 6, 5, 20.0, 20.0, gap).width, >=, 0.0);
	g_assert_cmpstr(lattice_lrg_tiles_next("columns"), ==, "rows");
	g_assert_cmpstr(lattice_lrg_tiles_next("main"), ==, "columns");
	g_assert_cmpstr(lattice_lrg_tiles_next("?"), ==, "columns");
}

/* Any number of people in any space: inside it, none over another, nobody left out. */
static void
test_call_tiles(void)
{
	static const gdouble sizes[][2] = { { 1200.0, 700.0 }, { 300.0, 900.0 }, { 900.0, 120.0 }, { 40.0, 40.0 } };
	guint s;
	guint n;
	guint i;
	guint k;
	guint strip;

	for (s = 0; s < G_N_ELEMENTS(sizes); s++)
		for (strip = 0; strip < 2; strip++)
			for (n = 1; n <= 25; n++)
				for (i = 0; i < n; i++)
				{
					LatticeLrgTile a = lattice_lrg_call_place(n, i, strip == 1, sizes[s][0], sizes[s][1], 12.0);

					g_assert_cmpfloat(a.width, >=, 1.0);
					g_assert_cmpfloat(a.height, >=, 1.0);
					/* too many for a tiny place are cut, not lost */
					if (s == 3 || (gdouble)n * 13.0 > sizes[s][0])
						continue;
					g_assert_cmpfloat(a.x, >=, -0.01);
					g_assert_cmpfloat(a.x + a.width, <=, sizes[s][0] + 0.01);
					g_assert_cmpfloat(a.y + a.height, <=, sizes[s][1] + 0.01);
					for (k = 0; k < i; k++)
					{
						LatticeLrgTile b = lattice_lrg_call_place(n, k, strip == 1, sizes[s][0], sizes[s][1], 12.0);

						g_assert_true(a.x >= b.x + b.width || b.x >= a.x + a.width || a.y >= b.y + b.height || b.y >= a.y + a.height);
					}
				}
	/* two people on a wide screen sit side by side, on a tall one below each other */
	g_assert_cmpfloat(lattice_lrg_call_place(2, 1, FALSE, 1200.0, 500.0, 12.0).y, ==, 0.0);
	g_assert_cmpfloat(lattice_lrg_call_place(2, 1, FALSE, 400.0, 900.0, 12.0).y, >, 0.0);
	/* nobody, or one too many */
	g_assert_cmpfloat(lattice_lrg_call_place(0, 0, FALSE, 100.0, 100.0, 12.0).width, ==, 0.0);
	g_assert_cmpfloat(lattice_lrg_call_place(2, 2, FALSE, 100.0, 100.0, 12.0).width, ==, 0.0);
}

/* The part of a picture that fills a place has the place's shape and is in the picture. */
static void
test_picture_cover(void)
{
	static const gdouble sizes[][4] = {
		{ 640.0, 480.0, 320.0, 180.0 }, { 480.0, 640.0, 300.0, 300.0 }, { 4096.0, 1.0, 10.0, 200.0 }, { 100.0, 100.0, 100.0, 100.0 }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(sizes); i++)
	{
		LatticeLrgTile t = lattice_lrg_picture_cover(sizes[i][0], sizes[i][1], sizes[i][2], sizes[i][3]);

		g_assert_cmpfloat(t.x, >=, 0.0);
		g_assert_cmpfloat(t.y, >=, 0.0);
		g_assert_cmpfloat(t.x + t.width, <=, sizes[i][0] + 0.01);
		g_assert_cmpfloat(t.y + t.height, <=, sizes[i][1] + 0.01);
		g_assert_cmpfloat(fabs(t.width / t.height - sizes[i][2] / sizes[i][3]), <, 0.01);
	}
	g_assert_cmpfloat(lattice_lrg_picture_cover(0.0, 10.0, 5.0, 5.0).width, ==, 0.0);
	g_assert_cmpfloat(lattice_lrg_picture_cover(10.0, 10.0, 0.0, 5.0).width, ==, 10.0);
}

/* Every square is in one place, whoever sits below, and back again. */
static void
test_chess_squares(void)
{
	guint flip;
	guint row;
	guint col;

	for (flip = 0; flip < 2; flip++)
		for (row = 0; row < 8; row++)
			for (col = 0; col < 8; col++)
			{
				guint r = 9;
				guint c = 9;
				guint sq = lattice_lrg_chess_square(flip == 1, row, col);

				g_assert_cmpuint(sq, <, 64);
				lattice_lrg_chess_place(flip == 1, sq, &r, &c);
				g_assert_cmpuint(r, ==, row);
				g_assert_cmpuint(c, ==, col);
			}
	/* a1 is at the bottom left for white, at the top right for black */
	g_assert_cmpuint(lattice_lrg_chess_square(FALSE, 7, 0), ==, 0);
	g_assert_cmpuint(lattice_lrg_chess_square(TRUE, 0, 7), ==, 0);
}

/* A frame that is not what it says is never drawn; one that is, is. */
static void
test_frame_is_sound(void)
{
	g_assert_true(lattice_lrg_frame_is_sound(4 * 4 * 4, 4, 4, 16, 4096));
	/* rows with something after them, the last one without */
	g_assert_true(lattice_lrg_frame_is_sound(3 * 20 + 16, 4, 4, 20, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(3 * 20 + 15, 4, 4, 20, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(16, 0, 0, 0, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(16, 4, 4, 16, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(16, 4, 1, 4, 4096));
	g_assert_true(lattice_lrg_frame_is_sound(4096 * 4, 4096, 1, 4096 * 4, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(4097 * 4, 4097, 1, 4097 * 4, 4096));
	/* what would run over */
	g_assert_false(lattice_lrg_frame_is_sound(16, G_MAXUINT / 2, G_MAXUINT / 2, G_MAXUINT, 4096));
	g_assert_false(lattice_lrg_frame_is_sound(16, G_MAXUINT / 4 + 2, 1, 4, 4096));
}

/* Every divider is found where it is drawn, moves to the pointer, and leaves room on both sides */
static void
test_tile_edges(void)
{
	static const gchar *names[] = { "columns", "rows", "grid", "main" };
	/* dividers: between columns, between rows, for 2 to 6 panes */
	static const guint wanted[4][5] = { { 1, 2, 3, 4, 5 }, { 1, 2, 3, 4, 5 }, { 1, 2, 2, 3, 3 }, { 1, 2, 3, 4, 5 } };
	const gdouble w = 1600.0;
	const gdouble h = 1000.0;
	const gdouble gap = 12.0;
	guint l;
	guint n;

	for (l = 0; l < G_N_ELEMENTS(names); l++)
		for (n = 1; n <= LATTICE_LRG_MAX_PANES; n++)
		{
			LatticeLrgTileShares shares;
			LatticeLrgTileEdge edge = { 0 };
			g_autoptr(GHashTable) found = g_hash_table_new(g_direct_hash, g_direct_equal);
			gdouble x;
			gdouble y;

			lattice_lrg_tile_shares_init(&shares, names[l]);
			for (y = 1.0; y < h; y += 5.0)
				for (x = 1.0; x < w; x += 5.0)
				{
					gboolean inside = FALSE;
					gboolean on;
					guint i;

					for (i = 0; i < n; i++)
					{
						LatticeLrgTile t = lattice_lrg_tiles_place(names[l], &shares, n, i, w, h, gap);

						inside = inside || (x >= t.x && x < t.x + t.width && y >= t.y && y < t.y + t.height);
					}
					on = lattice_lrg_tiles_edge_at(names[l], &shares, n, w, h, gap, x, y, &edge);
					g_assert_false(on && inside);
					if (on)
						g_hash_table_add(found, GUINT_TO_POINTER(1 + edge.index * 2 + (edge.column ? 1 : 0)));
				}
			g_assert_cmpuint(g_hash_table_size(found), ==, n < 2 ? 0 : wanted[l][n - 2]);
		}
	{
		LatticeLrgTileShares shares;
		LatticeLrgTileEdge edge = { TRUE, 0, 3 };
		LatticeLrgTile last;
		LatticeLrgTile t;

		lattice_lrg_tile_shares_init(&shares, "columns");
		last = lattice_lrg_tiles_place("columns", &shares, 3, 2, w, h, gap);
		lattice_lrg_tiles_move_edge(&shares, &edge, w, gap, 700.0, 280.0);
		t = lattice_lrg_tiles_place("columns", &shares, 3, 0, w, h, gap);
		g_assert_cmpfloat_with_epsilon(t.width, 694.0, 0.01);
		/* only the two beside it */
		t = lattice_lrg_tiles_place("columns", &shares, 3, 2, w, h, gap);
		g_assert_cmpfloat_with_epsilon(t.x, last.x, 0.01);
		g_assert_cmpfloat_with_epsilon(t.width, last.width, 0.01);
		/* never to nothing, on either side */
		lattice_lrg_tiles_move_edge(&shares, &edge, w, gap, -500.0, 280.0);
		g_assert_cmpfloat_with_epsilon(lattice_lrg_tiles_place("columns", &shares, 3, 0, w, h, gap).width, 280.0, 0.01);
		lattice_lrg_tiles_move_edge(&shares, &edge, w, gap, 5000.0, 280.0);
		g_assert_cmpfloat_with_epsilon(lattice_lrg_tiles_place("columns", &shares, 3, 1, w, h, gap).width, 280.0, 0.01);
		/* no space to give: nothing moves */
		lattice_lrg_tile_shares_init(&shares, "columns");
		lattice_lrg_tiles_move_edge(&shares, &edge, 600.0, gap, 100.0, 280.0);
		g_assert_cmpfloat(shares.columns[0], ==, 1.0);
	}
}

static void
test_poll_answers(void)
{
	g_autoptr(GPtrArray) answers = g_ptr_array_new_with_free_func(g_free);
	guint i;

	lattice_lrg_poll_answers_settle(answers);
	g_assert_cmpuint(answers->len, ==, LATTICE_POLL_MIN_ANSWERS);
	g_free(answers->pdata[1]);
	answers->pdata[1] = g_strdup(" tea ");
	lattice_lrg_poll_answers_settle(answers);
	g_assert_cmpuint(answers->len, ==, 2);
	g_assert_cmpstr(answers->pdata[0], ==, "tea");
	g_assert_cmpstr(answers->pdata[1], ==, "");
	g_free(answers->pdata[1]);
	answers->pdata[1] = g_strdup("coffee");
	lattice_lrg_poll_answers_settle(answers);
	g_assert_cmpuint(answers->len, ==, 3);
	g_assert_cmpstr(answers->pdata[2], ==, "");
	/* full: no line for one more */
	for (i = 0; i < LATTICE_POLL_MAX_ANSWERS + 5; i++)
	{
		g_free(answers->pdata[answers->len - 1]);
		answers->pdata[answers->len - 1] = g_strdup_printf("%u", i);
		lattice_lrg_poll_answers_settle(answers);
	}
	g_assert_cmpuint(answers->len, ==, LATTICE_POLL_MAX_ANSWERS);
	g_assert_cmpstr(answers->pdata[answers->len - 1], !=, "");
}

/* The desktop's button layout, and which edge the pointer is on. */
static void
test_frame(void)
{
	LatticeLrgFrameLayout l;

	lattice_lrg_frame_layout("close,minimize,maximize:appmenu", &l);
	g_assert_cmpuint(l.n_left, ==, 3);
	g_assert_cmpuint(l.n_right, ==, 0);
	g_assert_cmpint(l.left[0], ==, LATTICE_LRG_FRAME_CLOSE);
	g_assert_cmpint(l.left[2], ==, LATTICE_LRG_FRAME_MAXIMIZE);
	lattice_lrg_frame_layout("appmenu:close", &l);
	g_assert_cmpuint(l.n_left, ==, 0);
	g_assert_cmpuint(l.n_right, ==, 1);
	lattice_lrg_frame_layout(NULL, &l);
	g_assert_cmpuint(l.n_right, ==, 3);
	/* the same button again and again does not run over */
	lattice_lrg_frame_layout(" close , close,close,close,close:close,icon,minimize", &l);
	g_assert_cmpuint(l.n_left, ==, 1);
	g_assert_cmpuint(l.n_right, ==, 1);
	lattice_lrg_frame_layout("", &l);
	g_assert_cmpuint(l.n_left + l.n_right, ==, 0);

	g_assert_cmpuint(lattice_lrg_frame_edge(500, 300, 1000, 600), ==, 0);
	g_assert_cmpuint(lattice_lrg_frame_edge(500, 2, 1000, 600), ==, 1);
	g_assert_cmpuint(lattice_lrg_frame_edge(500, 598, 1000, 600), ==, 2);
	g_assert_cmpuint(lattice_lrg_frame_edge(2, 300, 1000, 600), ==, 4);
	g_assert_cmpuint(lattice_lrg_frame_edge(998, 300, 1000, 600), ==, 8);
	g_assert_cmpuint(lattice_lrg_frame_edge(12, 2, 1000, 600), ==, 1 | 4);
	g_assert_cmpuint(lattice_lrg_frame_edge(998, 588, 1000, 600), ==, 2 | 8);
	g_assert_cmpuint(lattice_lrg_frame_edge(12, 12, 1000, 600), ==, 0);
	g_assert_cmpuint(lattice_lrg_frame_edge(-5, 300, 1000, 600), ==, 0);
	/* a window smaller than its corners never asks for opposite edges */
	g_assert_cmpuint(lattice_lrg_frame_edge(3, 3, 8, 8) & 3u, !=, 3);
	g_assert_cmpuint(lattice_lrg_frame_edge(3, 3, 8, 8) & 12u, !=, 12);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/lrg/look/contrast", test_contrast);
	g_test_add_func("/lrg/look/every-look-is-readable", test_every_look_is_readable);
	g_test_add_func("/lrg/look/effects", test_effects);
	g_test_add_func("/lrg/sidebar/rows", test_sidebar);
	g_test_add_func("/lrg/sidebar/folding", test_sidebar_folding);
	g_test_add_func("/lrg/keys/names", test_key_names);
	g_test_add_func("/lrg/keys/counts", test_counts);
	g_test_add_func("/lrg/keys/messages", test_message_keys);
	g_test_add_func("/lrg/rows/demo", test_rows);
	g_test_add_func("/lrg/rows/sizes", test_sizes);
	g_test_add_func("/lrg/rows/initials", test_initials);
	g_test_add_func("/lrg/span-runs", test_span_runs);
	g_test_add_func("/lrg/copied-text", test_copied_text);
	g_test_add_func("/lrg/auto-load", test_auto_load);
	g_test_add_func("/lrg/pictures/animation", test_animation);
	g_test_add_func("/lrg/pictures/viewport", test_viewport);
	g_test_add_func("/lrg/pictures/next", test_next_picture);
	g_test_add_func("/lrg/picker/grid", test_grid);
	g_test_add_func("/lrg/picker/items", test_picks);
	g_test_add_func("/lrg/form/preferences", test_prefs_rows);
	g_test_add_func("/lrg/form/moves", test_form_moves);
	g_test_add_func("/lrg/form/scene", test_scene_yaml);
	g_test_add_func("/lrg/room/rows", test_room_rows);
	g_test_add_func("/lrg/room/choices", test_room_choices);
	g_test_add_func("/lrg/panes/tiles", test_tiles);
	g_test_add_func("/lrg/info-width", test_info_width);
	g_test_add_func("/lrg/panes/edges", test_tile_edges);
	g_test_add_func("/lrg/poll/answers", test_poll_answers);
	g_test_add_func("/lrg/call/tiles", test_call_tiles);
	g_test_add_func("/lrg/game/squares", test_chess_squares);
	g_test_add_func("/lrg/call/cover", test_picture_cover);
	g_test_add_func("/lrg/call/frames", test_frame_is_sound);
	g_test_add_func("/lrg/frame", test_frame);
	g_test_add_func("/lrg/emote-limit", test_emote_limit);
	g_test_add_func("/lrg/unsent", test_unsent);
	return g_test_run();
}
