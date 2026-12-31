/* test-model-timeline.c - LatticeTimelineModel and its items-changed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every test watches the model with a spy that applies items-changed to a
 * shadow list (tests/lattice-test-spy.h), so an imprecise signal fails
 * whichever test caused it.
 */

#include <lattice.h>
#include <string.h>

#include "lattice-test-spy.h"

#define ME    "@me:example.org"
#define ALICE "@alice:example.org"
#define BOB   "@bob:example.org"

static gint64
utc_ms(
	gint d,
	gint h,
	gint mi
){
	g_autoptr(GDateTime) dt = g_date_time_new_utc(2026, 12, d, h, mi, 0);

	return g_date_time_to_unix(dt) * 1000;
}

static LatticeEventData *
message(
	const gchar *id,
	const gchar *sender,
	gint64       ts,
	const gchar *body
){
	LatticeEventData *d;

	d = lattice_event_data_new(id, sender, ts, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_body(d, body, NULL);
	return d;
}

static void
append(
	LatticeTimelineModel *m,
	const gchar          *id,
	const gchar          *sender,
	gint64                ts,
	const gchar          *body
){
	g_autoptr(LatticeEventData) d = message(id, sender, ts, body);

	lattice_timeline_model_append_event(m, d);
}

static LatticeTimelineItem *
item_at(
	LatticeTimelineModel *m,
	guint                 pos
){
	LatticeTimelineItem *item;

	item = g_list_model_get_item(G_LIST_MODEL(m), pos);
	g_object_unref(item); /* the model keeps it alive */
	return item;
}

static LatticeTimelineItemKind
kind_at(
	LatticeTimelineModel *m,
	guint                 pos
){
	return lattice_timeline_item_get_kind(item_at(m, pos));
}

static void
setup(void)
{
	g_setenv("TZ", "UTC", TRUE);
}

/* ── structure ───────────────────────────────────────────────────────── */

static void
test_append_runs_and_days(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	Spy spy;

	setup();
	g_assert_true(g_list_model_get_item_type(G_LIST_MODEL(m)) == LATTICE_TYPE_TIMELINE_ITEM);
	spy_init(&spy, G_LIST_MODEL(m));

	append(m, "$1", ALICE, utc_ms(7, 10, 0), "first");
	spy_expect(&spy, 0, 0, 2); /* divider + item */
	g_assert_cmpint(kind_at(m, 0), ==, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER);
	g_assert_true(lattice_timeline_item_is_virtual(item_at(m, 0)));
	g_assert_true(lattice_timeline_item_get_run_start(item_at(m, 1)));

	append(m, "$2", ALICE, utc_ms(7, 10, 1), "second");
	spy_expect(&spy, 2, 0, 1);
	g_assert_false(lattice_timeline_item_get_run_start(item_at(m, 2)));

	append(m, "$3", BOB, utc_ms(7, 10, 2), "bob");
	spy_expect(&spy, 3, 0, 1);
	g_assert_true(lattice_timeline_item_get_run_start(item_at(m, 3)));

	append(m, "$4", BOB, utc_ms(7, 10, 30), "later");
	spy_expect(&spy, 4, 0, 1);
	g_assert_true(lattice_timeline_item_get_run_start(item_at(m, 4)));

	append(m, "$5", BOB, utc_ms(8, 0, 1), "tomorrow");
	spy_expect(&spy, 5, 0, 2);
	g_assert_cmpint(kind_at(m, 5), ==, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER);
	g_assert_true(lattice_timeline_item_get_run_start(item_at(m, 6)));
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 5);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(m)), ==, 7);

	/* a state event breaks the run */
	{
		g_autoptr(LatticeEventData) st = lattice_event_data_new("$6", BOB, utc_ms(8, 0, 2),
		                                                        LATTICE_TIMELINE_ITEM_KIND_STATE);
		lattice_event_data_set_body(st, "Bob changed the topic", NULL);
		lattice_timeline_model_append_event(m, st);
	}
	append(m, "$7", BOB, utc_ms(8, 0, 3), "after state");
	spy_check(&spy);
	g_assert_true(lattice_timeline_item_get_run_start(item_at(m, 8)));
	spy_clear(&spy);
}

static void
test_prepend_and_dividers(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *divider;
	LatticeTimelineItem *old_first;
	Spy spy;

	setup();
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "second");
	divider = item_at(m, 0);
	old_first = item_at(m, 1);
	spy_init(&spy, G_LIST_MODEL(m));

	/* same day, same sender: the divider stays, the old first row joins the run */
	{
		g_autoptr(LatticeEventData) d = message("$1", ALICE, utc_ms(7, 10, 0), "first");

		spy.calls = 0;
		lattice_timeline_model_prepend_event(m, d);
	}
	/* the new row is inserted; the old first row, whose run flag changed
	 * in place, is reported on its own afterwards */
	spy_expect(&spy, 2, 1, 1);
	g_assert_cmpuint(spy.calls, ==, 2);
	g_assert_true(item_at(m, 0) == divider);
	g_assert_true(item_at(m, 2) == old_first);
	g_assert_false(lattice_timeline_item_get_run_start(old_first));
	g_assert_cmpstr(lattice_timeline_item_get_body(item_at(m, 1)), ==, "first");

	/* an earlier day gets its own divider at the top */
	{
		g_autoptr(LatticeEventData) d = message("$0", BOB, utc_ms(6, 23, 0), "yesterday");

		lattice_timeline_model_prepend_event(m, d);
	}
	spy_expect(&spy, 0, 0, 2);
	g_assert_cmpint(kind_at(m, 0), ==, LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER);
	g_assert_true(item_at(m, 2) == divider);

	/* removing the only event of a day removes its divider too */
	g_assert_true(lattice_timeline_model_remove_event(m, "$0"));
	spy_expect(&spy, 0, 2, 0);
	g_assert_false(lattice_timeline_model_remove_event(m, "$nope"));
	g_assert_false(lattice_timeline_model_remove_event(m, NULL));

	lattice_timeline_model_clear(m);
	spy_expect(&spy, 0, 3, 0);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(m)), ==, 0);
	spy_clear(&spy);
}

