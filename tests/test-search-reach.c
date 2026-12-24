/* test-search-reach.c - searching back into history this computer never had
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeSearchReach and the search prompt (C-c s) against the scripted
 * mock homeserver, whose room has a long history it serves in pages: the
 * day a search reached, nothing fetched before the user asks, matches
 * while older messages arrive with the prompt and its words untouched,
 * the pause between pages, the start of the chat, stopping, closing,
 * failures and trying again, messages that cannot be decrypted, holes
 * left by the homeserver, what is kept over a restart and forgotten when
 * the index is emptied, and backfill-room keeping what it fetched.
 */

#include "lattice-test-homeserver.h"

#define ROOM     "!long:mock.test"
#define ENC_ROOM "!enc:mock.test"
#define DAY_MS   (G_GINT64_CONSTANT(24) * 3600 * 1000)
#define MESSAGES "/_matrix/client/v3/rooms/" ROOM "/messages"

/* ── fixture ─────────────────────────────────────────────────────────── */

typedef struct
{
	ThServer                *th;
	LatticeConfig           *config;
	MatrixSecretStoreMemory *secrets;
	gchar                   *dir;
	gint64                   start;    /* when the history begins (ms) */

	LatticeApp              *app;
	LatticeAccount          *account;
	LatticeMinibuffer       *mb;
	LatticeKeymap           *map;
	LatticeCommands         *cmds;
	gchar                   *opened;   /* the event a chosen result opened */
	gchar                   *queried;  /* the query ::open-query asked for */
} Fixture;

static void
on_open_event(
	LatticeCommands *cmds,
	const gchar     *room_id,
	const gchar     *event_id,
	gint64           ts_ms,
	gpointer         user_data
){
	Fixture *f = user_data;

	(void)cmds;
	(void)room_id;
	(void)ts_ms;
	g_free(f->opened);
	f->opened = g_strdup(event_id);
}

static void
on_open_query(
	LatticeCommands *cmds,
	const gchar     *query,
	gpointer         user_data
){
	Fixture *f = user_data;

	(void)cmds;
	g_free(f->queried);
	f->queried = g_strdup(query);
}

static void
on_rows_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	(*(guint *)user_data)++;
}

/* When event @index was sent: one every six hours. */
static gint64
event_ts(
	Fixture *f,
	guint    index
){
	return f->start + (gint64)index * (DAY_MS / 4);
}

/* A message for the history; @text NULL: one nobody here has the key for. */
static void
add_history(
	Fixture     *f,
	const gchar *text
){
	guint i = f->th->history->len;
	gchar *json;

	if (text == NULL)
		json = g_strdup_printf("{\"type\":\"m.room.encrypted\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$h%u\","
		                       "\"origin_server_ts\":%" G_GINT64_FORMAT ",\"room_id\":\"" ROOM "\",\"content\":"
		                       "{\"algorithm\":\"m.megolm.v1.aes-sha2\",\"ciphertext\":\"AwgAEnACgAkLmt6qF84IK\","
		                       "\"session_id\":\"gone\",\"device_id\":\"OLD\",\"sender_key\":\"k\"}}", i, event_ts(f, i));
	else
		json = g_strdup_printf("{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$h%u\","
		                       "\"origin_server_ts\":%" G_GINT64_FORMAT ",\"room_id\":\"" ROOM "\",\"content\":"
		                       "{\"msgtype\":\"m.text\",\"body\":\"%s\"}}", i, event_ts(f, i), text);
	g_ptr_array_add(f->th->history, json);
}

/* A history of @n events: the room's creation, then chatter. */
static void
fill_history(
	Fixture *f,
	guint    n
){
	f->start = g_get_real_time() / 1000 - (gint64)n * (DAY_MS / 4) - 30 * DAY_MS;
	f->th->history = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(f->th->history,
	                g_strdup_printf("{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\","
	                                "\"event_id\":\"$h0\",\"origin_server_ts\":%" G_GINT64_FORMAT ",\"room_id\":\"" ROOM
	                                "\",\"content\":{\"creator\":\"" TH_BOB "\",\"room_version\":\"11\"}}", f->start));
	while (f->th->history->len < n)
	{
		g_autofree gchar *text = g_strdup_printf("chatter number %u", f->th->history->len);

		add_history(f, text);
	}
}

/* Puts @text (NULL: an undecryptable message) in place of event @index. */
static void
set_history(
	Fixture     *f,
	guint        index,
	const gchar *text
){
	guint n = f->th->history->len;

	/* add_history() numbers and dates an event by its place */
	g_free(g_ptr_array_index(f->th->history, index));
	f->th->history->len = index;
	add_history(f, text);
	f->th->history->len = n;
}

