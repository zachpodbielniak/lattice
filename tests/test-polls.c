/* test-polls.c - polls (MSC3381): the model, the controller, the bridge, the demo
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticePoll's decisions (labels and percentages only while results
 * are visible, winners of an ended poll, the selection a click makes,
 * what a new poll may look like), the chat controller's poll calls and
 * /poll, and a real MatrixClient against the in-process mock homeserver:
 * a synced poll with votes becomes a live LatticePoll on its row, votes
 * arriving later change it in place, and start / vote / end leave as the
 * right requests (method, path, body).  The demo account plays the
 * server for votes.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define POLL_ROOM "!polls:mock.test"

/* ── the model ───────────────────────────────────────────────────────── */

static LatticePoll *
sample_poll(
	LatticePollKind kind,
	guint           max
){
	LatticePoll *poll;

	poll = lattice_poll_new("$p", "@bob:mock.test", "Steak \x07or \xe2\x80\xae" "bacon?\nreally", kind, max);
	g_assert_true(lattice_poll_add_answer(poll, "steak", "Steak"));
	g_assert_true(lattice_poll_add_answer(poll, "bacon", "Bacon"));
	g_assert_true(lattice_poll_add_answer(poll, "eggs", "Eggs"));
	return poll;
}

static LatticePollAnswer *
answer(
	LatticePoll *poll,
	const gchar *id
){
	LatticePollAnswer *a = lattice_poll_lookup_answer(poll, id);

	g_assert_nonnull(a);
	return a;
}

static void
on_changed_count(
	LatticePoll *poll,
	gpointer     user_data
){
	(void)poll;
	(*(guint *)user_data)++;
}

static void
test_model(void)
{
	g_autoptr(LatticePoll) poll = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *bar = NULL;
	static const gchar * const mine[] = { "bacon", "nope", NULL };
	guint changes;

	poll = sample_poll(LATTICE_POLL_KIND_DISCLOSED, 1);
	/* untrusted text: one line, no controls or bidi overrides */
	g_assert_cmpstr(lattice_poll_get_question(poll), ==, "Steak or bacon? really");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_poll_get_answers(poll)), ==, 3);
	/* duplicate and empty ids are refused */
	g_assert_false(lattice_poll_add_answer(poll, "steak", "Again"));
	g_assert_false(lattice_poll_add_answer(poll, "", "Empty"));
	g_assert_false(lattice_poll_add_answer(poll, NULL, "Null"));

	changes = 0;
	g_signal_connect(poll, "changed", G_CALLBACK(on_changed_count), &changes);
	lattice_poll_set_answer_count(poll, "steak", 1);
	lattice_poll_set_answer_count(poll, "bacon", 3);
	lattice_poll_set_answer_count(poll, "ghost", 9);   /* unknown: ignored */
	lattice_poll_set_own_selections(poll, mine);
	lattice_poll_set_state(poll, 4, FALSE, TRUE);
	g_assert_cmpuint(changes, >=, 3);
	changes = 0;
	lattice_poll_set_state(poll, 4, FALSE, TRUE);      /* same: no signal */
	g_assert_cmpuint(changes, ==, 0);

	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "bacon")), ==, 3);
	g_assert_cmpuint(lattice_poll_answer_get_percent(answer(poll, "bacon")), ==, 75);
	g_assert_cmpuint(lattice_poll_answer_get_percent(answer(poll, "steak")), ==, 25);
	g_assert_true(lattice_poll_answer_get_selected(answer(poll, "bacon")));
	g_assert_false(lattice_poll_answer_get_winning(answer(poll, "bacon")));   /* not ended */
	g_assert_true(lattice_poll_get_has_voted(poll));
	label = lattice_poll_dup_answer_label(poll, answer(poll, "bacon"));
	g_assert_cmpstr(label, ==, "Bacon · 3 votes (75%)");
	g_clear_pointer(&label, g_free);
	label = lattice_poll_dup_answer_label(poll, answer(poll, "steak"));
	g_assert_cmpstr(label, ==, "Steak · 1 vote (25%)");
	summary = lattice_poll_dup_summary(poll);
	g_assert_cmpstr(summary, ==, "4 votes · you voted");
	g_clear_pointer(&summary, g_free);

	/* ended: winners and final results; no more voting or ending */
	lattice_poll_set_can_end(poll, TRUE);
	g_assert_true(lattice_poll_get_can_end(poll));
	lattice_poll_set_state(poll, 4, TRUE, TRUE);
	g_assert_true(lattice_poll_answer_get_winning(answer(poll, "bacon")));
	g_assert_false(lattice_poll_answer_get_winning(answer(poll, "eggs")));
	g_assert_false(lattice_poll_can_vote(poll));
	g_assert_false(lattice_poll_get_can_end(poll));
	summary = lattice_poll_dup_summary(poll);
	g_assert_cmpstr(summary, ==, "Final results · 4 votes");
	g_clear_pointer(&summary, g_free);

	/* the terminal bar */
	bar = lattice_poll_format_bar(50, 4);
	g_assert_cmpstr(bar, ==, "██░░");
	g_clear_pointer(&bar, g_free);
	bar = lattice_poll_format_bar(250, 2);
	g_assert_cmpstr(bar, ==, "██");
}