static void
test_duplicates_and_lookup(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;
	guint pos;
	Spy spy;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "one");
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "two");
	spy_init(&spy, G_LIST_MODEL(m));
	/* the same event from sync and pagination is reloaded, not duplicated */
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "two (again)");
	spy_expect(&spy, 2, 1, 1);
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 2);
	item = lattice_timeline_model_lookup(m, "$2", &pos);
	g_assert_nonnull(item);
	g_assert_cmpuint(pos, ==, 2);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "two (again)");
	g_assert_null(lattice_timeline_model_lookup(m, "$missing", NULL));
	spy_clear(&spy);
}

/* ── edits, redactions, reactions ────────────────────────────────────── */

static void
test_edits(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;
	Spy spy;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "helo");
	append(m, "$2", BOB, utc_ms(7, 10, 1), "hi");
	item = item_at(m, 1);
	spy_init(&spy, G_LIST_MODEL(m));

	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e1", ALICE, utc_ms(7, 10, 5),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "hello", "<b>hello</b><script>x</script>");
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$1", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	spy_expect(&spy, 1, 1, 1);
	g_assert_true(item_at(m, 1) == item);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "hello");
	g_assert_cmpstr(lattice_timeline_item_get_formatted_body(item), ==, "<b>hello</b>");
	g_assert_true(lattice_timeline_item_get_edited(item));
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 2);

	/* someone else cannot edit Alice's message */
	spy.calls = 0;
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e2", BOB, utc_ms(7, 10, 6),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "pwned", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$1", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_cmpuint(spy.calls, ==, 0);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "hello");

	/* an older edit arriving late does not undo a newer one */
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e0", ALICE, utc_ms(7, 10, 2),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "hel", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$1", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_cmpuint(spy.calls, ==, 0);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "hello");

	/* an edit before its target (back-pagination) waits for it */
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e9", BOB, utc_ms(7, 9, 59),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		g_autoptr(LatticeEventData) target = message("$0", BOB, utc_ms(7, 9, 50), "tpyo");

		lattice_event_data_set_body(e, "typo", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$0", NULL);
		lattice_timeline_model_append_event(m, e);
		g_assert_cmpuint(spy.calls, ==, 0);
		lattice_timeline_model_prepend_event(m, target);
		spy_check(&spy);
		g_assert_cmpstr(lattice_timeline_item_get_body(item_at(m, 1)), ==, "typo");
		g_assert_true(lattice_timeline_item_get_edited(item_at(m, 1)));
	}
	spy_clear(&spy);
}

/*
 * An encrypted, verified message: a plaintext edit is refused (its sender
 * cannot be authenticated), and an encrypted edit from an unverified
 * session is shown with that session's trust, not the original's.
 */
static void
test_edit_trust(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;

	setup();
	{
		g_autoptr(LatticeEventData) e = message("$v", ALICE, utc_ms(7, 11, 0), "verified words");

		lattice_event_data_set_encryption(e, TRUE, LATTICE_VERIFICATION_VERIFIED);
		lattice_timeline_model_append_event(m, e);
	}
	item = lattice_timeline_model_lookup(m, "$v", NULL);
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);

	/* a plaintext m.replace claiming Alice (a server can send one) */
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$p", ALICE, utc_ms(7, 11, 1),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "server words", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$v", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "verified words");
	g_assert_false(lattice_timeline_item_get_edited(item));
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);

	/* an encrypted edit from an unverified session: applied, badge lowered */
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$u", ALICE, utc_ms(7, 11, 2),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "new words", NULL);
		lattice_event_data_set_encryption(e, TRUE, LATTICE_VERIFICATION_UNVERIFIED);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$v", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "new words");
	g_assert_true(lattice_timeline_item_get_edited(item));
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNVERIFIED);
	g_assert_nonnull(lattice_timeline_item_get_verification_detail(item));
}

static void
test_redactions(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;
	Spy spy;

	setup();
	{
		g_autoptr(LatticeEventData) img = lattice_event_data_new("$1", ALICE, utc_ms(7, 10, 0),
		                                                         LATTICE_TIMELINE_ITEM_KIND_IMAGE);
		lattice_event_data_set_body(img, "cat.png", NULL);
		lattice_event_data_set_media(img, "mxc://example.org/cat", "image/png", 1234, 64, 48, "LEHV6nWB2yk8pyo0adR*.7kCMdnj");
		lattice_timeline_model_append_event(m, img);
	}
	item = item_at(m, 1);
	g_assert_cmpstr(lattice_timeline_item_get_media_blurhash(item), ==, "LEHV6nWB2yk8pyo0adR*.7kCMdnj");
	g_assert_cmpuint(lattice_timeline_item_get_media_width(item), ==, 64);
	spy_init(&spy, G_LIST_MODEL(m));
	{
		g_autoptr(LatticeEventData) r = lattice_event_data_new("$r", BOB, utc_ms(7, 10, 1),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_relation(r, LATTICE_EVENT_RELATION_REDACTION, "$1", NULL);
		lattice_timeline_model_append_event(m, r);
	}
	spy_expect(&spy, 1, 1, 1);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_REDACTED);
	g_assert_null(lattice_timeline_item_get_body(item));
	g_assert_null(lattice_timeline_item_get_media_mxc(item));
	g_assert_cmpstr(lattice_timeline_item_get_markup(item), ==, "");
	/* a redacted message cannot be edited back */
	spy.calls = 0;
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e", ALICE, utc_ms(7, 10, 2),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "back", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$1", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_cmpuint(spy.calls, ==, 0);
	g_assert_null(lattice_timeline_item_get_body(item));
	spy_clear(&spy);
}