/* A sync with events [@from, @to) of the history; @limited: with a hole
 * before them. */
static void
push_history(
	Fixture  *f,
	guint     from,
	guint     to,
	gboolean  limited
){
	static guint batch = 0;
	GString *body = g_string_new(NULL);
	guint i;

	g_string_append_printf(body, "{\"next_batch\":\"sh%u\",\"rooms\":{\"join\":{\"" ROOM "\":{\"state\":{\"events\":["
	                       "{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\","
	                       "\"event_id\":\"$join\",\"origin_server_ts\":1,\"content\":{\"membership\":\"join\"}},"
	                       "{\"type\":\"m.room.name\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$name\","
	                       "\"origin_server_ts\":2,\"content\":{\"name\":\"Old friends\"}}]},"
	                       "\"timeline\":{\"limited\":%s,\"prev_batch\":\"h%u\",\"events\":[", ++batch,
	                       limited ? "true" : "false", from);
	for (i = from; i < to; i++)
		g_string_append_printf(body, "%s%s", i > from ? "," : "", (const gchar *)g_ptr_array_index(f->th->history, i));
	g_string_append(body, "]}}}}}");
	th_push_sync(f->th, TH_ALICE_TOKEN, body->str);
	g_string_free(body, TRUE);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
}

/* lattice with the fixture's data directory, as a fresh process sees it. */
static void
app_start(
	Fixture *f
){
	LatticeAccountManager *manager;
	g_autoptr(GError) error = NULL;

	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	lattice_account_manager_set_data_dir(manager, f->dir);
	g_assert_true(lattice_account_manager_set_secret_store(manager, G_OBJECT(f->secrets), &error));
	g_assert_no_error(error);
	f->mb = lattice_minibuffer_new();
	f->map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	f->cmds = lattice_commands_new(f->app, f->mb, f->map);
	g_signal_connect(f->cmds, "open-event", G_CALLBACK(on_open_event), f);
	g_signal_connect(f->cmds, "open-query", G_CALLBACK(on_open_query), f);
	lattice_commands_set_room_id(f->cmds, ROOM);
}

static void
app_stop(
	Fixture *f
){
	lattice_minibuffer_cancel(f->mb);
	g_clear_object(&f->cmds);
	g_clear_object(&f->map);
	g_clear_object(&f->mb);
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	th_spin(20);
}