static void
test_undisclosed(void)
{
	g_autoptr(LatticePoll) poll = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *summary = NULL;

	poll = sample_poll(LATTICE_POLL_KIND_UNDISCLOSED, 1);
	/* hidden until it ends, whatever the source counted */
	g_assert_false(lattice_poll_get_results_visible(poll));
	lattice_poll_set_answer_count(poll, "eggs", 2);
	lattice_poll_set_state(poll, 2, FALSE, FALSE);
	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "eggs")), ==, 0);
	g_assert_cmpuint(lattice_poll_answer_get_percent(answer(poll, "eggs")), ==, 0);
	label = lattice_poll_dup_answer_label(poll, answer(poll, "eggs"));
	g_assert_cmpstr(label, ==, "Eggs");
	g_clear_pointer(&label, g_free);
	summary = lattice_poll_dup_summary(poll);
	g_assert_cmpstr(summary, ==, "2 votes · results when the poll ends");
	g_clear_pointer(&summary, g_free);

	/* ending reveals the counts kept meanwhile */
	lattice_poll_set_state(poll, 2, TRUE, TRUE);
	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "eggs")), ==, 2);
	g_assert_cmpuint(lattice_poll_answer_get_percent(answer(poll, "eggs")), ==, 100);
	g_assert_true(lattice_poll_answer_get_winning(answer(poll, "eggs")));
	label = lattice_poll_dup_answer_label(poll, answer(poll, "eggs"));
	g_assert_cmpstr(label, ==, "Eggs · 2 votes (100%)");
}