static LatticeReaction *
reaction_at(
	LatticeTimelineItem *item,
	guint                pos
){
	LatticeReaction *r;

	r = g_list_model_get_item(lattice_timeline_item_get_reactions(item), pos);
	g_object_unref(r);
	return r;
}

static void
react(
	LatticeTimelineModel *m,
	const gchar          *id,
	const gchar          *sender,
	const gchar          *target,
	const gchar          *key
){
	g_autoptr(LatticeEventData) d = lattice_event_data_new(id, sender, utc_ms(7, 11, 0),
	                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_event_data_set_relation(d, LATTICE_EVENT_RELATION_ANNOTATION, target, key);
	lattice_timeline_model_append_event(m, d);
}

static void
redact(
	LatticeTimelineModel *m,
	const gchar          *target
){
	g_autoptr(LatticeEventData) d = lattice_event_data_new(NULL, BOB, utc_ms(7, 11, 1),
	                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_event_data_set_relation(d, LATTICE_EVENT_RELATION_REDACTION, target, NULL);
	lattice_timeline_model_append_event(m, d);
}

static void
count_up(
	guint *n
){
	(*n)++;
}

static void
test_reactions(void)
{
	guint notified = 0;
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;
	GListModel *reactions;
	Spy spy;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "react to me");
	item = item_at(m, 1);
	reactions = lattice_timeline_item_get_reactions(item);
	spy_init(&spy, G_LIST_MODEL(m));

	/* a row that is on screen draws again on notify */
	g_signal_connect_swapped(item, "notify::reactions", G_CALLBACK(count_up), &notified);
	react(m, "$r1", BOB, "$1", "\xf0\x9f\x91\x8d");
	spy_expect(&spy, 1, 1, 1);
	g_assert_cmpuint(notified, ==, 1);
	react(m, "$r2", ALICE, "$1", "\xf0\x9f\x91\x8d");
	react(m, "$r3", ME, "$1", "\xf0\x9f\x91\x8d");
	react(m, "$r4", BOB, "$1", "\xf0\x9f\x8e\x89");
	g_assert_cmpuint(g_list_model_get_n_items(reactions), ==, 2);
	g_assert_cmpstr(lattice_reaction_get_key(reaction_at(item, 0)), ==, "\xf0\x9f\x91\x8d");
	g_assert_cmpuint(lattice_reaction_get_count(reaction_at(item, 0)), ==, 3);
	g_assert_true(lattice_reaction_get_mine(reaction_at(item, 0)));
	g_assert_cmpuint(lattice_reaction_get_count(reaction_at(item, 1)), ==, 1);
	g_assert_false(lattice_reaction_get_mine(reaction_at(item, 1)));

	/* the same sender twice, or the same event twice, counts once */
	spy.calls = 0;
	react(m, "$r5", BOB, "$1", "\xf0\x9f\x91\x8d");
	react(m, "$r1", BOB, "$1", "\xf0\x9f\x91\x8d");
	g_assert_cmpuint(spy.calls, ==, 0);
	g_assert_cmpuint(lattice_reaction_get_count(reaction_at(item, 0)), ==, 3);

	/* who they are, without me once I take mine back */
	{
		g_auto(GStrv) senders = lattice_reaction_get_senders(reaction_at(item, 0));

		g_assert_cmpuint(g_strv_length(senders), ==, 3);
		g_assert_true(g_strv_contains((const gchar * const *)senders, ME));
	}

	/* redacting my reaction takes it back */
	notified = 0;
	redact(m, "$r3");
	spy_expect(&spy, 1, 1, 1);
	g_assert_cmpuint(notified, ==, 1);
	g_assert_cmpuint(lattice_reaction_get_count(reaction_at(item, 0)), ==, 2);
	g_assert_false(lattice_reaction_get_mine(reaction_at(item, 0)));
	{
		g_auto(GStrv) senders = lattice_reaction_get_senders(reaction_at(item, 0));

		g_assert_cmpuint(g_strv_length(senders), ==, 2);
		g_assert_false(g_strv_contains((const gchar * const *)senders, ME));
	}
	redact(m, "$r4");
	g_assert_cmpuint(g_list_model_get_n_items(reactions), ==, 1);

	/* a reaction redacted before it arrived never shows */
	redact(m, "$r9");
	react(m, "$r9", BOB, "$1", "\xf0\x9f\x98\x82");
	g_assert_cmpuint(g_list_model_get_n_items(reactions), ==, 1);

	/* reactions to an unknown event wait for it */
	react(m, "$r6", BOB, "$2", "x");
	append(m, "$2", BOB, utc_ms(7, 12, 0), "late target");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(item_at(m, 2))), ==, 1);

	/* control characters never reach a key */
	react(m, "$r7", BOB, "$2", "\x1b[31mred");
	g_assert_cmpstr(lattice_reaction_get_key(reaction_at(item_at(m, 2), 1)), ==, "[31mred");

	/* a custom emoji's key is its picture, whole however long it is ... */
	{
		g_autofree gchar *id = g_strnfill(120, 'a');
		g_autofree gchar *mxc = g_strconcat("mxc://mock.test/", id, NULL);
		g_autofree gchar *bad = g_strconcat("mxc://mock.test/../", id, NULL);
		LatticeReaction *r;

		react(m, "$r10", BOB, "$2", mxc);
		react(m, "$r11", ALICE, "$2", mxc);
		r = reaction_at(item_at(m, 2), 2);
		g_assert_cmpstr(lattice_reaction_get_key(r), ==, mxc);
		g_assert_cmpstr(lattice_reaction_get_image(r), ==, mxc);
		g_assert_cmpuint(lattice_reaction_get_count(r), ==, 2);
		/* ... and nothing else is a picture: text, cut as text is */
		react(m, "$r12", BOB, "$2", bad);
		react(m, "$r13", BOB, "$2", "https://evil.example/x.png");
		r = reaction_at(item_at(m, 2), 3);
		g_assert_null(lattice_reaction_get_image(r));
		g_assert_cmpuint(strlen(lattice_reaction_get_key(r)), ==, LATTICE_REACTION_MAX_TEXT);
		g_assert_null(lattice_reaction_get_image(reaction_at(item_at(m, 2), 4)));
		g_assert_null(lattice_reaction_get_image(reaction_at(item_at(m, 2), 0)));

		/* what is sent is held to the same */
		g_assert_true(lattice_reaction_key_is_valid(mxc));
		g_assert_true(lattice_reaction_key_is_valid("\xf0\x9f\x91\x8d"));
		g_assert_false(lattice_reaction_key_is_valid(NULL));
		g_assert_false(lattice_reaction_key_is_valid(""));
		g_assert_false(lattice_reaction_key_is_valid(bad));
		g_assert_false(lattice_reaction_key_is_valid("mxc://x"));
		g_assert_false(lattice_reaction_key_is_valid("MXC://mock.test/abc"));
		g_assert_false(lattice_reaction_key_is_valid("a\nb"));
		g_assert_false(lattice_reaction_key_is_valid("\xff"));
		g_assert_false(lattice_reaction_key_is_valid(id));
	}

	/* a redacted message loses its reactions */
	redact(m, "$1");
	g_assert_cmpuint(g_list_model_get_n_items(reactions), ==, 0);
	spy_check(&spy);
	spy_clear(&spy);
}