/* Stops lattice and starts it again on the same data. */
static void
app_restart(
	Fixture *f
){
	LatticeAccountManager *manager;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	app_stop(f);
	app_start(f);
	manager = lattice_app_get_accounts(f->app);
	th_use_daemon(f->th, manager);
	lattice_account_manager_load_async(manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	f->account = g_object_ref(lattice_account_manager_get_active(manager));
	g_assert_true(lattice_account_get_signed_in(f->account));
	TH_WAIT_UNTIL(lattice_app_get_room(f->app, ROOM) != NULL);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	lattice_commands_set_room_id(f->cmds, ROOM);
	th_spin(50);
}

/* Alice signed in, in a room whose history has @n events. */
static void
fixture_init(
	Fixture *f,
	guint    n
){
	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->secrets = matrix_secret_store_memory_new();
	f->dir = th_fresh_dir();
	app_start(f);
	f->account = th_login(f->th, lattice_app_get_accounts(f->app), "alice", "correct horse", TH_ALICE_TOKEN);
	fill_history(f, n);
}

static void
fixture_clear(
	Fixture *f
){
	app_stop(f);
	g_clear_object(&f->config);
	g_clear_object(&f->secrets);
	g_free(f->dir);
	g_free(f->opened);
	g_free(f->queried);
	th_server_free(f->th);
}

/* ── what the prompt shows ───────────────────────────────────────────── */

static LatticeSearchReach *
reach(
	Fixture *f
){
	return lattice_commands_get_search_reach(f->cmds);
}

static gboolean
note_has(
	Fixture     *f,
	const gchar *text
){
	const gchar *note = lattice_minibuffer_get_note(f->mb);

	return note != NULL && strstr(note, text) != NULL;
}

/* "Searched back to 3 December" for event @index. */
static gchar *
back_to(
	Fixture *f,
	guint    index
){
	g_autoptr(GDateTime) utc = g_date_time_new_from_unix_utc(event_ts(f, index) / 1000);
	g_autoptr(GDateTime) when = g_date_time_to_local(utc);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();

	return g_date_time_format(when, g_date_time_get_year(when) == g_date_time_get_year(now) ? "back to %-d %B"
	                                                                                        : "back to %-d %B %Y");
}

/* The match whose label contains @text, or -1. */
static gint
find_match(
	Fixture     *f,
	const gchar *text
){
	guint i;

	for (i = 0; i < lattice_minibuffer_get_n_matches(f->mb); i++)
		if (strstr(lattice_candidate_get_label(lattice_minibuffer_get_match(f->mb, i)), text) != NULL)
			return (gint)i;
	return -1;
}

/* How many messages are listed. */
static guint
messages_listed(
	Fixture *f
){
	guint n = 0;
	guint i;

	for (i = 0; i < lattice_minibuffer_get_n_matches(f->mb); i++)
		if (lattice_candidate_get_kind(lattice_minibuffer_get_match(f->mb, i)) == LATTICE_CANDIDATE_MESSAGE)
			n++;
	return n;
}

/* The results are in and how far back they reach is known. */
static void
wait_settled(
	Fixture *f
){
	TH_WAIT_UNTIL(!lattice_commands_get_searching(f->cmds) &&
	              (reach(f) == NULL || lattice_search_reach_get_state(reach(f)) != LATTICE_SEARCH_REACH_UNKNOWN));
}

static void
open_search(
	Fixture     *f,
	const gchar *words
){
	g_assert_true(lattice_commands_run(f->cmds, "search-room"));
	lattice_minibuffer_insert(f->mb, words);
	wait_settled(f);
}

static guint
pages(
	Fixture *f
){
	return th_count_prefix(f->th, "GET", MESSAGES);
}

static void
wait_fetched(
	Fixture *f
){
	TH_WAIT_UNTIL(!lattice_search_reach_get_fetching(reach(f)));
	wait_settled(f);
}

#define OFFER "Fetch older messages and keep searching"
#define STOP  "Stop fetching older messages"

/* ── the tests ───────────────────────────────────────────────────────── */

/*
 * The whole way: the search says the day it reached and that there is
 * more, asks nothing of the homeserver by itself, and on RET finds the old
 * message while the prompt stays open with its words, page by page, to
 * the start of the chat.
 */
static void
test_steps(void)
{
	Fixture f = { 0 };
	g_autofree gchar *before = NULL;
	g_autofree gchar *begin = NULL;
	GListModel *rows;
	guint changes = 0;
	gint64 started;
	guint row;

	fixture_init(&f, 350);
	set_history(&f, 180, "the dentist is on Maple Street");
	set_history(&f, 20, "my dentist retired");
	push_history(&f, 330, 350, TRUE);
	/* the chat is open, as it is when a frontend searches it */
	rows = G_LIST_MODEL(lattice_app_get_timeline(f.app, ROOM));
	g_signal_connect(rows, "items-changed", G_CALLBACK(on_rows_changed), &changes);
	open_search(&f, "dentist");

	/* nothing here, and it says so: how far, and that there is more */
	before = back_to(&f, 332);   /* the median of the oldest five */
	begin = back_to(&f, 2);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_PARTIAL);
	g_assert_cmpint(find_match(&f, "No messages match"), ==, 0);
	if (!note_has(&f, before))
		g_error("expected \"%s\" in \"%s\"", before, lattice_minibuffer_get_note(f.mb));
	g_assert_true(note_has(&f, "Older messages are on the homeserver and were not searched."));
	/* the offer is selected, so RET does it; it is an action, at the end */
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 1);
	g_assert_cmpint(find_match(&f, OFFER), ==, lattice_minibuffer_get_selected(f.mb));
	g_assert_cmpint(lattice_minibuffer_get_selected(f.mb), ==, (gint)lattice_minibuffer_get_n_matches(f.mb) - 1);
	/* nothing is fetched unasked */
	th_spin(700);
	g_assert_cmpuint(pages(&f), ==, 0);

	started = g_get_monotonic_time();
	g_assert_true(lattice_minibuffer_handle_key(f.mb, "RET"));
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_cmpstr(lattice_minibuffer_get_input(f.mb), ==, "dentist");
	g_assert_true(lattice_search_reach_get_fetching(reach(&f)));
	g_assert_cmpint(find_match(&f, STOP), ==, lattice_minibuffer_get_selected(f.mb));
	g_assert_true(note_has(&f, "Fetching older messages"));

	/* the newer of the two turns up while the rest is still to come */
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	g_assert_true(lattice_search_reach_get_fetching(reach(&f)));
	g_assert_cmpuint(pages(&f), <, 4);
	g_assert_cmpint(find_match(&f, "retired"), <, 0);
	g_assert_cmpint(find_match(&f, "No messages match"), <, 0);
	g_assert_cmpstr(lattice_minibuffer_get_input(f.mb), ==, "dentist");
	/* the selection did not jump onto what arrived */
	g_assert_cmpint(find_match(&f, STOP), ==, lattice_minibuffer_get_selected(f.mb));

	wait_fetched(&f);
	TH_WAIT_UNTIL(find_match(&f, "retired") >= 0);
	/* 330 events in pages of 100, half a second apart, each page one
	 * change to the chat's rows (and a day divider's move at most) */
	g_assert_cmpuint(pages(&f), ==, 4);
	g_assert_cmpuint(g_list_model_get_n_items(rows), >, 350);
	g_assert_cmpuint(changes, <=, 2 * 4);
	g_signal_handlers_disconnect_by_func(rows, on_rows_changed, &changes);
	g_assert_cmpint(g_get_monotonic_time() - started, >=, 3 * 500 * G_TIME_SPAN_MILLISECOND);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_START);
	g_assert_cmpuint(lattice_search_reach_get_fetched(reach(&f)), ==, 330);
	g_assert_true(note_has(&f, "2 matches. Searched the whole chat, back to its start on"));
	if (!note_has(&f, begin + strlen("back to ")))
		g_error("expected \"%s\" in \"%s\"", begin, lattice_minibuffer_get_note(f.mb));
	g_assert_false(note_has(&f, "not searched"));
	/* nothing left to offer */
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	g_assert_cmpint(find_match(&f, OFFER), <, 0);

	/* RET on the message goes to it */
	row = (guint)find_match(&f, "Maple Street");
	lattice_minibuffer_choose(f.mb, row);
	g_assert_cmpstr(f.opened, ==, "$h180");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), !=, LATTICE_MINIBUFFER_PROMPT);
	g_assert_null(reach(&f));
	fixture_clear(&f);
}