static void
test_selection(void)
{
	g_autoptr(LatticePoll) single = NULL;
	g_autoptr(LatticePoll) multi = NULL;
	g_autoptr(LatticePoll) draft = NULL;
	g_auto(GStrv) sel = NULL;
	g_autoptr(GError) error = NULL;
	static const gchar * const two[] = { "steak", "bacon", NULL };

	/* single choice: the click replaces the vote */
	single = sample_poll(LATTICE_POLL_KIND_DISCLOSED, 1);
	sel = lattice_poll_toggle_selection(single, "bacon", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(sel), ==, 1);
	g_assert_cmpstr(sel[0], ==, "bacon");
	g_clear_pointer(&sel, g_strfreev);
	g_assert_null(lattice_poll_toggle_selection(single, "ghost", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* multiple choice: toggles, up to the maximum */
	multi = sample_poll(LATTICE_POLL_KIND_DISCLOSED, 2);
	g_assert_cmpuint(lattice_poll_get_max_selections(multi), ==, 2);
	lattice_poll_set_own_selections(multi, two);
	g_assert_null(lattice_poll_toggle_selection(multi, "eggs", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	sel = lattice_poll_toggle_selection(multi, "steak", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_strv_length(sel), ==, 1);
	g_assert_cmpstr(sel[0], ==, "bacon");
	g_clear_pointer(&sel, g_strfreev);

	/* ended: refused */
	lattice_poll_set_state(single, 0, TRUE, TRUE);
	g_assert_null(lattice_poll_toggle_selection(single, "steak", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* a draft (no event) cannot be voted in; max is clamped to answers */
	draft = lattice_poll_new(NULL, NULL, "Q", LATTICE_POLL_KIND_DISCLOSED, 9);
	lattice_poll_add_answer(draft, "1", "A");
	lattice_poll_add_answer(draft, "2", "B");
	g_assert_cmpuint(lattice_poll_get_max_selections(draft), ==, 2);
	g_assert_false(lattice_poll_can_vote(draft));
}

static void
test_check_new(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *long_q = g_strnfill(LATTICE_POLL_MAX_QUESTION + 1, 'q');
	g_autofree gchar *long_a = g_strnfill(LATTICE_POLL_MAX_ANSWER + 1, 'a');
	static const gchar * const ok[] = { "A", "B", NULL };
	static const gchar * const one[] = { "A", NULL };
	static const gchar * const dup[] = { "Yes", " yes ", NULL };
	static const gchar * const empty[] = { "A", "  ", NULL };
	static const gchar * const bad_utf8[] = { "A", "\xff\xfe", NULL };
	const gchar *too_long[] = { "A", long_a, NULL };
	const gchar *many[LATTICE_POLL_MAX_ANSWERS + 2];
	gchar names[LATTICE_POLL_MAX_ANSWERS + 1][8];
	guint i;

	g_assert_true(lattice_poll_check_new("Lunch?", ok, 1, &error));
	g_assert_no_error(error);
#define REFUSED(q, a, m) \
	G_STMT_START { \
		g_assert_false(lattice_poll_check_new(q, a, m, &error)); \
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID); \
		g_clear_error(&error); \
	} G_STMT_END
	REFUSED(NULL, ok, 1);
	REFUSED("   ", ok, 1);
	REFUSED("\xc3", ok, 1);
	REFUSED(long_q, ok, 1);
	REFUSED("Q", one, 1);
	REFUSED("Q", NULL, 1);
	REFUSED("Q", dup, 1);
	REFUSED("Q", empty, 1);
	REFUSED("Q", bad_utf8, 1);
	REFUSED("Q", too_long, 1);
	REFUSED("Q", ok, 0);
	REFUSED("Q", ok, 3);
	for (i = 0; i <= LATTICE_POLL_MAX_ANSWERS; i++)
	{
		g_snprintf(names[i], sizeof names[i], "a%u", i);
		many[i] = names[i];
	}
	many[LATTICE_POLL_MAX_ANSWERS + 1] = NULL;
	REFUSED("Q", many, 1);
#undef REFUSED
}

/* ── the controller ──────────────────────────────────────────────────── */

typedef struct
{
	guint              calls;
	LatticePollAction  action;
	gchar             *question;
	guint              n_answers;
	LatticePollKind    kind;
	guint              max;
	gchar            **ids;
} PollSpy;

static gboolean
on_poll_spy(
	LatticeChatController *controller,
	LatticePollAction      action,
	LatticePoll           *poll,
	GStrv                  ids,
	gpointer               user_data
){
	PollSpy *spy;

	(void)controller;
	spy = user_data;
	spy->calls++;
	spy->action = action;
	g_free(spy->question);
	spy->question = g_strdup(lattice_poll_get_question(poll));
	spy->n_answers = g_list_model_get_n_items(lattice_poll_get_answers(poll));
	spy->kind = lattice_poll_get_kind(poll);
	spy->max = lattice_poll_get_max_selections(poll);
	g_strfreev(spy->ids);
	spy->ids = g_strdupv(ids);
	return TRUE;
}

/*
 * A new poll waits for the same decision as text while a session of the room
 * is not verified, and goes once when it is made.  Votes and the end of a
 * poll do not ask.
 */
static void
test_unverified(void)
{
	static const gchar * const answers[] = { "Red", "Blue", NULL };
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeEventData) data = NULL;
	g_autoptr(LatticePoll) poll = NULL;
	g_autoptr(GError) error = NULL;
	PollSpy spy = { 0 };

	controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);
	g_signal_connect(controller, "poll", G_CALLBACK(on_poll_spy), &spy);
	data = lattice_event_data_new("$poll", "@me:mock.test", 1000, LATTICE_TIMELINE_ITEM_KIND_POLL);
	lattice_event_data_set_body(data, "Dinner?", NULL);
	lattice_timeline_model_append_event(timeline, data);
	poll = lattice_poll_new("$poll", "@me:mock.test", "Dinner?", LATTICE_POLL_KIND_DISCLOSED, 1);
	lattice_poll_add_answer(poll, "steak", "Steak");
	lattice_poll_add_answer(poll, "bacon", "Bacon");
	lattice_poll_set_can_end(poll, TRUE);
	lattice_timeline_model_set_poll(timeline, poll);

	lattice_chat_controller_set_unverified(controller, "@bob|PHONE", "1 session is not verified");
	g_assert_false(lattice_chat_controller_send_poll(controller, "Colour?", answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                                 &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/poll Colour? | Red | Blue", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_cmpuint(spy.calls, ==, 0);

	/* the poll already exists: like a reaction */
	g_assert_true(lattice_chat_controller_vote_poll(controller, "$poll", "bacon", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.calls, ==, 1);
	g_assert_cmpuint(spy.action, ==, LATTICE_POLL_ACTION_VOTE);
	g_assert_true(lattice_chat_controller_end_poll(controller, "$poll", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.calls, ==, 2);
	g_assert_cmpuint(spy.action, ==, LATTICE_POLL_ACTION_END);

	/* "Send anyway": once, and not again by itself */
	lattice_chat_controller_accept_unverified(controller);
	g_assert_cmpuint(spy.calls, ==, 2);
	g_assert_true(lattice_chat_controller_send_poll(controller, "Colour?", answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                                &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.calls, ==, 3);
	g_assert_cmpstr(spy.question, ==, "Colour?");

	/* another session comes: asked anew */
	lattice_chat_controller_set_unverified(controller, "@bob|PHONE @eve|TV", "2 sessions are not verified");
	g_assert_false(lattice_chat_controller_send_poll(controller, "Size?", answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                                 &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_cmpuint(spy.calls, ==, 3);
	g_free(spy.question);
	g_strfreev(spy.ids);
}

static void
test_controller(void)
{
	g_autoptr(LatticeTimelineModel) timeline = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeEventData) data = NULL;
	g_autoptr(LatticePoll) poll = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	PollSpy spy = { 0 };
	static const gchar * const answers[] = { "Red", "Blue", NULL };
	LatticeTimelineItem *item;

	timeline = lattice_timeline_model_new("@me:mock.test");
	controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);

	/* without an account nothing can take the action */
	g_assert_false(lattice_chat_controller_send_poll(controller, "Colour?", answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                                 &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	g_signal_connect(controller, "poll", G_CALLBACK(on_poll_spy), &spy);
	g_assert_true(lattice_chat_controller_send_poll(controller, "  Colour?  ", answers,
	                                                LATTICE_POLL_KIND_UNDISCLOSED, 2, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.action, ==, LATTICE_POLL_ACTION_START);
	g_assert_cmpstr(spy.question, ==, "Colour?");
	g_assert_cmpuint(spy.n_answers, ==, 2);
	g_assert_cmpuint(spy.kind, ==, LATTICE_POLL_KIND_UNDISCLOSED);
	g_assert_cmpuint(spy.max, ==, 2);

	/* /poll with options */
	g_assert_true(lattice_chat_controller_send_text(controller, "/poll --undisclosed --multi 2 Dinner? | Steak | "
	                                                "Bacon | Eggs", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Poll sent");
	g_assert_cmpuint(spy.calls, ==, 2);
	g_assert_cmpstr(spy.question, ==, "Dinner?");
	g_assert_cmpuint(spy.n_answers, ==, 3);
	g_assert_cmpuint(spy.max, ==, 2);
	g_assert_cmpuint(spy.kind, ==, LATTICE_POLL_KIND_UNDISCLOSED);
	g_assert_false(lattice_chat_controller_send_text(controller, "/poll no answers", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/poll Q? | only one", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/poll --multi x Q? | a | b", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(spy.calls, ==, 2);

	/* a poll row: votes and the end go through its LatticePoll */
	data = lattice_event_data_new("$poll", "@bob:mock.test", 1000, LATTICE_TIMELINE_ITEM_KIND_POLL);
	lattice_event_data_set_body(data, "Dinner?", NULL);
	lattice_timeline_model_append_event(timeline, data);
	g_assert_false(lattice_chat_controller_vote_poll(controller, "$poll", "steak", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	poll = lattice_poll_new("$poll", "@bob:mock.test", "Dinner?", LATTICE_POLL_KIND_DISCLOSED, 1);
	lattice_poll_add_answer(poll, "steak", "Steak");
	lattice_poll_add_answer(poll, "bacon", "Bacon");
	lattice_timeline_model_set_poll(timeline, poll);
	item = lattice_timeline_model_lookup(timeline, "$poll", NULL);
	g_assert_true(lattice_timeline_item_get_poll(item) == poll);
	g_assert_true(lattice_timeline_model_lookup_poll(timeline, "$poll") == poll);

	g_assert_true(lattice_chat_controller_vote_poll(controller, "$poll", "bacon", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.action, ==, LATTICE_POLL_ACTION_VOTE);
	g_assert_cmpuint(g_strv_length(spy.ids), ==, 1);
	g_assert_cmpstr(spy.ids[0], ==, "bacon");

	/* /vote N names the newest poll's Nth answer; /endpoll needs the right */
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(controller, "/vote 1", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Voted: Steak");
	g_assert_cmpstr(spy.ids[0], ==, "steak");
	g_assert_false(lattice_chat_controller_send_text(controller, "/vote 3", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/vote x", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/endpoll", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* not the creator, no power: ending is refused before anything is sent */
	g_assert_false(lattice_chat_controller_end_poll(controller, "$poll", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	lattice_poll_set_can_end(poll, TRUE);
	g_assert_true(lattice_chat_controller_end_poll(controller, "$poll", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(spy.action, ==, LATTICE_POLL_ACTION_END);
	lattice_poll_set_state(poll, 1, TRUE, TRUE);
	g_assert_false(lattice_chat_controller_vote_poll(controller, "$poll", "steak", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_end_poll(controller, "$poll", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	g_free(spy.question);
	g_strfreev(spy.ids);
}

/* ── the bridge, against the mock homeserver ─────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

#define POLL_START(id, sender, kind) \
	"{\"type\":\"org.matrix.msc3381.poll.start\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":2000,\"content\":{\"org.matrix.msc3381.poll.start\":{\"question\":" \
	"{\"org.matrix.msc1767.text\":\"Steak or bacon?\"},\"kind\":\"" kind "\",\"max_selections\":1," \
	"\"answers\":[{\"id\":\"steak\",\"org.matrix.msc1767.text\":\"Steak\"},{\"id\":\"bacon\"," \
	"\"org.matrix.msc1767.text\":\"Bacon\"}]}}}"
#define VOTE(id, sender, ts, answers) \
	"{\"type\":\"org.matrix.msc3381.poll.response\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"m.relates_to\":{\"rel_type\":\"m.reference\"," \
	"\"event_id\":\"$poll\"},\"org.matrix.msc3381.poll.response\":{\"answers\":" answers "}}}"
#define END(id, sender, ts) \
	"{\"type\":\"org.matrix.msc3381.poll.end\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"m.relates_to\":{\"rel_type\":\"m.reference\"," \
	"\"event_id\":\"$poll\"},\"org.matrix.msc1767.text\":\"ended\"}}"

static const gchar initial_sync[] =
	"{\"next_batch\":\"s1\",\"rooms\":{\"join\":{\"" POLL_ROOM "\":{"
	"\"state\":{\"events\":["
	"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$c\","
	"\"origin_server_ts\":1,\"content\":{\"creator\":\"@bob:mock.test\",\"room_version\":\"11\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\","
	"\"event_id\":\"$m1\",\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@bob:mock.test\",\"sender\":\"@bob:mock.test\","
	"\"event_id\":\"$m2\",\"origin_server_ts\":3,\"content\":{\"membership\":\"join\",\"displayname\":\"Bob\"}},"
	"{\"type\":\"m.room.power_levels\",\"state_key\":\"\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$pl\","
	"\"origin_server_ts\":4,\"content\":{\"users\":{\"@bob:mock.test\":100},\"users_default\":0,"
	"\"redact\":50}}]},"
	"\"timeline\":{\"events\":["
	POLL_START("$poll", "@bob:mock.test", "org.matrix.msc3381.poll.disclosed") ","
	VOTE("$v1", "@bob:mock.test", "2100", "[\"steak\"]") ","
	VOTE("$v2", "@alice:mock.test", "2200", "[\"bacon\"]")
	"],\"limited\":false}}}}}";

static void
fixture_init(
	Fixture *f
){
	LatticeAccountManager *manager;

	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(f->th, TH_ALICE_TOKEN, initial_sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
	th_settle(f->account);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

static JsonObject *
body_object(
	const MockRequest *request,
	JsonParser        *parser
){
	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_node_get_object(json_parser_get_root(parser));
}

static void
test_bridge(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeChatController *controller;
	LatticePoll *poll;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *body;
	const gchar *prefix;
	guint before;
	static const gchar * const answers[] = { "Yes", "No", NULL };

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, POLL_ROOM);
	g_assert_nonnull(timeline);
	item = lattice_timeline_model_lookup(timeline, "$poll", NULL);
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_POLL);
	TH_WAIT_UNTIL(lattice_timeline_item_get_poll(item) != NULL);
	poll = lattice_timeline_item_get_poll(item);
	g_assert_cmpstr(lattice_poll_get_question(poll), ==, "Steak or bacon?");
	g_assert_cmpuint(lattice_poll_get_n_voters(poll), ==, 2);
	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "steak")), ==, 1);
	g_assert_true(lattice_poll_answer_get_selected(answer(poll, "bacon")));
	g_assert_false(lattice_poll_get_can_end(poll));     /* Bob's poll; alice cannot redact others */
	/* responses are not rows */
	g_assert_null(lattice_timeline_model_lookup(timeline, "$v1", NULL));

	/* a vote from sync changes the poll in place */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" POLL_ROOM "\":{"
	             "\"timeline\":{\"events\":[" VOTE("$v3", "@bob:mock.test", "2300", "[\"bacon\"]") "]}}}}}");
	TH_WAIT_UNTIL(lattice_poll_answer_get_count(answer(poll, "bacon")) == 2);
	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "steak")), ==, 0);

	/* vote: an m.poll.response referencing the start */
	controller = lattice_app_get_chat_controller(f.app, POLL_ROOM);
	prefix = "/_matrix/client/v3/rooms/" POLL_ROOM "/send/org.matrix.msc3381.poll.response/";
	before = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/");
	g_assert_true(lattice_chat_controller_vote_poll(controller, "$poll", "steak", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/") > before);
	body = body_object(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/"), parser);
	g_assert_true(g_str_has_prefix(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->path,
	                               prefix) ||
	              g_strrstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->path,
	                        "poll.response") != NULL);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "m.relates_to"),
	                                              "event_id"), ==, "$poll");
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->body,
	                        "\"steak\""));

	/* ending is refused for alice: nothing sent */
	before = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/");
	g_assert_false(lattice_chat_controller_end_poll(controller, "$poll", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/"), ==, before);

	/* start: an m.poll.start with the question and answers */
	g_assert_true(lattice_chat_controller_send_poll(controller, "Ship it?", answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                                &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/") > before);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->path,
	                        "poll.start"));
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->body,
	                        "Ship it?"));
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->body,
	                        "\"No\""));

	/* an end from Bob (the creator) ends it: final results */
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s3\",\"rooms\":{\"join\":{\"" POLL_ROOM "\":{"
	             "\"timeline\":{\"events\":[" END("$end", "@bob:mock.test", "2400") "]}}}}}");
	TH_WAIT_UNTIL(lattice_poll_get_ended(poll));
	g_assert_false(lattice_poll_can_vote(poll));
	g_assert_false(lattice_chat_controller_vote_poll(controller, "$poll", "bacon", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	fixture_clear(&f);
}

/* An own poll may be ended by its creator: an m.poll.end goes out. */
static void
test_bridge_end_own(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeChatController *controller;
	LatticePoll *poll;
	g_autoptr(GError) error = NULL;
	guint before;

	fixture_init(&f);
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"s2\",\"rooms\":{\"join\":{\"" POLL_ROOM "\":{"
	             "\"timeline\":{\"events\":[" POLL_START("$own", "@alice:mock.test",
	                                                     "org.matrix.msc3381.poll.undisclosed") "]}}}}}");
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	timeline = lattice_app_get_timeline(f.app, POLL_ROOM);
	TH_WAIT_UNTIL(lattice_timeline_model_lookup(timeline, "$own", NULL) != NULL);
	item = lattice_timeline_model_lookup(timeline, "$own", NULL);
	TH_WAIT_UNTIL(lattice_timeline_item_get_poll(item) != NULL);
	poll = lattice_timeline_item_get_poll(item);
	g_assert_cmpint(lattice_poll_get_kind(poll), ==, LATTICE_POLL_KIND_UNDISCLOSED);
	g_assert_false(lattice_poll_get_results_visible(poll));
	g_assert_true(lattice_poll_get_can_end(poll));
	controller = lattice_app_get_chat_controller(f.app, POLL_ROOM);
	before = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/");
	g_assert_true(lattice_chat_controller_end_poll(controller, "$own", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/") > before);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->path,
	                        "poll.end"));
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" POLL_ROOM "/send/")->body,
	                        "\"$own\""));
	fixture_clear(&f);
}

/* ── the demo ────────────────────────────────────────────────────────── */

/* Counts notify signals. */
static void
on_notify_count(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	(*(guint *)user_data)++;
}

static void
test_demo(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeTimelineItem *item;
	LatticePoll *poll;
	g_autoptr(GError) error = NULL;
	guint voters;
	guint ironwood;
	guint notified = 0;

	lattice_app_activate_demo(app);
	timeline = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	item = lattice_timeline_model_lookup(timeline, "$dev-poll", NULL);
	g_assert_nonnull(item);
	poll = lattice_timeline_item_get_poll(item);
	g_assert_nonnull(poll);
	g_assert_true(lattice_poll_get_has_voted(poll));
	voters = lattice_poll_get_n_voters(poll);
	ironwood = lattice_poll_answer_get_count(answer(poll, "a1"));
	controller = lattice_app_get_chat_controller(app, LATTICE_DEMO_ROOM_ID);
	/* the row's item notifies :poll on a vote, so a row that follows its
	 * item (the GTK timeline) redraws at once, not only on its next bind */
	g_signal_connect(item, "notify::poll", G_CALLBACK(on_notify_count), &notified);
	/* changing the vote moves one count, keeps the voters */
	g_assert_true(lattice_chat_controller_vote_poll(controller, "$dev-poll", "a2", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(notified, >, 0);
	g_assert_cmpuint(lattice_poll_get_n_voters(poll), ==, voters);
	g_assert_cmpuint(lattice_poll_answer_get_count(answer(poll, "a1")), ==, ironwood - 1);
	g_assert_true(lattice_poll_answer_get_selected(answer(poll, "a2")));
	/* Carol's poll: we cannot end it */
	g_assert_false(lattice_chat_controller_end_poll(controller, "$dev-poll", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/polls/model", test_model);
	g_test_add_func("/polls/undisclosed", test_undisclosed);
	g_test_add_func("/polls/unverified", test_unverified);
	g_test_add_func("/polls/selection", test_selection);
	g_test_add_func("/polls/check-new", test_check_new);
	g_test_add_func("/polls/controller", test_controller);
	g_test_add_func("/polls/bridge", test_bridge);
	g_test_add_func("/polls/bridge-end-own", test_bridge_end_own);
	g_test_add_func("/polls/demo", test_demo);
	return g_test_run();
}