static void
test_pending_is_bounded(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	guint i;

	setup();
	for (i = 0; i < LATTICE_TIMELINE_MAX_PENDING * 2; i++)
	{
		g_autofree gchar *id = g_strdup_printf("$r%u", i);
		g_autofree gchar *target = g_strdup_printf("$t%u", i);

		react(m, id, BOB, target, "x");
	}
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(m)), ==, 0);
	/* the first targets still get theirs; nothing grows past the bound */
	append(m, "$t0", ALICE, utc_ms(7, 10, 0), "t0");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(item_at(m, 1))), ==, 1);
	append(m, "$t2000", ALICE, utc_ms(7, 10, 1), "t2000");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(item_at(m, 2))), ==, 0);
}

/* ── local echo, receipts, the unread marker, replies ────────────────── */

static void
test_local_echo(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *echo;
	Spy spy;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "hi");
	spy_init(&spy, G_LIST_MODEL(m));
	{
		g_autoptr(LatticeEventData) d = message(NULL, ME, utc_ms(7, 10, 1), "sending");

		lattice_event_data_set_txn_id(d, "txn1");
		g_assert_true(lattice_timeline_model_add_local_echo(m, d));
		g_assert_false(lattice_timeline_model_add_local_echo(m, d)); /* txn already in use */
	}
	spy_expect(&spy, 2, 0, 1);
	echo = item_at(m, 2);
	g_assert_cmpint(lattice_timeline_item_get_send_state(echo), ==, LATTICE_SEND_STATE_SENDING);
	g_assert_true(lattice_timeline_item_get_is_own(echo));
	g_assert_null(lattice_timeline_item_get_event_id(echo));

	/* a message arriving from someone else in between */
	append(m, "$2", BOB, utc_ms(7, 10, 2), "meanwhile");
	spy_expect(&spy, 3, 0, 1);

	/* the remote echo takes over in place */
	{
		g_autoptr(LatticeEventData) d = message("$3", ME, utc_ms(7, 10, 3), "sending");

		lattice_event_data_set_txn_id(d, "txn1");
		lattice_timeline_model_append_event(m, d);
	}
	spy_expect(&spy, 2, 1, 1);
	g_assert_true(item_at(m, 2) == echo);
	g_assert_cmpstr(lattice_timeline_item_get_event_id(echo), ==, "$3");
	g_assert_cmpint(lattice_timeline_item_get_send_state(echo), ==, LATTICE_SEND_STATE_SENT);
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 3);
	g_assert_true(lattice_timeline_model_lookup(m, "$3", NULL) == echo);

	/* a failed send */
	{
		g_autoptr(LatticeEventData) d = message(NULL, NULL, utc_ms(7, 10, 4), "doomed");

		lattice_event_data_set_txn_id(d, "txn2");
		g_assert_true(lattice_timeline_model_add_local_echo(m, d));
	}
	g_assert_true(lattice_timeline_model_set_send_state(m, "txn2", LATTICE_SEND_STATE_FAILED));
	spy_expect(&spy, 4, 1, 1);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item_at(m, 4)), ==, LATTICE_SEND_STATE_FAILED);
	g_assert_cmpstr(lattice_timeline_item_get_sender_id(item_at(m, 4)), ==, ME);
	g_assert_false(lattice_timeline_model_set_send_state(m, "nope", LATTICE_SEND_STATE_FAILED));
	{
		g_autoptr(LatticeEventData) d = message(NULL, ME, 0, "no txn");

		g_assert_false(lattice_timeline_model_add_local_echo(m, d));
	}
	spy_clear(&spy);
}