/* Stopping keeps what was found; closing the prompt ends the fetch; a page
 * still on its way then is dropped, and nothing more is asked. */
static void
test_stop(void)
{
	Fixture f = { 0 };
	guint asked;

	fixture_init(&f, 900);
	set_history(&f, 800, "the dentist is on Maple Street");
	push_history(&f, 890, 900, TRUE);
	open_search(&f, "dentist");
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	/* the selection is on "Stop": RET stops, at once */
	lattice_minibuffer_handle_key(f.mb, "RET");
	g_assert_false(lattice_search_reach_get_fetching(reach(&f)));
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_cmpint(find_match(&f, "Maple Street"), >=, 0);
	g_assert_cmpint(find_match(&f, OFFER), >=, 0);
	g_assert_true(note_has(&f, "1 match. Searched back to"));
	asked = pages(&f);
	th_spin(1200);
	g_assert_cmpuint(pages(&f), ==, asked);

	/* on again from there; C-g closes the prompt while a page is out */
	f.th->hold_messages = TRUE;
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(f.th->held_messages != NULL);
	asked = pages(&f);
	lattice_minibuffer_handle_key(f.mb, "C-g");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), !=, LATTICE_MINIBUFFER_PROMPT);
	g_assert_null(reach(&f));
	th_release_messages(f.th);
	th_spin(1200);
	g_assert_cmpuint(pages(&f), ==, asked);
	fixture_clear(&f);
}

/* New words while older messages come in: they are searched, the fetch goes
 * on; nothing typed still leaves the way to stop. */
static void
test_type_while_fetching(void)
{
	Fixture f = { 0 };

	fixture_init(&f, 700);
	set_history(&f, 600, "the dentist is on Maple Street");
	set_history(&f, 350, "a recipe for walnut bread");
	push_history(&f, 690, 700, TRUE);
	open_search(&f, "dentist");
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	lattice_minibuffer_handle_key(f.mb, "C-u");
	TH_WAIT_UNTIL(!lattice_commands_get_searching(f.cmds));
	g_assert_true(lattice_search_reach_get_fetching(reach(&f)));
	g_assert_cmpint(find_match(&f, STOP), >=, 0);
	g_assert_true(note_has(&f, "Fetching older messages"));
	lattice_minibuffer_insert(f.mb, "walnut");
	TH_WAIT_UNTIL(find_match(&f, "walnut bread") >= 0);
	g_assert_true(lattice_search_reach_get_fetching(reach(&f)));
	g_assert_cmpint(find_match(&f, "Maple Street"), <, 0);
	fixture_clear(&f);
}

/* The homeserver refuses: the reason on one line, the date and the offer
 * stay, and trying again works. */