/*
 * The server's copy of an own message can arrive before the send's
 * answer and without the transaction id (servers give it only to the
 * session that sent it; a refreshed access token can count as another).
 * It is added as its own row; when the echo then learns the same event
 * id, the echo goes instead of becoming a second row: the message shows
 * once.  It once stayed twice until the room was reopened.
 */
static void
test_remote_copy_before_answer(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	guint i;
	guint copies;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "hi");
	{
		g_autoptr(LatticeEventData) d = message(NULL, ME, utc_ms(7, 10, 1), "can you send it again");

		lattice_event_data_set_txn_id(d, "txn1");
		g_assert_true(lattice_timeline_model_add_local_echo(m, d));
	}
	/* the copy from sync, no transaction id */
	append(m, "$own", ME, utc_ms(7, 10, 2), "can you send it again");
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 3);
	/* the send's answer: the echo is $own */
	{
		g_autoptr(LatticeEventData) d = message("$own", ME, utc_ms(7, 10, 2), "can you send it again");

		lattice_event_data_set_txn_id(d, "txn1");
		lattice_timeline_model_append_event(m, d);
	}
	g_assert_cmpuint(lattice_timeline_model_get_n_events(m), ==, 2);
	copies = 0;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(m)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(m), i);

		if (g_strcmp0(lattice_timeline_item_get_body(item), "can you send it again") == 0)
			copies++;
	}
	g_assert_cmpuint(copies, ==, 1);
	g_assert_nonnull(lattice_timeline_model_lookup(m, "$own", NULL));
	/* the transaction id is gone with the echo: nothing left to fail */
	g_assert_false(lattice_timeline_model_set_send_state(m, "txn1", LATTICE_SEND_STATE_FAILED));
}

static void
test_unread_marker_and_receipts(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	const gchar * const *read_by;
	Spy spy;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "a");
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "b");
	append(m, "$3", BOB, utc_ms(7, 10, 2), "c");
	spy_init(&spy, G_LIST_MODEL(m));

	lattice_timeline_model_set_fully_read(m, "$2");
	spy_expect(&spy, 3, 0, 1);
	g_assert_cmpint(kind_at(m, 3), ==, LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER);
	g_assert_cmpstr(lattice_timeline_model_get_fully_read(m), ==, "$2");

	lattice_timeline_model_set_fully_read(m, "$3"); /* the last event: no marker */
	spy_expect(&spy, 3, 1, 0);
	lattice_timeline_model_set_fully_read(m, "$1");
	spy_expect(&spy, 2, 0, 1);
	lattice_timeline_model_set_fully_read(m, NULL);
	spy_expect(&spy, 2, 1, 0);

	/* what the user sends is not new to them; what follows it is */
	{
		g_autoptr(LatticeTimelineModel) own = lattice_timeline_model_new(ME);

		append(own, "$1", BOB, utc_ms(7, 10, 0), "a");
		lattice_timeline_model_set_fully_read(own, "$1");
		append(own, "$2", ME, utc_ms(7, 10, 1), "b");
		append(own, "$3", ME, utc_ms(7, 10, 2), "c");
		g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(own)), ==, 4);
		append(own, "$4", BOB, utc_ms(7, 10, 3), "d");
		g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(own)), ==, 6);
		g_assert_cmpint(kind_at(own, 4), ==, LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER);
	}

	lattice_timeline_model_set_receipt(m, BOB, "$2");
	spy_expect(&spy, 2, 1, 1);
	lattice_timeline_model_set_receipt(m, ALICE, "$2");
	lattice_timeline_model_set_receipt(m, ME, "$2"); /* own receipt is never listed */
	read_by = lattice_timeline_item_get_read_by(item_at(m, 2));
	g_assert_cmpuint(g_strv_length((gchar **)read_by), ==, 2);
	g_assert_cmpstr(read_by[0], ==, ALICE);
	g_assert_cmpstr(read_by[1], ==, BOB);

	lattice_timeline_model_set_receipt(m, BOB, "$3");
	spy_check(&spy);
	g_assert_cmpuint(g_strv_length((gchar **)lattice_timeline_item_get_read_by(item_at(m, 2))), ==, 1);
	g_assert_cmpstr(lattice_timeline_item_get_read_by(item_at(m, 3))[0], ==, BOB);
	lattice_timeline_model_set_receipt(m, BOB, NULL);
	g_assert_cmpuint(g_strv_length((gchar **)lattice_timeline_item_get_read_by(item_at(m, 3))), ==, 0);
	spy_clear(&spy);
}

static void
test_replies(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *reply;
	Spy spy;

	setup();
	spy_init(&spy, G_LIST_MODEL(m));
	{
		g_autoptr(LatticeEventData) d = message("$2", BOB, utc_ms(7, 10, 5), "agreed");

		lattice_event_data_set_sender_profile(d, "Bob", "mxc://example.org/bob");
		lattice_event_data_set_reply(d, "$1", "$root");
		lattice_timeline_model_append_event(m, d);
	}
	reply = item_at(m, 1);
	g_assert_null(lattice_timeline_item_get_reply_preview(reply));
	g_assert_cmpstr(lattice_timeline_item_get_reply_to(reply), ==, "$1");
	g_assert_cmpstr(lattice_timeline_item_get_thread_root(reply), ==, "$root");
	g_assert_cmpstr(lattice_timeline_item_get_avatar_mxc(reply), ==, "mxc://example.org/bob");

	/* the replied-to event arrives by back-pagination */
	{
		g_autoptr(LatticeEventData) d = message("$1", ALICE, utc_ms(7, 10, 0), "<b>tea</b>?\nsecond line");

		lattice_event_data_set_sender_profile(d, "Alice\xe2\x80\xae", NULL);
		lattice_timeline_model_prepend_event(m, d);
	}
	spy_check(&spy);
	g_assert_cmpstr(lattice_timeline_item_get_reply_preview(reply), ==, "Alice: <b>tea</b>?");

	/* the preview follows edits and redactions of its target */
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e", ALICE, utc_ms(7, 10, 6),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(e, "coffee?", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$1", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	spy_check(&spy);
	g_assert_cmpstr(lattice_timeline_item_get_reply_preview(reply), ==, "Alice: coffee?");
	redact(m, "$1");
	g_assert_cmpstr(lattice_timeline_item_get_reply_preview(reply), ==, "Alice: (deleted)");
	g_assert_true(lattice_timeline_model_remove_event(m, "$1"));
	g_assert_null(lattice_timeline_item_get_reply_preview(reply));
	spy_check(&spy);
	spy_clear(&spy);
}

/* ── rendering inside the model ──────────────────────────────────────── */

static void
test_rendered_content(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *html;
	LatticeTimelineItem *plain;
	LatticeTimelineItem *emoji;
	LatticeTimelineItem *own;
	gchar *markup;

	setup();
	lattice_timeline_model_set_monospace_family(m, "Iosevka");
	{
		g_autoptr(LatticeEventData) d = message("$1", ALICE, utc_ms(7, 10, 0), "fallback");

		lattice_event_data_set_body(d, "fallback", "<mx-reply>quoted</mx-reply><code>x</code>"
		                                           "<img src=\"https://track.example/p.gif\" alt=\"px\">");
		lattice_event_data_set_encryption(d, TRUE, LATTICE_VERIFICATION_UNVERIFIED);
		lattice_event_data_set_media(d, NULL, NULL, 0, 0, 0, "not-a-hash");
		lattice_timeline_model_append_event(m, d);
	}
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "<i>not html</i> https://example.org");
	append(m, "$3", ALICE, utc_ms(7, 10, 2), "\xf0\x9f\x8e\x89\xf0\x9f\x8e\x89");
	append(m, "$4", ME, utc_ms(7, 10, 3), "mine");
	html = item_at(m, 1);
	plain = item_at(m, 2);
	emoji = item_at(m, 3);
	own = item_at(m, 4);

	g_assert_cmpstr(lattice_timeline_item_get_formatted_body(html), ==, "<code>x</code>px");
	g_assert_cmpstr(lattice_rich_text_get_text(lattice_timeline_item_get_rich_text(html)), ==, "x[image: px]");
	/* the code font is a Pango description (family and size) */
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(html), "font=\"Iosevka\""));
	g_assert_true(lattice_timeline_item_get_encrypted(html));
	g_assert_cmpint(lattice_timeline_item_get_verification(html), ==, LATTICE_VERIFICATION_UNVERIFIED);
	g_assert_null(lattice_timeline_item_get_media_blurhash(html));

	g_assert_null(lattice_timeline_item_get_formatted_body(plain));
	g_assert_true(g_str_has_prefix(lattice_timeline_item_get_markup(plain), "&lt;i&gt;not html&lt;/i&gt; <a href="));
	g_assert_false(lattice_timeline_item_get_big_emoji(plain));
	g_assert_true(lattice_timeline_item_get_big_emoji(emoji));
	g_assert_true(lattice_timeline_item_get_is_own(own));
	g_assert_false(lattice_timeline_item_get_is_own(plain));
	g_assert_cmpstr(lattice_timeline_item_get_sender_name(plain), ==, ALICE);

	/* properties mirror the getters */
	g_object_get(plain, "markup", &markup, NULL);
	g_assert_cmpstr(markup, ==, lattice_timeline_item_get_markup(plain));
	g_free(markup);

	/* re-grouping with a different gap */
	g_assert_false(lattice_timeline_item_get_run_start(plain));
	lattice_timeline_model_set_run_gap(m, 30 * 1000);
	g_assert_true(lattice_timeline_item_get_run_start(plain));
}

static void
test_replace_event(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	LatticeTimelineItem *item;
	Spy spy;

	setup();
	{
		g_autoptr(LatticeEventData) d = lattice_event_data_new("$1", ALICE, utc_ms(7, 10, 0),
		                                                       LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE);
		lattice_event_data_set_encryption(d, TRUE, LATTICE_VERIFICATION_UNKNOWN_DEVICE);
		lattice_timeline_model_append_event(m, d);
	}
	react(m, "$r", BOB, "$1", "+");
	item = item_at(m, 1);
	spy_init(&spy, G_LIST_MODEL(m));
	{
		g_autoptr(LatticeEventData) d = message("$1", ALICE, utc_ms(7, 10, 0), "decrypted at last");

		lattice_event_data_set_encryption(d, TRUE, LATTICE_VERIFICATION_VERIFIED);
		g_assert_true(lattice_timeline_model_replace_event(m, d));
	}
	spy_expect(&spy, 1, 1, 1);
	g_assert_true(item_at(m, 1) == item);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "decrypted at last");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(item)), ==, 1);
	{
		g_autoptr(LatticeEventData) d = message("$9", ALICE, 0, "x");

		g_assert_false(lattice_timeline_model_replace_event(m, d));
	}
	spy_clear(&spy);
}