static void
test_error(void)
{
	Fixture f = { 0 };
	g_autofree gchar *before = NULL;
	const gchar *p;

	fixture_init(&f, 150);
	set_history(&f, 10, "the dentist is on Maple Street");
	push_history(&f, 140, 150, TRUE);
	before = back_to(&f, 142);
	open_search(&f, "dentist");
	f.th->fail_messages = 1;
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(!lattice_search_reach_get_fetching(reach(&f)));
	g_assert_nonnull(lattice_search_reach_get_error(reach(&f)));
	g_assert_true(note_has(&f, before));
	g_assert_true(note_has(&f, "Older messages could not be fetched: "));
	g_assert_true(note_has(&f, "You may not read"));
	for (p = lattice_minibuffer_get_note(f.mb); *p != '\0'; p = g_utf8_next_char(p))
		g_assert_false(g_unichar_iscntrl(g_utf8_get_char(p)));
	g_assert_cmpstr(lattice_minibuffer_get_input(f.mb), ==, "dentist");
	g_assert_cmpint(find_match(&f, OFFER), ==, lattice_minibuffer_get_selected(f.mb));
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	wait_fetched(&f);
	g_assert_null(lattice_search_reach_get_error(reach(&f)));
	g_assert_false(note_has(&f, "could not be fetched"));
	fixture_clear(&f);
}

/* Messages whose keys are gone are counted and said. */
static void
test_unreadable(void)
{
	Fixture f = { 0 };
	guint i;

	fixture_init(&f, 250);
	for (i = 100; i < 112; i++)
		set_history(&f, i, NULL);
	set_history(&f, 180, NULL);
	set_history(&f, 5, "the dentist is on Maple Street");
	push_history(&f, 240, 250, TRUE);
	open_search(&f, "dentist");
	g_assert_cmpuint(lattice_search_reach_get_unreadable(reach(&f)), ==, 0);
	g_assert_false(note_has(&f, "could not be read"));
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(lattice_search_reach_get_unreadable(reach(&f)) == 1);
	TH_WAIT_UNTIL(note_has(&f, " 1 message could not be read on this computer, so it was not searched."));
	wait_fetched(&f);
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	g_assert_cmpuint(lattice_search_reach_get_unreadable(reach(&f)), ==, 13);
	g_assert_true(note_has(&f, " 13 messages could not be read on this computer, so they were not searched."));
	fixture_clear(&f);
}

/*
 * A hole: the homeserver skipped messages after time offline.  Older ones
 * from before are here and found, but the date is the newest run's: what
 * lies in the hole was not searched.  Fetching closes it.
 */
static void
test_hole(void)
{
	Fixture f = { 0 };
	g_autofree gchar *newest_run = NULL;
	g_autofree gchar *old_run = NULL;

	fixture_init(&f, 400);
	set_history(&f, 205, "dentist before the hole");
	set_history(&f, 300, "dentist in the hole");
	set_history(&f, 395, "dentist after the hole");
	push_history(&f, 200, 210, TRUE);
	push_history(&f, 390, 400, TRUE);
	open_search(&f, "dentist");
	g_assert_cmpuint(messages_listed(&f), ==, 2);
	g_assert_cmpint(find_match(&f, "in the hole"), <, 0);
	newest_run = back_to(&f, 392);
	old_run = back_to(&f, 202);
	if (!note_has(&f, newest_run))
		g_error("expected \"%s\" in \"%s\"", newest_run, lattice_minibuffer_get_note(f.mb));
	g_assert_false(note_has(&f, old_run));

	/* with matches the first one is selected, not the offer; up from it
	 * is the offer */
	g_assert_cmpint(lattice_minibuffer_get_selected(f.mb), ==, 0);
	lattice_minibuffer_handle_key(f.mb, "Up");
	g_assert_cmpint(find_match(&f, OFFER), ==, lattice_minibuffer_get_selected(f.mb));
	f.th->hold_messages = FALSE;
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(find_match(&f, "in the hole") >= 0);
	TH_WAIT_UNTIL(pages(&f) >= 2);
	/* across the hole: the old run counts now too */
	TH_WAIT_UNTIL(lattice_search_reach_get_oldest(reach(&f)) <= event_ts(&f, 202));
	wait_fetched(&f);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_START);
	g_assert_cmpuint(messages_listed(&f), ==, 3);
	fixture_clear(&f);
}

/*
 * What was fetched is still searched after a restart, and the date says
 * so; once the index was emptied (reindex-room rebuilds it from what is
 * stored) the date falls back to what is there.
 */