/* Random operations never desynchronise a list widget. */
static void
test_random_operations(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	GRand *rand;
	Spy spy;
	guint i;
	const gchar *senders[] = { ME, ALICE, BOB };

	setup();
	spy_init(&spy, G_LIST_MODEL(m));
	rand = g_rand_new_with_seed(7);
	for (i = 0; i < 600; i++)
	{
		g_autofree gchar *id = g_strdup_printf("$%u", (guint)g_rand_int_range(rand, 0, 120));
		g_autofree gchar *target = g_strdup_printf("$%u", (guint)g_rand_int_range(rand, 0, 120));
		const gchar *sender = senders[g_rand_int_range(rand, 0, 3)];
		gint64 ts = utc_ms(7, 0, 0) + (gint64)g_rand_int_range(rand, 0, 3 * 24 * 60) * 60000;

		switch (g_rand_int_range(rand, 0, 8))
		{
		case 0:
		case 1:
			append(m, id, sender, ts, "msg");
			break;
		case 2:
		{
			g_autoptr(LatticeEventData) d = message(id, sender, ts, "old");

			lattice_timeline_model_prepend_event(m, d);
			break;
		}
		case 3:
			react(m, id, sender, target, "k");
			break;
		case 4:
			redact(m, target);
			break;
		case 5:
			lattice_timeline_model_remove_event(m, target);
			break;
		case 6:
			lattice_timeline_model_set_fully_read(m, target);
			break;
		default:
			lattice_timeline_model_set_receipt(m, sender, target);
			break;
		}
		spy_check(&spy);
	}
	g_rand_free(rand);
	spy_clear(&spy);
}

/* Link previews: hostile strings cleaned, mxc:// images only, which link is asked. */
/* @event_id's row with @body, as the server sends it again */
static void
replace(
	LatticeTimelineModel    *m,
	const gchar             *event_id,
	LatticeTimelineItemKind  kind,
	const gchar             *body
){
	g_autoptr(LatticeEventData) e = lattice_event_data_new(event_id, ALICE, utc_ms(7, 10, 0), kind);

	lattice_event_data_set_body(e, body, NULL);
	g_assert_true(lattice_timeline_model_replace_event(m, e));
}

/* A preview goes with the link it is of: when the message is deleted or
 * edited, by an event of its own or loaded again; and one that arrives
 * after that is not shown. */
static void
test_url_preview_stale(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	g_autoptr(LatticeUrlPreview) p = lattice_url_preview_new("https://example.org/a", "A page", NULL, NULL, NULL, 0, 0);
	LatticeTimelineItem *item;

	setup();
	append(m, "$1", ALICE, utc_ms(7, 10, 0), "see https://example.org/a");
	append(m, "$2", ALICE, utc_ms(7, 10, 1), "and https://example.org/a");
	item = item_at(m, 1);
	g_assert_true(lattice_timeline_model_set_url_preview(m, "$1", p));
	g_assert_true(lattice_timeline_item_get_url_preview(item) == p);

	/* the same link in other words: kept */
	replace(m, "$1", LATTICE_TIMELINE_ITEM_KIND_TEXT, "look at https://example.org/a");
	g_assert_true(lattice_timeline_item_get_url_preview(item) == p);
	replace(m, "$1", LATTICE_TIMELINE_ITEM_KIND_TEXT, "never mind");
	g_assert_null(lattice_timeline_item_get_url_preview(item));
	/* the answer comes late */
	g_assert_true(lattice_timeline_model_set_url_preview(m, "$1", p));
	g_assert_null(lattice_timeline_item_get_url_preview(item));

	replace(m, "$1", LATTICE_TIMELINE_ITEM_KIND_TEXT, "see https://example.org/a");
	g_assert_true(lattice_timeline_model_set_url_preview(m, "$1", p));
	replace(m, "$1", LATTICE_TIMELINE_ITEM_KIND_REDACTED, NULL);
	g_assert_null(lattice_timeline_item_get_url_preview(item));
	g_assert_true(lattice_timeline_model_set_url_preview(m, "$1", p));
	g_assert_null(lattice_timeline_item_get_url_preview(item));

	/* an edit as an event of its own */
	item = item_at(m, 2);
	g_assert_true(lattice_timeline_model_set_url_preview(m, "$2", p));
	g_assert_true(lattice_timeline_item_get_url_preview(item) == p);
	{
		g_autoptr(LatticeEventData) e = lattice_event_data_new("$e", ALICE, utc_ms(7, 10, 5),
		                                                       LATTICE_TIMELINE_ITEM_KIND_TEXT);

		lattice_event_data_set_body(e, "https://example.org/b", NULL);
		lattice_event_data_set_relation(e, LATTICE_EVENT_RELATION_REPLACE, "$2", NULL);
		lattice_timeline_model_append_event(m, e);
	}
	g_assert_null(lattice_timeline_item_get_url_preview(item));
}