static void
test_restart(void)
{
	Fixture f = { 0 };
	g_autofree gchar *fetched = NULL;
	g_autofree gchar *stored = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	guint asked;

	fixture_init(&f, 400);
	set_history(&f, 250, "the dentist is on Maple Street");
	push_history(&f, 380, 400, TRUE);
	fetched = back_to(&f, 182);
	stored = back_to(&f, 382);
	open_search(&f, "dentist");
	lattice_minibuffer_handle_key(f.mb, "RET");
	TH_WAIT_UNTIL(lattice_search_reach_get_oldest(reach(&f)) <= event_ts(&f, 182));
	lattice_search_reach_stop(reach(&f));
	wait_settled(&f);
	g_assert_true(note_has(&f, fetched));
	TH_WAIT_UNTIL(find_match(&f, "Maple Street") >= 0);
	asked = pages(&f);

	app_restart(&f);
	open_search(&f, "dentist");
	g_assert_cmpint(find_match(&f, "Maple Street"), ==, 0);
	if (!note_has(&f, fetched))
		g_error("expected \"%s\" in \"%s\"", fetched, lattice_minibuffer_get_note(f.mb));
	g_assert_cmpuint(pages(&f), ==, asked);
	g_assert_cmpint(find_match(&f, OFFER), >=, 0);
	lattice_minibuffer_cancel(f.mb);

	/* going to that message loads the history in between, in big pages */
	lattice_app_reveal_event_async(f.app, ROOM, "$h250", event_ts(&f, 250), NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_cmpint(lattice_app_reveal_event_finish(f.app, result, &error), >=, 0);
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpuint(pages(&f), ==, asked + 2);
	app_restart(&f);

	/* the rows are gone: so is the claim */
	lattice_app_index_room_async(f.app, ROOM, 0, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_cmpint(lattice_app_index_room_finish(f.app, result, &error), >, 0);
	g_assert_no_error(error);
	g_object_unref(result);
	open_search(&f, "dentist");
	g_assert_cmpint(find_match(&f, "Maple Street"), <, 0);
	g_assert_false(note_has(&f, fetched));
	if (!note_has(&f, stored))
		g_error("expected \"%s\" in \"%s\"", stored, lattice_minibuffer_get_note(f.mb));

	/* on past what an earlier run had, and the start survives a restart */
	lattice_minibuffer_handle_key(f.mb, "RET");
	wait_fetched(&f);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_START);
	app_restart(&f);
	asked = pages(&f);
	open_search(&f, "dentist");
	g_assert_cmpint(find_match(&f, "Maple Street"), ==, 0);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_START);
	g_assert_true(note_has(&f, "Searched the whole chat"));
	g_assert_cmpuint(pages(&f), ==, asked);
	fixture_clear(&f);
}

/* A hole closed in an earlier run stays closed after a restart. */
static void
test_restart_joined(void)
{
	Fixture f = { 0 };
	g_autofree gchar *old_run = NULL;
	guint asked;

	fixture_init(&f, 400);
	set_history(&f, 330, "dentist in the hole");
	push_history(&f, 270, 310, TRUE);
	push_history(&f, 390, 400, TRUE);
	open_search(&f, "dentist");
	lattice_minibuffer_handle_key(f.mb, "RET");
	/* one page closes the hole: 390 back to 290, inside the older run,
	 * so the search reaches that run's own end */
	TH_WAIT_UNTIL(pages(&f) == 1 && lattice_search_reach_get_oldest(reach(&f)) <= event_ts(&f, 272));
	lattice_search_reach_stop(reach(&f));
	wait_settled(&f);
	old_run = back_to(&f, 272);
	asked = pages(&f);
	app_restart(&f);
	open_search(&f, "dentist");
	g_assert_cmpint(find_match(&f, "in the hole"), ==, 0);
	if (!note_has(&f, old_run))
		g_error("expected \"%s\" in \"%s\"", old_run, lattice_minibuffer_get_note(f.mb));
	g_assert_cmpuint(pages(&f), ==, asked);
	fixture_clear(&f);
}

/* Messages skipped while a fetch runs: the timeline starts again, and a
 * page from before lands in front of it.  The date must not go past the
 * hole that leaves. */
static void
test_skipped_while_fetching(void)
{
	Fixture f = { 0 };
	g_autofree gchar *newest_run = NULL;

	fixture_init(&f, 400);
	push_history(&f, 190, 200, TRUE);
	open_search(&f, "chatter");
	f.th->hold_messages = TRUE;
	lattice_search_reach_fetch(reach(&f));
	TH_WAIT_UNTIL(f.th->held_messages != NULL);
	push_history(&f, 390, 400, TRUE);
	th_release_messages(f.th);
	wait_fetched(&f);
	newest_run = back_to(&f, 392);
	TH_WAIT_UNTIL(lattice_search_reach_get_state(reach(&f)) != LATTICE_SEARCH_REACH_UNKNOWN);
	TH_WAIT_UNTIL(note_has(&f, newest_run));
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_PARTIAL);
	g_assert_true(note_has(&f, "Messages were skipped while older ones came in"));
	/* further pages would go on from the wrong place: none are offered */
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	lattice_minibuffer_cancel(f.mb);

	/* another search knows it too, and starting again puts it right */
	open_search(&f, "chatter");
	g_assert_true(note_has(&f, newest_run));
	g_assert_true(note_has(&f, "Messages were skipped while older ones came in"));
	app_restart(&f);
	open_search(&f, "chatter");
	g_assert_true(note_has(&f, newest_run));
	lattice_search_reach_fetch(reach(&f));
	wait_fetched(&f);
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_START);
	fixture_clear(&f);
}

/* One absurd timestamp does not become the date. */
static void
test_false_date(void)
{
	Fixture f = { 0 };
	g_autofree gchar *honest = NULL;

	fixture_init(&f, 100);
	g_free(g_ptr_array_index(f.th->history, 90));
	g_ptr_array_index(f.th->history, 90) =
		g_strdup("{\"type\":\"m.room.message\",\"sender\":\"@mallory:mock.test\",\"event_id\":\"$h90\","
		         "\"origin_server_ts\":86400000,\"room_id\":\"" ROOM "\",\"content\":{\"msgtype\":\"m.text\","
		         "\"body\":\"from 1970\"}}");
	push_history(&f, 90, 100, TRUE);
	open_search(&f, "chatter");
	honest = back_to(&f, 92);
	g_assert_false(note_has(&f, "1970"));
	g_assert_cmpint(lattice_search_reach_get_oldest(reach(&f)), >=, event_ts(&f, 91));
	g_assert_true(g_str_has_prefix(honest, "back to "));
	fixture_clear(&f);
}

/* backfill-room fetches past the stored part and then builds the room's
 * index again: what it fetched must still be found. */
static void
test_backfill_keeps(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	fixture_init(&f, 150);
	set_history(&f, 60, "the dentist is on Maple Street");
	push_history(&f, 140, 150, TRUE);
	lattice_app_index_room_async(f.app, ROOM, 3650, NULL, mock_store_result, &result);
	mock_await(&result);
	/* all of them but the creation */
	g_assert_cmpint(lattice_app_index_room_finish(f.app, result, &error), ==, 149);
	g_assert_no_error(error);
	g_object_unref(result);
	open_search(&f, "dentist");
	g_assert_cmpint(find_match(&f, "Maple Street"), ==, 0);
	g_assert_true(note_has(&f, "Searched the whole chat"));
	fixture_clear(&f);
}

/* Not searched at all is said, not passed off as "no messages"; a query or
 * another room in the words has no date of this room. */
static void
test_off_and_elsewhere(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;

	fixture_init(&f, 100);
	push_history(&f, 90, 100, TRUE);
	open_search(&f, "chatter in:elsewhere");
	g_assert_false(note_has(&f, "Searched back"));
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	lattice_minibuffer_cancel(f.mb);
	open_search(&f, "messages | filter contains(body, \"chatter\")");
	g_assert_null(lattice_minibuffer_get_note(f.mb));
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	lattice_minibuffer_cancel(f.mb);
	/* every room: says where to look further back */
	g_assert_true(lattice_commands_run(f.cmds, "search-all"));
	lattice_minibuffer_insert(f.mb, "dentist");
	wait_settled(&f);
	g_assert_null(reach(&f));
	g_assert_true(note_has(&f, "Only messages that are on this computer were searched. To look further back, open the "
	                           "chat and search in it."));
	lattice_minibuffer_cancel(f.mb);

	g_assert_true(lattice_config_set_boolean(f.config, "search.enabled", FALSE, &error));
	g_assert_no_error(error);
	th_spin(50);
	open_search(&f, "chatter");
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_OFF);
	g_assert_true(note_has(&f, "Nothing was searched: search is turned off (search.enabled)."));
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	lattice_search_reach_fetch(reach(&f));
	g_assert_false(lattice_search_reach_get_fetching(reach(&f)));
	fixture_clear(&f);
}

/* An encrypted room while search.index_encrypted is off. */
static void
test_encrypted_off(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;

	fixture_init(&f, 10);
	g_assert_true(lattice_config_set_boolean(f.config, "search.index_encrypted", FALSE, &error));
	g_assert_no_error(error);
	th_push_sync(f.th, TH_ALICE_TOKEN,
	             "{\"next_batch\":\"se\",\"rooms\":{\"join\":{\"" ENC_ROOM "\":{\"state\":{\"events\":["
	             "{\"type\":\"m.room.encryption\",\"state_key\":\"\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$e\","
	             "\"origin_server_ts\":1,\"content\":{\"algorithm\":\"m.megolm.v1.aes-sha2\"}}]},"
	             "\"timeline\":{\"events\":[]}}}}}");
	TH_WAIT_UNTIL(lattice_app_get_room(f.app, ENC_ROOM) != NULL);
	lattice_commands_set_room_id(f.cmds, ENC_ROOM);
	open_search(&f, "anything");
	g_assert_cmpint(lattice_search_reach_get_state(reach(&f)), ==, LATTICE_SEARCH_REACH_OFF);
	g_assert_true(note_has(&f, "The encrypted messages of this chat were not searched"));
	fixture_clear(&f);
}