static void
test_url_preview_values(void)
{
	g_autoptr(LatticeUrlPreview) p = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *long_title = g_strnfill(500, 'x');

	p = lattice_url_preview_new("https://example.org/", "Title\n\twith\x1b[31m escapes\xe2\x80\xae", NULL, NULL,
	                            "https://tracker.example/pixel.png", 10, 10);
	g_assert_nonnull(p);
	g_assert_cmpstr(lattice_url_preview_get_title(p), ==, "Title with [31m escapes");
	g_assert_null(lattice_url_preview_get_image_mxc(p));
	g_assert_cmpint(lattice_url_preview_get_image_width(p), ==, 0);
	g_clear_object(&p);

	p = lattice_url_preview_new("https://example.org/", long_title, NULL, NULL, "mxc://example.org/a b", 1, 1);
	g_assert_cmpuint(g_utf8_strlen(lattice_url_preview_get_title(p), -1), ==, LATTICE_URL_PREVIEW_MAX_TITLE + 1);
	g_assert_null(lattice_url_preview_get_image_mxc(p));
	g_clear_object(&p);

	/* nothing to show, or not an http(s) link: no preview */
	g_assert_null(lattice_url_preview_new("https://example.org/", "  \n ", NULL, "", NULL, 0, 0));
	g_assert_null(lattice_url_preview_new("javascript:alert(1)", "x", NULL, NULL, NULL, 0, 0));
	g_assert_null(lattice_url_preview_new(NULL, "x", NULL, NULL, NULL, 0, 0));

	/* the first real link, not a permalink nor inside code */
	link = lattice_url_preview_find_link("see https://matrix.to/#/@a:b and `https://code.example` then "
	                                     "https://example.org/x.");
	g_assert_cmpstr(link, ==, "https://example.org/x");
	g_clear_pointer(&link, g_free);
	g_assert_null(lattice_url_preview_find_link("no links, mxc://example.org/x"));
	g_assert_null(lattice_url_preview_find_link(NULL));
}

/* The message cursor: what it stops on, its steps, its ends. */
static void
test_cursor(void)
{
	g_autoptr(LatticeTimelineModel) m = lattice_timeline_model_new(ME);
	GListModel *list = G_LIST_MODEL(m);
	gint first;
	gint second;
	gint last;

	/* nothing to select */
	g_assert_cmpint(lattice_timeline_cursor_step(list, -1, -1, 1), ==, -1);
	g_assert_cmpint(lattice_timeline_cursor_end(list, TRUE), ==, -1);
	g_assert_cmpint(lattice_timeline_cursor_find(list, NULL), ==, -1);

	append(m, "$1", ALICE, utc_ms(1, 10, 0), "one");
	append(m, "$2", BOB, utc_ms(1, 10, 1), "two");
	{
		g_autoptr(LatticeEventData) d = lattice_event_data_new("$s", BOB, utc_ms(2, 9, 0),
		                                                       LATTICE_TIMELINE_ITEM_KIND_STATE);

		lattice_event_data_set_body(d, "Bob changed the topic", NULL);
		lattice_timeline_model_append_event(m, d);
	}
	append(m, "$3", ALICE, utc_ms(2, 10, 0), "three");
	first = lattice_timeline_cursor_find(list, "$1");
	second = lattice_timeline_cursor_find(list, "$2");
	last = lattice_timeline_cursor_find(list, "$3");
	g_assert_cmpint(first, >=, 0);
	g_assert_cmpint(lattice_timeline_cursor_find(list, "$nobody"), ==, -1);

	/* the day dividers and the topic change are passed over */
	g_assert_false(lattice_timeline_cursor_accepts(item_at(m, 0)));
	g_assert_cmpint(last - second, >, 1);
	g_assert_cmpint(lattice_timeline_cursor_step(list, second, -1, 1), ==, last);
	g_assert_cmpint(lattice_timeline_cursor_step(list, last, -1, -1), ==, second);
	g_assert_cmpint(lattice_timeline_cursor_step(list, last, -1, -2), ==, first);

	/* it stops at the ends, however far it is sent */
	g_assert_cmpint(lattice_timeline_cursor_step(list, first, -1, -1), ==, first);
	g_assert_cmpint(lattice_timeline_cursor_step(list, second, -1, G_MAXINT), ==, last);
	g_assert_cmpint(lattice_timeline_cursor_step(list, second, -1, G_MININT), ==, first);
	g_assert_cmpint(lattice_timeline_cursor_end(list, FALSE), ==, first);
	g_assert_cmpint(lattice_timeline_cursor_end(list, TRUE), ==, last);

	/* with nothing selected the first step is the message being read */
	g_assert_cmpint(lattice_timeline_cursor_step(list, -1, second, 1), ==, second);
	g_assert_cmpint(lattice_timeline_cursor_step(list, -1, second, -2), ==, first);
	g_assert_cmpint(lattice_timeline_cursor_step(list, -1, -1, -1), ==, last);
	g_assert_cmpint(lattice_timeline_cursor_step(list, -1, 0, -1), ==, first);
	g_assert_cmpint(lattice_timeline_cursor_step(list, 9999, 9999, 1), ==, last);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/timeline/append-runs-days", test_append_runs_and_days);
	g_test_add_func("/timeline/prepend-dividers", test_prepend_and_dividers);
	g_test_add_func("/timeline/duplicates", test_duplicates_and_lookup);
	g_test_add_func("/timeline/edits", test_edits);
	g_test_add_func("/timeline/edit-trust", test_edit_trust);
	g_test_add_func("/timeline/redactions", test_redactions);
	g_test_add_func("/timeline/reactions", test_reactions);
	g_test_add_func("/timeline/pending-bounded", test_pending_is_bounded);
	g_test_add_func("/timeline/local-echo", test_local_echo);
	g_test_add_func("/timeline/remote-copy-before-answer", test_remote_copy_before_answer);
	g_test_add_func("/timeline/marker-receipts", test_unread_marker_and_receipts);
	g_test_add_func("/timeline/replies", test_replies);
	g_test_add_func("/timeline/rendered", test_rendered_content);
	g_test_add_func("/timeline/replace", test_replace_event);
	g_test_add_func("/timeline/random", test_random_operations);
	g_test_add_func("/timeline/url-preview-values", test_url_preview_values);
	g_test_add_func("/timeline/url-preview-stale", test_url_preview_stale);
	g_test_add_func("/timeline/cursor", test_cursor);
	return g_test_run();
}