/* ── a large room (only with -m perf) ────────────────────────────────── */

/* This process's resident memory, in MiB. */
static guint
resident_mib(void)
{
	g_autofree gchar *statm = NULL;
	g_auto(GStrv) fields = NULL;

	if (!g_file_get_contents("/proc/self/statm", &statm, NULL, NULL))
		return 0;
	fields = g_strsplit(statm, " ", 3);
	return (guint)(g_ascii_strtoull(fields[1], NULL, 10) * 4096 / (1024 * 1024));
}

/*
 * Fetches a chat of 12000 messages until lattice pauses, then on to its
 * start, and prints the time, the memory and the longest the main loop
 * was held for every thousand.  The mock's pages are in this process too:
 * memory is counted from before the search, time includes answering.
 *
 *   build/release/tests/test-search-reach -m perf -p /search-reach/large
 */
static void
test_large(void)
{
	Fixture f = { 0 };
	gint64 started;
	gint64 last;
	gint64 longest = 0;
	GListModel *rows;
	guint base;
	guint said = 0;
	guint runs = 0;

	fixture_init(&f, 12000);
	set_history(&f, 700, "the dentist is on Maple Street");
	push_history(&f, 11970, 12000, TRUE);
	/* the chat is open, as it is when a frontend searches it */
	rows = G_LIST_MODEL(lattice_app_get_timeline(f.app, ROOM));
	g_assert_cmpuint(g_list_model_get_n_items(rows), >, 0);
	open_search(&f, "dentist");
	base = resident_mib();
	started = last = g_get_monotonic_time();
	do
	{
		lattice_search_reach_fetch(reach(&f));
		runs++;
		while (lattice_search_reach_get_fetching(reach(&f)))
		{
			gint64 now;

			g_main_context_iteration(NULL, FALSE);
			now = g_get_monotonic_time();
			longest = MAX(longest, now - last);
			last = now;
			if (lattice_search_reach_get_fetched(reach(&f)) >= said + 1000)
			{
				said = lattice_search_reach_get_fetched(reach(&f));
				g_test_message("%u messages: %.1f s, %u MiB more, main loop held for %.0f ms at most", said,
				               (gdouble)(now - started) / G_USEC_PER_SEC, resident_mib() - base,
				               (gdouble)longest / 1000);
				longest = 0;
			}
			g_usleep(500);
			last = g_get_monotonic_time();
		}
		g_assert_null(lattice_search_reach_get_error(reach(&f)));
		wait_settled(&f);
		g_test_message("stopped: %s", lattice_minibuffer_get_note(f.mb));
		said = 0;
		last = g_get_monotonic_time();
	}
	while (lattice_search_reach_can_fetch(reach(&f)));
	g_test_message("the whole chat: %.1f s in %u runs, %u MiB more", (gdouble)(g_get_monotonic_time() - started) /
	               G_USEC_PER_SEC, runs, resident_mib() - base);
	g_assert_cmpint(find_match(&f, "Maple Street"), >=, 0);
	g_assert_cmpuint(g_list_model_get_n_items(rows), >=, 12000);
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/search-reach/steps", test_steps);
	g_test_add_func("/search-reach/stop", test_stop);
	g_test_add_func("/search-reach/type-while-fetching", test_type_while_fetching);
	g_test_add_func("/search-reach/error", test_error);
	g_test_add_func("/search-reach/unreadable", test_unreadable);
	g_test_add_func("/search-reach/hole", test_hole);
	g_test_add_func("/search-reach/restart", test_restart);
	g_test_add_func("/search-reach/restart-joined", test_restart_joined);
	g_test_add_func("/search-reach/skipped-while-fetching", test_skipped_while_fetching);
	g_test_add_func("/search-reach/false-date", test_false_date);
	g_test_add_func("/search-reach/backfill-keeps", test_backfill_keeps);
	g_test_add_func("/search-reach/off-and-elsewhere", test_off_and_elsewhere);
	g_test_add_func("/search-reach/encrypted-off", test_encrypted_off);
	if (g_test_perf())
		g_test_add_func("/search-reach/large", test_large);
	return g_test_run();
}
