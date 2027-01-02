/* test-minibuffer.c - prompts, completion, the echo area, and the commands
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeMinibuffer (editing keys, fuzzy narrowing and its order, RET,
 * M-RET, C-g, required matches, pastes, file name completion, the echo
 * area) and LatticeCommands against the offline demo: M-x, switch-room,
 * find-file (a room by words, a file by path), save (the chat to a file,
 * an attachment to a file), describe-bindings, unknown commands.
 */

#include <lattice.h>
#include "lattice-test-time.h"
#include <glib/gstdio.h>
#include <string.h>

#define ALICE_ROOM "!dm-alice:lattice.demo"
#define WEEKEND    "!weekend:lattice.demo"

/* What a prompt answered. */
typedef struct
{
	guint  calls;
	gchar *value;
	gint   kind;
} Answer;

static void
on_done(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Answer *a = user_data;

	a->calls++;
	g_free(a->value);
	a->value = g_strdup(value);
	a->kind = candidate != NULL ? (gint)lattice_candidate_get_kind(candidate) : -1;
}

static void
keys(
	LatticeMinibuffer *mb,
	const gchar       *sequence
){
	g_auto(GStrv) list = g_strsplit(sequence, " ", -1);
	guint i;

	for (i = 0; list[i] != NULL; i++)
		g_assert_true(lattice_minibuffer_handle_key(mb, list[i]));
}

static void
type(
	LatticeMinibuffer *mb,
	const gchar       *text
){
	const gchar *p;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gchar one[8] = { 0 };

		g_unichar_to_utf8(g_utf8_get_char(p), one);
		g_assert_true(lattice_minibuffer_handle_key(mb, *p == ' ' ? "SPC" : one));
	}
}

static GPtrArray *
fruit(void)
{
	GPtrArray *c = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);

	g_ptr_array_add(c, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Design sync", "a call is going on", "ds"));
	g_ptr_array_add(c, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Lattice Dev", "Building lattice", "ld"));
	g_ptr_array_add(c, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "dev", NULL, "dev"));
	g_ptr_array_add(c, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Release notes", "devops log", "rn"));
	return c;
}

static void
test_prompt(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(GPtrArray) c = fruit();
	Answer a = { 0 };

	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_HIDDEN);
	g_assert_false(lattice_minibuffer_handle_key(mb, "a"));
	g_assert_false(lattice_minibuffer_get_require_match(mb));
	lattice_minibuffer_read(mb, "Pick:", NULL, c, NULL, NULL, NULL, TRUE, on_done, &a, NULL);
	g_assert_true(lattice_minibuffer_get_require_match(mb));
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_cmpstr(lattice_minibuffer_get_prompt(mb), ==, "Pick:");
	/* nothing typed: everything, in order */
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 4);
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(mb, 0)), ==, "Design sync");
	g_assert_nonnull(lattice_minibuffer_get_hints(mb));

	/* "dev": the exact label, then a word match, then a detail match */
	type(mb, "dev");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 3);
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(mb, 0)), ==, "dev");
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(mb, 1)), ==, "Lattice Dev");
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(mb, 2)), ==, "Release notes");
	g_assert_cmpuint(lattice_minibuffer_get_match_positions(mb, 2, TRUE)->len, ==, 3);
	g_assert_cmpuint(lattice_minibuffer_get_match_positions(mb, 1, FALSE)->len, ==, 3);

	/* move and answer */
	keys(mb, "C-j");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 1);
	keys(mb, "C-k C-k");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 0);
	keys(mb, "M-> C-p RET");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_cmpstr(a.value, ==, "ld");
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_HIDDEN);

	/* a required match: nothing matches, RET says so and stays */
	lattice_minibuffer_read(mb, "Pick:", NULL, c, NULL, NULL, NULL, TRUE, on_done, &a, NULL);
	type(mb, "zzz");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 0);
	keys(mb, "RET");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "[No match]");
	/* C-g cancels: the answer is NULL */
	keys(mb, "C-g");
	g_assert_cmpuint(a.calls, ==, 2);
	g_assert_null(a.value);
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Quit");
	/* a second C-g (keyboard-quit says "Quit" again) dismisses it at
	 * once; a third says it again */
	lattice_minibuffer_message(mb, "Quit");
	g_assert_null(lattice_minibuffer_get_message(mb));
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_HIDDEN);
	lattice_minibuffer_message(mb, "Quit");
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Quit");
	/* any other message replaces it as before */
	lattice_minibuffer_message(mb, "Copied 3 characters");
	lattice_minibuffer_message(mb, "Copied 3 characters");
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "Copied 3 characters");
	lattice_minibuffer_message(mb, NULL);

	/* not required: M-RET answers as typed */
	lattice_minibuffer_read(mb, "Name:", "lat", c, NULL, NULL, NULL, FALSE, on_done, &a, NULL);
	g_assert_false(lattice_minibuffer_get_require_match(mb));
	g_assert_cmpuint(lattice_minibuffer_get_cursor(mb), ==, 3);
	keys(mb, "M-RET");
	g_assert_cmpstr(a.value, ==, "lat");
	g_assert_cmpint(a.kind, ==, -1);
	g_free(a.value);
}

static void
test_editing(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	Answer a = { 0 };

	lattice_minibuffer_read(mb, "Edit:", "~/Documents/notes", NULL, NULL, NULL, NULL, FALSE, on_done, &a, NULL);
	keys(mb, "C-w");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "~/Documents/");
	keys(mb, "C-w");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "~/");
	keys(mb, "C-a");
	g_assert_cmpuint(lattice_minibuffer_get_cursor(mb), ==, 0);
	type(mb, "x");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "x~/");
	keys(mb, "C-d");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "x/");
	keys(mb, "C-e DEL");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "x");
	type(mb, "yz");
	keys(mb, "Left C-K");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "xy");
	keys(mb, "DEL");
	/* a paste: newlines and controls become spaces; UTF-8 is characters */
	lattice_minibuffer_insert(mb, "a\nb\t\xc3\xa9");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "xa b \xc3\xa9");
	g_assert_cmpuint(lattice_minibuffer_get_cursor(mb), ==, 6);
	keys(mb, "DEL");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "xa b ");
	/* invalid UTF-8 is not pasted */
	lattice_minibuffer_insert(mb, "\xff");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "xa b ");
	/* C-y is the frontend's */
	g_assert_false(lattice_minibuffer_handle_key(mb, "C-y"));
	keys(mb, "C-u");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "");
	keys(mb, "C-g");
}

static GPtrArray *
files_completer(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	(void)user_data;
	return lattice_minibuffer_complete_files(input, query);
}

static void
test_files(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autofree gchar *dir = g_dir_make_tmp("lattice-mb-XXXXXX", NULL);
	g_autofree gchar *sub = g_build_filename(dir, "docs", NULL);
	g_autofree gchar *file = g_build_filename(dir, "dragon.png", NULL);
	g_autofree gchar *hidden = g_build_filename(dir, ".secret", NULL);
	g_autofree gchar *inner = g_build_filename(sub, "readme.org", NULL);
	g_autofree gchar *input = g_strconcat(dir, "/", NULL);
	g_autofree gchar *query = NULL;
	g_autoptr(GPtrArray) list = NULL;
	Answer a = { 0 };

	g_assert_cmpint(g_mkdir(sub, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file, "x", 1, NULL));
	g_assert_true(g_file_set_contents(hidden, "x", 1, NULL));
	g_assert_true(g_file_set_contents(inner, "x", 1, NULL));

	/* directories first, no hidden entries, values in the typed spelling */
	list = lattice_minibuffer_complete_files(input, &query);
	g_assert_cmpstr(query, ==, "");
	g_assert_cmpuint(list->len, ==, 2);
	g_assert_cmpint(lattice_candidate_get_kind(g_ptr_array_index(list, 0)), ==, LATTICE_CANDIDATE_DIRECTORY);
	g_assert_cmpstr(lattice_candidate_get_label(g_ptr_array_index(list, 0)), ==, "docs/");
	g_assert_true(g_str_has_suffix(lattice_candidate_get_value(g_ptr_array_index(list, 0)), "/docs/"));
	g_clear_pointer(&list, g_ptr_array_unref);
	g_clear_pointer(&query, g_free);
	/* a leading dot shows the hidden ones only */
	{
		g_autofree gchar *dot = g_strconcat(dir, "/.", NULL);

		list = lattice_minibuffer_complete_files(dot, &query);
		g_assert_cmpuint(list->len, ==, 1);
		g_assert_cmpstr(lattice_candidate_get_label(g_ptr_array_index(list, 0)), ==, ".secret");
	}

	/* in a prompt: narrow, descend with RET, answer with the file */
	lattice_minibuffer_read(mb, "File:", input, NULL, files_completer, NULL, NULL, FALSE, on_done, &a, NULL);
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 2);
	type(mb, "dc");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 1);
	keys(mb, "RET");
	g_assert_cmpuint(a.calls, ==, 0);
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(mb), "/docs/"));
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 1);
	keys(mb, "RET");
	g_assert_cmpuint(a.calls, ==, 1);
	g_assert_true(g_str_has_suffix(a.value, "/docs/readme.org"));
	g_assert_cmpint(a.kind, ==, LATTICE_CANDIDATE_FILE);
	g_free(a.value);

	g_remove(inner);
	g_rmdir(sub);
	g_remove(file);
	g_remove(hidden);
	g_rmdir(dir);
}

static void
test_echo(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	g_autoptr(GPtrArray) hints = NULL;
	guint changes = 0;

	g_signal_connect_swapped(mb, "changed", G_CALLBACK(g_atomic_int_inc), &changes);
	g_assert_cmpint(lattice_keymap_feed(map, "C-x", TRUE, NULL), ==, LATTICE_KEY_RESULT_PENDING);
	hints = lattice_keymap_get_continuations(map, TRUE);
	lattice_minibuffer_echo(mb, lattice_keymap_get_pending(map), hints);
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_ECHO);
	g_assert_cmpstr(lattice_minibuffer_get_sequence(mb), ==, "C-x");
	g_assert_cmpuint(lattice_minibuffer_get_hints(mb)->len, ==, hints->len);
	lattice_minibuffer_echo(mb, NULL, NULL);
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_HIDDEN);
	lattice_minibuffer_message(mb, "C-x C-z is undefined");
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_MESSAGE);
	g_assert_cmpuint(changes, >=, 3);
}

/* ── the commands, on the demo ───────────────────────────────────────── */

typedef struct
{
	LatticeApp        *app;
	LatticeMinibuffer *mb;
	LatticeKeymap     *map;
	LatticeCommands   *cmds;
	gchar             *opened;
	gchar             *attached;
} Fixture;

static void
on_open_room(
	LatticeCommands *cmds,
	const gchar     *room_id,
	gpointer         user_data
){
	Fixture *f = user_data;

	(void)cmds;
	g_free(f->opened);
	f->opened = g_strdup(room_id);
}

static void
on_attach_file(
	LatticeCommands *cmds,
	const gchar     *path,
	gpointer         user_data
){
	Fixture *f = user_data;

	(void)cmds;
	g_free(f->attached);
	f->attached = g_strdup(path);
}

static void
fixture_setup(
	Fixture *f
){
	g_autoptr(LatticeConfig) config = lattice_config_new();

	f->app = lattice_app_new(config);
	lattice_app_activate_demo(f->app);
	f->mb = lattice_minibuffer_new();
	f->map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_DOOM);
	f->cmds = lattice_commands_new(f->app, f->mb, f->map);
	g_signal_connect(f->cmds, "open-room", G_CALLBACK(on_open_room), f);
	g_signal_connect(f->cmds, "attach-file", G_CALLBACK(on_attach_file), f);
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_object(&f->cmds);
	g_clear_object(&f->map);
	g_clear_object(&f->mb);
	g_clear_object(&f->app);
	g_free(f->opened);
	g_free(f->attached);
}

/* Spins the main loop until the minibuffer reports "Wrote ..." (the
 * file is complete then), 5 s at most. */
static gboolean
wait_for_written(
	LatticeMinibuffer *mb,
	const gchar       *path
){
	gint64 until = g_get_monotonic_time() + lattice_test_patience(5);

	while (!g_str_has_prefix(lattice_minibuffer_get_message(mb) != NULL ? lattice_minibuffer_get_message(mb) : "",
	                         "Wrote") && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/* mute-room: the room on show comes first; by name; again unmutes it */
static void
test_mute_room(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	lattice_commands_set_room_id(f.cmds, WEEKEND);
	g_assert_true(lattice_commands_run(f.cmds, "mute-room"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Mute or unmute room:");
	g_assert_cmpstr(lattice_candidate_get_value(lattice_minibuffer_get_match(f.mb, 0)), ==, WEEKEND);
	g_assert_cmpstr(lattice_candidate_get_detail(lattice_minibuffer_get_match(f.mb, 0)), ==, "notifies");
	keys(f.mb, "RET");
	g_assert_true(lattice_app_get_room_muted(f.app, WEEKEND));
	g_assert_false(lattice_app_get_room_muted(f.app, LATTICE_DEMO_ROOM_ID));

	g_assert_true(lattice_commands_run(f.cmds, "mute-room"));
	type(f.mb, "weekend");
	g_assert_cmpstr(lattice_candidate_get_detail(lattice_minibuffer_get_match(f.mb, 0)), ==, "muted on this device");
	keys(f.mb, "RET");
	g_assert_false(lattice_app_get_room_muted(f.app, WEEKEND));

	/* leaving the prompt changes nothing */
	g_assert_true(lattice_commands_run(f.cmds, "mute-room"));
	keys(f.mb, "C-g");
	g_assert_false(lattice_app_get_room_muted(f.app, WEEKEND));
	fixture_teardown(&f);
}

/* mute-space: a space from the prompt; the same again unmutes it */
static void
test_mute_space(void)
{
	Fixture f = { 0 };

	fixture_setup(&f);
	g_assert_true(lattice_commands_run(f.cmds, "mute-space"));
	type(f.mb, "Friends");
	g_assert_cmpstr(lattice_candidate_get_detail(lattice_minibuffer_get_match(f.mb, 0)), ==, "notifies");
	keys(f.mb, "RET");
	g_assert_true(lattice_app_get_space_muted(f.app, LATTICE_DEMO_SPACE_FRIENDS));
	g_assert_false(lattice_app_get_space_muted(f.app, LATTICE_DEMO_SPACE_UPSTREAM));

	g_assert_true(lattice_commands_run(f.cmds, "mute-space"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Mute or unmute space:");
	type(f.mb, "Friends");
	g_assert_cmpstr(lattice_candidate_get_detail(lattice_minibuffer_get_match(f.mb, 0)), ==, "muted on this device");
	keys(f.mb, "RET");
	g_assert_false(lattice_app_get_space_muted(f.app, LATTICE_DEMO_SPACE_FRIENDS));

	/* leaving the prompt changes nothing */
	g_assert_true(lattice_commands_run(f.cmds, "mute-space"));
	keys(f.mb, "C-g");
	g_assert_false(lattice_app_get_space_muted(f.app, LATTICE_DEMO_SPACE_FRIENDS));
	fixture_teardown(&f);
}

static void
test_rooms(void)
{
	Fixture f = { 0 };
	g_autoptr(GPtrArray) rooms = NULL;
	gint i;

	fixture_setup(&f);
	lattice_commands_set_room_id(f.cmds, ALICE_ROOM);
	rooms = lattice_commands_room_candidates(f.cmds);
	g_assert_cmpuint(rooms->len, >, 3);
	/* the room shown is last */
	g_assert_cmpstr(lattice_candidate_get_value(g_ptr_array_index(rooms, rooms->len - 1)), ==, ALICE_ROOM);

	/* switch-room: words narrow, RET opens */
	g_assert_true(lattice_commands_run(f.cmds, "switch-room"));
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	type(f.mb, "weekend");
	keys(f.mb, "RET");
	g_assert_cmpstr(f.opened, ==, WEEKEND);

	/* find-file is files only (rooms are C-x b): it starts at ~/ */
	g_assert_true(lattice_commands_run(f.cmds, "find-file"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Find file:");
	g_assert_cmpstr(lattice_minibuffer_get_input(f.mb), ==, "~/");
	keys(f.mb, "C-g");

	/* M-x: the commands with their keys; choosing one runs it */
	g_assert_true(lattice_commands_run(f.cmds, "execute-command"));
	for (i = 0; i < (gint)lattice_minibuffer_get_n_matches(f.mb); i++)
	{
		const LatticeCandidate *c = lattice_minibuffer_get_match(f.mb, (guint)i);

		if (g_strcmp0(lattice_candidate_get_label(c), "find-file") == 0)
			g_assert_nonnull(strstr(lattice_candidate_get_detail(c), "(C-x C-f)"));
	}
	type(f.mb, "switch-room");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Switch to room:");
	keys(f.mb, "C-g");

	/* an unknown command says so */
	g_assert_false(lattice_commands_run(f.cmds, "split-right"));
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "split-right is not available here");

	/* describe-bindings lists the keys */
	g_assert_true(lattice_commands_run(f.cmds, "describe-bindings"));
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), >, 20);
	keys(f.mb, "C-g");
	fixture_teardown(&f);
}

/* the work a prompt started off the main loop (directory listings, path
 * checks) done and its answers delivered */
static void
settle(void)
{
	gint64 end;

	/* the deadline is taken after the flush: a slow worker must not use up
	 * the time in which its answers are delivered */
	lattice_io_flush();
	end = g_get_monotonic_time() + G_USEC_PER_SEC / 4;
	while (g_get_monotonic_time() < end)
	{
		while (g_main_context_iteration(NULL, FALSE))
			;
		g_usleep(2000);
	}
}

static void
test_find_file_attaches(void)
{
	Fixture f = { 0 };
	g_autofree gchar *dir = g_dir_make_tmp("lattice-attach-XXXXXX", NULL);
	g_autofree gchar *file = g_strconcat(dir, "/photo.png", NULL);

	fixture_setup(&f);
	g_assert_true(g_file_set_contents(file, "png", 3, NULL));
	/* no room: it says so */
	g_assert_true(lattice_commands_run(f.cmds, "attach-file"));
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Open a room to attach a file");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), !=, LATTICE_MINIBUFFER_PROMPT);

	lattice_commands_set_room_id(f.cmds, WEEKEND);
	g_assert_true(lattice_commands_run(f.cmds, "find-file"));
	keys(f.mb, "C-u");
	lattice_minibuffer_insert(f.mb, dir);
	type(f.mb, "/ph");
	settle();   /* the folder is listed on a worker thread */
	keys(f.mb, "RET");
	settle();   /* the file is checked off the main loop */
	g_assert_cmpstr(f.attached, ==, file);
	/* a missing file is refused */
	g_clear_pointer(&f.attached, g_free);
	g_assert_true(lattice_commands_run(f.cmds, "find-file /nonexistent/x.png"));
	keys(f.mb, "M-RET");
	settle();
	g_assert_null(f.attached);
	g_assert_nonnull(strstr(lattice_minibuffer_get_message(f.mb), "No such file"));
	g_remove(file);
	g_rmdir(dir);
	fixture_teardown(&f);
}

static void
test_save(void)
{
	Fixture f = { 0 };
	g_autofree gchar *dir = g_dir_make_tmp("lattice-save-XXXXXX", NULL);
	g_autofree gchar *chat = g_build_filename(dir, "alice.org", NULL);
	g_autofree gchar *image = g_build_filename(dir, "ridge.png", NULL);
	g_autofree gchar *contents = NULL;

	fixture_setup(&f);
	lattice_commands_set_room_id(f.cmds, ALICE_ROOM);

	/* the chat: Chat history, org, the file; the encrypted room asks */
	g_assert_true(lattice_commands_run(f.cmds, "save"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save:");
	type(f.mb, "chat");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save the chat as:");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save the chat to:");
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(f.mb), ".org"));
	keys(f.mb, "C-u");
	lattice_minibuffer_insert(f.mb, chat);
	keys(f.mb, "M-RET");
	settle();   /* the path is checked off the main loop */
	g_assert_nonnull(strstr(lattice_minibuffer_get_prompt(f.mb), "encrypted"));
	type(f.mb, "yes");
	keys(f.mb, "RET");
	g_assert_true(wait_for_written(f.mb, chat));
	g_assert_true(g_file_get_contents(chat, &contents, NULL, NULL));
	g_assert_nonnull(strstr(contents, "#+title"));

	/* again: it exists, overwrite is asked; no keeps it */
	g_assert_true(lattice_commands_run(f.cmds, "save chat"));
	keys(f.mb, "RET C-u");
	lattice_minibuffer_insert(f.mb, chat);
	keys(f.mb, "M-RET");
	settle();
	g_assert_nonnull(strstr(lattice_minibuffer_get_prompt(f.mb), "overwrite"));
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Not done");

	/* an attachment: the newest first, then where */
	g_assert_true(lattice_commands_run(f.cmds, "save attachment"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save attachment:");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), >=, 1);
	type(f.mb, "ridge");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save the attachment to:");
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(f.mb), ".png"));
	keys(f.mb, "C-u");
	lattice_minibuffer_insert(f.mb, image);
	keys(f.mb, "M-RET");
	g_assert_true(wait_for_written(f.mb, image));
	{
		GStatBuf st;

		g_assert_cmpint(g_stat(image, &st), ==, 0);
		g_assert_cmpint(st.st_size, >, 0);
		/* private: the owner only */
		g_assert_cmpint(st.st_mode & 0077, ==, 0);
	}
	g_remove(chat);
	g_remove(image);
	g_rmdir(dir);
	fixture_teardown(&f);
}

/* C-x C-s, Video: the room's linked video, a name offered in Downloads,
 * written by yt-dlp (a fake one here; the demo's link stands for a real
 * page through LATTICE_VIDEO_DEMO_URL); Attachment lists it too */
static void
test_save_video(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-save-video-XXXXXX", NULL);
	g_autofree gchar *target = g_build_filename(dir, "trail.mp4", NULL);
	g_autofree gchar *fixtures = g_build_filename(LATTICE_TEST_FIXTURES, "video", NULL);
	g_autofree gchar *script = g_build_filename(fixtures, "fake-yt-dlp.sh", NULL);
	g_autofree gchar *quoted_script = g_shell_quote(script);
	g_autofree gchar *quoted_dir = g_shell_quote(fixtures);
	g_autofree gchar *command = g_strdup_printf("bash %s %s", quoted_script, quoted_dir);
	g_autofree gchar *contents = NULL;
	gint64 until;

#ifdef G_OS_WIN32
	g_test_skip("its stand-in for yt-dlp is a shell script");
	return;
#endif
	fixture_setup(&f);
	g_assert_true(lattice_config_set_string(lattice_app_get_config(f.app), "media.video.ytdlp", command, &error));
	g_setenv("LATTICE_VIDEO_DEMO_URL", "https://youtube.com/watch?v=abc", TRUE);
	lattice_commands_set_room_id(f.cmds, WEEKEND);

	/* the Save menu offers videos */
	g_assert_true(lattice_commands_run(f.cmds, "save"));
	type(f.mb, "video");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save video:");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), ==, 1);
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save the video to:");
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(f.mb), "/youtube-lattice-demo.mp4"));
	keys(f.mb, "C-u");
	lattice_minibuffer_insert(f.mb, target);
	keys(f.mb, "M-RET");
	g_assert_true(wait_for_written(f.mb, target));
	g_assert_true(g_file_get_contents(target, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "fake video");

	/* Attachment lists the linked video too; saving it again asks first */
	g_assert_true(lattice_commands_run(f.cmds, "save attachment"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save attachment:");
	type(f.mb, "youtube");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Save the video to:");
	keys(f.mb, "C-u");
	lattice_minibuffer_insert(f.mb, target);
	keys(f.mb, "M-RET");
	settle();
	g_assert_nonnull(strstr(lattice_minibuffer_get_prompt(f.mb), "overwrite"));
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Not done");

	/* without a stand-in page the demo has nothing to download */
	g_unsetenv("LATTICE_VIDEO_DEMO_URL");
	g_remove(target);
	g_assert_true(lattice_commands_run(f.cmds, "save video"));
	keys(f.mb, "RET C-u");
	lattice_minibuffer_insert(f.mb, target);
	keys(f.mb, "M-RET");
	until = g_get_monotonic_time() + lattice_test_patience(5);
	while (!g_str_has_prefix(lattice_minibuffer_get_message(f.mb) != NULL ? lattice_minibuffer_get_message(f.mb) : "",
	                         "Could not") && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_nonnull(strstr(lattice_minibuffer_get_message(f.mb), "test patterns"));
	g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));

	g_rmdir(dir);
	fixture_teardown(&f);
}

static void
on_open_event(
	LatticeCommands *cmds,
	const gchar     *room_id,
	const gchar     *event_id,
	gint64           ts_ms,
	gpointer         user_data
){
	gchar **out = user_data;

	(void)cmds;
	(void)ts_ms;
	g_free(*out);
	*out = g_strdup_printf("%s %s", room_id, event_id);
}

/* the message until @text says it (or 5 s) */
static void
wait_message(
	LatticeMinibuffer *mb,
	const gchar       *text
){
	gint64 until = g_get_monotonic_time() + lattice_test_patience(5);

	while (g_strcmp0(lattice_minibuffer_get_message(mb), text) != 0 && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, text);
}

/* M-x pinned-messages lists the pins (newest first) and shows the one
 * chosen; pin-message pins a recent message; unpin-message unpins */
static void
test_pinned_messages(void)
{
	Fixture f = { 0 };
	g_autofree gchar *opened = NULL;
	LatticeRoom *room;

	fixture_setup(&f);
	g_signal_connect(f.cmds, "open-event", G_CALLBACK(on_open_event), &opened);
	lattice_commands_set_room_id(f.cmds, LATTICE_DEMO_ROOM_ID);
	room = lattice_app_get_room(f.app, LATTICE_DEMO_ROOM_ID);

	g_assert_true(lattice_commands_run(f.cmds, "pinned-messages"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Pinned message:");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), ==, 2);
	keys(f.mb, "RET");
	g_assert_cmpstr(opened, ==, LATTICE_DEMO_ROOM_ID " $dev-12");

	/* pin one more: the newest message in the list first */
	g_assert_true(lattice_commands_run(f.cmds, "pin-message"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Pin:");
	g_assert_false(lattice_room_is_pinned(room, "$dev-02"));
	type(f.mb, "Reviews welcome");
	keys(f.mb, "RET");
	wait_message(f.mb, "Pinned");
	g_assert_true(lattice_room_is_pinned(room, "$dev-02"));

	g_assert_true(lattice_commands_run(f.cmds, "unpin-message"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Unpin:");
	type(f.mb, "tar.xz");
	keys(f.mb, "RET");
	wait_message(f.mb, "Unpinned");
	g_assert_false(lattice_room_is_pinned(room, "$dev-12"));

	/* a room without pins says so */
	lattice_commands_set_room_id(f.cmds, WEEKEND);
	g_assert_true(lattice_commands_run(f.cmds, "pinned-messages"));
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "No pinned messages in this room");
	fixture_teardown(&f);
}

typedef struct
{
	gchar *copied;
	gchar *shown_title;
	gchar *shown_text;
	gchar *thread;
	gchar *composer;
	guint  focused;
} Sink;

static void
sink_clear(
	Sink *k
){
	g_free(k->copied);
	g_free(k->shown_title);
	g_free(k->shown_text);
	g_free(k->thread);
	g_free(k->composer);
}

static void
on_copy_text(
	LatticeCommands *cmds,
	const gchar     *text,
	gpointer         user_data
){
	Sink *k = user_data;

	(void)cmds;
	g_free(k->copied);
	k->copied = g_strdup(text);
}

static void
on_show_text(
	LatticeCommands *cmds,
	const gchar     *title,
	const gchar     *text,
	gpointer         user_data
){
	Sink *k = user_data;

	(void)cmds;
	g_free(k->shown_title);
	g_free(k->shown_text);
	k->shown_title = g_strdup(title);
	k->shown_text = g_strdup(text);
}

static void
on_open_thread(
	LatticeCommands *cmds,
	const gchar     *room_id,
	const gchar     *root_id,
	gpointer         user_data
){
	Sink *k = user_data;

	(void)cmds;
	g_free(k->thread);
	k->thread = g_strdup_printf("%s %s", room_id, root_id);
}

static void
on_composer_text(
	LatticeCommands *cmds,
	const gchar     *text,
	gpointer         user_data
){
	Sink *k = user_data;

	(void)cmds;
	g_free(k->composer);
	k->composer = g_strdup(text);
}

static void
on_focus_composer(
	LatticeCommands *cmds,
	gpointer         user_data
){
	(void)cmds;
	((Sink *)user_data)->focused++;
}

/* whether the open prompt offers @value */
static gboolean
offers(
	LatticeMinibuffer *mb,
	const gchar       *value
){
	guint i;

	for (i = 0; i < lattice_minibuffer_get_n_matches(mb); i++)
		if (g_strcmp0(lattice_candidate_get_value(lattice_minibuffer_get_match(mb, i)), value) == 0)
			return TRUE;
	return FALSE;
}

/* M-x message-actions, the message chosen by typing @what, then @action */
static void
act_on(
	Fixture     *f,
	const gchar *what,
	const gchar *action
){
	g_assert_true(lattice_commands_run(f->cmds, "message-actions"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f->mb), ==, "Message:");
	type(f->mb, what);
	keys(f->mb, "RET");
	g_assert_cmpint(lattice_minibuffer_get_state(f->mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_true(offers(f->mb, action));
	/* down the list to it (the values are not what the labels say) */
	while (g_strcmp0(lattice_candidate_get_value(lattice_minibuffer_get_match(
	                     f->mb, (guint)lattice_minibuffer_get_selected(f->mb))), action) != 0)
		keys(f->mb, "C-j");
	keys(f->mb, "RET");
}

/*
 * M-x message-actions: a message, then what to do with it.  The actions
 * offered follow the message (Edit only on your own, Report only on
 * someone else's); each does what GTK's menu does, through the
 * frontend's signals where only a frontend can (the clipboard, a text to
 * read, the thread pane).
 */
static void
test_message_actions(void)
{
	Fixture f = { 0 };
	Sink k = { 0 };
	LatticeRoom *room;
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;

	fixture_setup(&f);
	g_signal_connect(f.cmds, "copy-text", G_CALLBACK(on_copy_text), &k);
	g_signal_connect(f.cmds, "show-text", G_CALLBACK(on_show_text), &k);
	g_signal_connect(f.cmds, "open-thread", G_CALLBACK(on_open_thread), &k);
	g_signal_connect(f.cmds, "composer-text", G_CALLBACK(on_composer_text), &k);
	g_signal_connect(f.cmds, "focus-composer", G_CALLBACK(on_focus_composer), &k);
	lattice_commands_set_room_id(f.cmds, LATTICE_DEMO_ROOM_ID);
	room = lattice_app_get_room(f.app, LATTICE_DEMO_ROOM_ID);
	timeline = lattice_app_get_timeline(f.app, LATTICE_DEMO_ROOM_ID);
	controller = lattice_app_get_chat_controller(f.app, LATTICE_DEMO_ROOM_ID);

	/* someone else's message: no Edit, but Report; your own: Edit, no Report */
	g_assert_true(lattice_commands_run(f.cmds, "message-actions"));
	type(f.mb, "Reviews welcome");
	keys(f.mb, "RET");
	g_assert_true(offers(f.mb, "reply"));
	g_assert_true(offers(f.mb, "react"));
	g_assert_true(offers(f.mb, "copy-org"));
	g_assert_true(offers(f.mb, "report"));
	g_assert_false(offers(f.mb, "edit"));
	keys(f.mb, "C-g");
	g_assert_true(lattice_commands_run(f.cmds, "message-actions"));
	type(f.mb, "take the GTK half");
	keys(f.mb, "RET");
	g_assert_true(offers(f.mb, "edit"));
	g_assert_false(offers(f.mb, "report"));
	keys(f.mb, "C-g");

	/* Copy as org and as Markdown: the code span kept */
	act_on(&f, "Reviews welcome", "copy-org");
	g_assert_cmpstr(k.copied, ==, "Reviews welcome, especially on the ~items-changed~ diffing.");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Copied as org");
	act_on(&f, "Reviews welcome", "copy-markdown");
	g_assert_cmpstr(k.copied, ==, "Reviews welcome, especially on the `items-changed` diffing.");

	/* Copy link: matrix.to, with the room's server to route through */
	act_on(&f, "Reviews welcome", "copy-link");
	g_assert_true(g_str_has_prefix(k.copied, "https://matrix.to/#/"));
	g_assert_nonnull(strstr(k.copied, "$dev-02"));
	g_assert_nonnull(strstr(k.copied, "via=lattice.demo"));

	/* View source */
	act_on(&f, "Reviews welcome", "source");
	g_assert_cmpstr(k.shown_title, ==, "Message source");
	g_assert_nonnull(strstr(k.shown_text, "event_id:  $dev-02"));
	g_assert_nonnull(strstr(k.shown_text, "<code>items-changed</code>"));

	/* Share: the link copied and shown */
	act_on(&f, "Reviews welcome", "share");
	g_assert_cmpstr(k.shown_title, ==, "Share message");
	g_assert_true(g_str_has_prefix(k.shown_text, k.copied));

	/* Save: only what has a file, only mxc://, and a stranger's file name
	 * cannot leave the folder or hide */
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $dev-02"));
	g_assert_false(offers(f.mb, "save"));
	keys(f.mb, "C-g");
	lattice_commands_save_attachment(f.cmds, "https://example.org/x", "x.png");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), !=, LATTICE_MINIBUFFER_PROMPT);
	lattice_commands_save_attachment(f.cmds, "mxc://example.org/x", "../../.bash\nrc");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(f.mb), G_DIR_SEPARATOR_S "attachment.bash_rc"));
	g_assert_null(strstr(lattice_minibuffer_get_input(f.mb), ".."));
	keys(f.mb, "C-g");

	/* Reply, Reply in thread */
	act_on(&f, "Reviews welcome", "reply");
	g_assert_cmpstr(lattice_chat_controller_get_reply_to(controller), ==, "$dev-02");
	g_assert_cmpuint(k.focused, ==, 1);
	lattice_chat_controller_set_reply_to(controller, NULL);
	act_on(&f, "Reviews welcome", "thread");
	g_assert_cmpstr(k.thread, ==, LATTICE_DEMO_ROOM_ID " $dev-02");

	/* React: a :shortcode: and an emoji typed; the same one again takes it back */
	act_on(&f, "Reviews welcome", "react");
	type(f.mb, ":rocket:");
	keys(f.mb, "M-RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Reacted with \xf0\x9f\x9a\x80");
	{
		gint64 until = g_get_monotonic_time() + lattice_test_patience(5);
		gboolean found = FALSE;

		/* the reaction shows on the row a main-loop turn later */
		while (!found && g_get_monotonic_time() < until)
		{
			LatticeTimelineItem *item = lattice_timeline_model_lookup(timeline, "$dev-02", NULL);
			GListModel *reactions = lattice_timeline_item_get_reactions(item);
			guint i;

			for (i = 0; i < g_list_model_get_n_items(reactions); i++)
			{
				g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);

				found = found || g_strcmp0(lattice_reaction_get_key(r), "\xf0\x9f\x9a\x80") == 0;
			}
			g_main_context_iteration(NULL, FALSE);
		}
		g_assert_true(found);
	}

	/* Edit (your own): the composer gets its text */
	act_on(&f, "take the GTK half", "edit");
	g_assert_cmpstr(k.composer, ==, "Thanks Alice! I'll take the GTK half tomorrow.");
	lattice_chat_controller_cancel(controller);

	/* Pin, then Unpin */
	act_on(&f, "Reviews welcome", "pin");
	wait_message(f.mb, "Pinned");
	g_assert_true(lattice_room_is_pinned(room, "$dev-02"));
	act_on(&f, "Reviews welcome", "unpin");
	wait_message(f.mb, "Unpinned");
	g_assert_false(lattice_room_is_pinned(room, "$dev-02"));

	/* Forward: to another room */
	act_on(&f, "Reviews welcome", "forward");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Forward to:");
	type(f.mb, "Weekend");
	keys(f.mb, "RET");
	/* from an encrypted room into one that is not: asked first */
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==,
	                "Forward an encrypted message into a room that is not encrypted?");
	type(f.mb, "yes");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Forwarded");

	/* Remove (your own): a reason, then yes */
	act_on(&f, "take the GTK half", "remove");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Remove: the reason (optional):");
	type(f.mb, "wrong room");
	keys(f.mb, "M-RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Remove this message for everyone?");
	type(f.mb, "yes");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Removed");
	{
		gint64 until = g_get_monotonic_time() + lattice_test_patience(5);
		LatticeTimelineItem *gone = lattice_timeline_model_lookup(timeline, "$dev-04", NULL);

		while (gone != NULL && lattice_timeline_item_get_kind(gone) != LATTICE_TIMELINE_ITEM_KIND_REDACTED &&
		       g_get_monotonic_time() < until)
		{
			g_main_context_iteration(NULL, FALSE);
			gone = lattice_timeline_model_lookup(timeline, "$dev-04", NULL);
		}
		g_assert_true(gone == NULL || lattice_timeline_item_get_kind(gone) == LATTICE_TIMELINE_ITEM_KIND_REDACTED);
	}

	/* "$event ACTION" does it at once (the terminal's keys): toggle-pin both ways */
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $dev-02 copy-plain"));
	g_assert_cmpstr(k.copied, ==, "Reviews welcome, especially on the `items-changed` diffing.");
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $dev-02 toggle-pin"));
	wait_message(f.mb, "Pinned");
	g_assert_true(lattice_room_is_pinned(room, "$dev-02"));
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $dev-02 toggle-pin"));
	wait_message(f.mb, "Unpinned");
	g_assert_false(lattice_room_is_pinned(room, "$dev-02"));
	/* a reply inside a thread (not in the room's timeline) is found too */
	g_assert_nonnull(lattice_app_get_thread_timeline(f.app, LATTICE_DEMO_ROOM_ID, "$dev-02"));
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $thr-02 source"));
	g_assert_nonnull(strstr(k.shown_text, "event_id:  $thr-02"));

	/* an event id as the argument skips the first question; one not here says so */
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $dev-02"));
	g_assert_true(offers(f.mb, "copy-plain"));
	keys(f.mb, "C-g");
	g_assert_true(lattice_commands_run(f.cmds, "message-actions $nowhere"));
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "That message is gone");
	sink_clear(&k);
	fixture_teardown(&f);
}

/* the frontends' file completer: the folder is listed on a worker thread;
 * until it is in there is nothing, then the prompt is refreshed with it */
/* An action in an open prompt: what was chosen, and what it then does. */
typedef struct
{
	LatticeMinibuffer *mb;
	GPtrArray         *extra;    /* candidates the completer adds */
	guint              calls;
	gchar             *value;
	gboolean           freed;
} Offer;

static GPtrArray *
offer_complete(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	Offer *offer = user_data;
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	guint i;

	(void)input;
	*query = g_strdup("");
	for (i = 0; i < offer->extra->len; i++)
	{
		const gchar *name = g_ptr_array_index(offer->extra, i);

		g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, name, NULL, NULL));
	}
	g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_ACTION, "Get more", "keeps this open", "more"));
	return out;
}

static void
on_offer(
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Offer *offer = user_data;

	offer->calls++;
	g_free(offer->value);
	offer->value = g_strdup(lattice_candidate_get_value(candidate));
	/* acting may change the candidates under the one chosen */
	g_ptr_array_add(offer->extra, (gpointer)"arrived");
	lattice_minibuffer_refresh(offer->mb);
}

static void
offer_free(
	gpointer data
){
	((Offer *)data)->freed = TRUE;
}

/*
 * Actions and the note: RET (or a click) on an action runs it and leaves
 * the prompt, its words and the selection alone; matches arriving under a
 * selection the user made do not move it; a long list keeps its place
 * while an action below it is selected; all of it is gone with the prompt.
 */
static void
test_actions(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(GPtrArray) extra = g_ptr_array_new();
	Offer offer = { mb, extra, 0, NULL, FALSE };
	Answer answer = { 0 };
	guint i;

	/* without a prompt: no note, and the data is let go of at once */
	lattice_minibuffer_set_note(mb, "nothing to say it about");
	g_assert_null(lattice_minibuffer_get_note(mb));
	lattice_minibuffer_set_action(mb, on_offer, &offer, offer_free);
	g_assert_true(offer.freed);
	offer.freed = FALSE;

	g_ptr_array_add(extra, (gpointer)"one");
	g_ptr_array_add(extra, (gpointer)"two");
	g_ptr_array_add(extra, (gpointer)"three");
	lattice_minibuffer_read(mb, "Search:", "words", NULL, offer_complete, &offer, NULL, FALSE, on_done, &answer, NULL);
	lattice_minibuffer_set_action(mb, on_offer, &offer, offer_free);
	lattice_minibuffer_set_note(mb, "Searched back to 3 December.");
	g_assert_cmpstr(lattice_minibuffer_get_note(mb), ==, "Searched back to 3 December.");
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(mb), ==, 1);

	/* one up from the first row, and one down back to it */
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 0);
	keys(mb, "Up");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 3);
	keys(mb, "Down");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 0);
	/* TAB on an action completes nothing: the words stay */
	keys(mb, "Up TAB");
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "words");

	/* RET: done, the prompt and the selection stay where they were */
	keys(mb, "RET");
	g_assert_cmpuint(offer.calls, ==, 1);
	g_assert_cmpstr(offer.value, ==, "more");
	g_assert_cmpuint(answer.calls, ==, 0);
	g_assert_cmpint(lattice_minibuffer_get_state(mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "words");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 5);
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 4);

	/* a match the user moved to stays selected by what it is */
	g_assert_true(lattice_minibuffer_select(mb, "two"));
	g_assert_false(lattice_minibuffer_select(mb, "nothing like it"));
	g_ptr_array_insert(extra, 0, (gpointer)"zero");
	lattice_minibuffer_refresh(mb);
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(mb,
	                (guint)lattice_minibuffer_get_selected(mb))), ==, "two");
	/* gone: the first; typing: the first */
	g_ptr_array_remove(extra, (gpointer)"two");
	lattice_minibuffer_refresh(mb);
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 0);
	lattice_minibuffer_select(mb, "three");
	keys(mb, "x");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 0);

	/* a long list: the action is not one of its rows, and the list stays
	 * at the end it was left at */
	for (i = 0; i < 40; i++)
		g_ptr_array_add(extra, (gpointer)"filler");
	lattice_minibuffer_refresh(mb);
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 45);
	keys(mb, "Up");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 44);
	g_assert_cmpuint(lattice_minibuffer_get_first_visible(mb, 12), ==, 0);
	keys(mb, "Up");
	g_assert_cmpuint(lattice_minibuffer_get_first_visible(mb, 12), ==, 32);
	keys(mb, "Down");
	g_assert_cmpint(lattice_minibuffer_get_selected(mb), ==, 44);
	g_assert_cmpuint(lattice_minibuffer_get_first_visible(mb, 12), ==, 32);

	/* clicks: an action acts, a match answers, nothing beyond the list */
	lattice_minibuffer_choose(mb, 44);
	g_assert_cmpuint(offer.calls, ==, 2);
	g_assert_cmpuint(answer.calls, ==, 0);
	lattice_minibuffer_choose(mb, 4000);
	g_assert_cmpuint(answer.calls, ==, 0);
	g_assert_false(offer.freed);
	lattice_minibuffer_choose(mb, 1);
	g_assert_cmpuint(answer.calls, ==, 1);
	g_assert_cmpstr(answer.value, ==, "one");
	g_assert_true(offer.freed);
	g_assert_null(lattice_minibuffer_get_note(mb));
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(mb), ==, 0);
	g_free(answer.value);
	g_free(offer.value);
}

/* The offline demo has its whole chats: a search says so, offers nothing. */
static void
test_search_demo_note(void)
{
	Fixture f = { 0 };
	gint64 until;

	fixture_setup(&f);
	/* no room open: every room, not a refusal */
	lattice_commands_set_room_id(f.cmds, NULL);
	g_assert_true(lattice_commands_run(f.cmds, "search-room"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Search all rooms:");
	lattice_minibuffer_cancel(f.mb);
	lattice_commands_set_room_id(f.cmds, WEEKEND);
	g_assert_true(lattice_commands_run(f.cmds, "search-room"));
	g_assert_null(lattice_minibuffer_get_note(f.mb));
	lattice_minibuffer_insert(f.mb, "hike");
	until = g_get_monotonic_time() + lattice_test_patience(10);
	while (lattice_commands_get_searching(f.cmds) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_nonnull(lattice_minibuffer_get_note(f.mb));
	g_assert_nonnull(strstr(lattice_minibuffer_get_note(f.mb), "Searched the whole chat, back to its start on "));
	g_assert_cmpuint(lattice_minibuffer_get_n_actions(f.mb), ==, 0);
	lattice_minibuffer_cancel(f.mb);
	g_assert_null(lattice_commands_get_search_reach(f.cmds));
	fixture_teardown(&f);
}

/* C-c S: a search owes its results until they arrive, and
 * lattice_commands_get_searching() says so (make gui-smoke waits on it
 * instead of a fixed delay); closing the prompt ends it. */
static void
test_search_waits(void)
{
	Fixture f = { 0 };
	gint64 until;
	gboolean found;
	guint i;

	fixture_setup(&f);
	g_assert_false(lattice_commands_get_searching(f.cmds));
	g_assert_true(lattice_commands_run(f.cmds, "search-all"));
	lattice_minibuffer_insert(f.mb, "hike");
	/* typed: the debounce (then the query) is still to come */
	g_assert_true(lattice_commands_get_searching(f.cmds));
	until = g_get_monotonic_time() + lattice_test_patience(10);
	while (lattice_commands_get_searching(f.cmds) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(lattice_commands_get_searching(f.cmds));
	/* settled means the results for "hike" are the candidates now */
	lattice_minibuffer_refresh(f.mb);
	found = FALSE;
	for (i = 0; i < lattice_minibuffer_get_n_matches(f.mb); i++)
		if (strstr(lattice_candidate_get_label(lattice_minibuffer_get_match(f.mb, i)), "hike") != NULL)
			found = TRUE;
	g_assert_true(found);
	/* typing again owes new results; closing the prompt owes none */
	lattice_minibuffer_insert(f.mb, "s");
	g_assert_true(lattice_commands_get_searching(f.cmds));
	lattice_minibuffer_cancel(f.mb);
	g_assert_false(lattice_commands_get_searching(f.cmds));
	fixture_teardown(&f);
}

static void
test_files_async(void)
{
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autofree gchar *dir = g_dir_make_tmp("lattice-complete-XXXXXX", NULL);
	g_autofree gchar *a = g_build_filename(dir, "alpha.txt", NULL);
	g_autofree gchar *sub = g_build_filename(dir, "sub", NULL);
	g_autofree gchar *typed = g_strconcat(dir, "/", NULL);
	g_autoptr(GPtrArray) list = NULL;
	gpointer state;
	gchar *query = NULL;
	guint i;
	gboolean saw_dir = FALSE;

	g_assert_true(g_file_set_contents(a, "x", 1, NULL));
	g_assert_cmpint(g_mkdir(sub, 0700), ==, 0);
	state = lattice_minibuffer_file_completion_new(mb);
	list = lattice_minibuffer_complete_files_async(typed, &query, state);
	g_assert_cmpuint(list->len, ==, 0);
	g_free(query);
	g_clear_pointer(&list, g_ptr_array_unref);
	settle();
	list = lattice_minibuffer_complete_files_async(typed, &query, state);
	g_assert_cmpstr(query, ==, "");
	g_free(query);
	g_assert_cmpuint(list->len, ==, 2);
	for (i = 0; i < list->len; i++)
		if (g_strcmp0(lattice_candidate_get_label(g_ptr_array_index(list, i)), "sub/") == 0)
			saw_dir = TRUE;
	g_assert_true(saw_dir);
	/* directories first, as the blocking completer has them */
	g_assert_cmpstr(lattice_candidate_get_label(g_ptr_array_index(list, 0)), ==, "sub/");
	lattice_minibuffer_file_completion_free(state);
	g_remove(a);
	g_rmdir(sub);
	g_rmdir(dir);
}

/* A headless LatticeCommands runs only prompt-free commands. */
static void
test_headless(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(LatticeCommands) cmds = NULL;
	g_autoptr(GError) error = NULL;
	static const gchar *const prompting[] = { "switch-room", "find-file", "save", "pin-message", "message-actions",
	                                          "execute-command", "search-room", "ai-ask", "no-such-command", "",
	                                          NULL };
	guint i;

	lattice_app_activate_demo(app);
	cmds = lattice_commands_new_headless(app);
	g_assert_true(lattice_commands_get_headless(cmds));
	g_assert_nonnull(lattice_commands_get_minibuffer(cmds));
	/* the allowlist, by name, with or without an argument */
	g_assert_true(lattice_commands_is_prompt_free("mark-all-read"));
	g_assert_true(lattice_commands_is_prompt_free("  backfill-room 7"));
	g_assert_false(lattice_commands_is_prompt_free("mark-all-read-and-more"));
	g_assert_false(lattice_commands_is_prompt_free(NULL));
	/* every command that prompts is refused, and nothing opens a prompt */
	for (i = 0; prompting[i] != NULL; i++)
	{
		g_assert_false(lattice_commands_is_prompt_free(prompting[i]));
		g_assert_false(lattice_commands_run_headless(cmds, prompting[i], &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		g_assert_nonnull(strstr(error->message, "terminal"));
		g_clear_error(&error);
		g_assert_cmpint(lattice_minibuffer_get_state(lattice_commands_get_minibuffer(cmds)), !=, LATTICE_MINIBUFFER_PROMPT);
	}
	/* a prompt-free one runs, and does not prompt either */
	g_assert_true(lattice_commands_run_headless(cmds, "mark-all-read", &error));
	g_assert_no_error(error);
	g_assert_cmpint(lattice_minibuffer_get_state(lattice_commands_get_minibuffer(cmds)), !=, LATTICE_MINIBUFFER_PROMPT);
	g_assert_true(lattice_commands_run_headless(cmds, "next-theme", &error));
	g_assert_no_error(error);
	/* an ordinary LatticeCommands is not headless */
	{
		g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
		g_autoptr(LatticeKeymap) map = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
		g_autoptr(LatticeCommands) other = lattice_commands_new(app, mb, map);

		g_assert_false(lattice_commands_get_headless(other));
	}
}

/* ::open-query: the query the commands asked the frontend to open */
static void
on_open_query(
	LatticeCommands *cmds,
	const gchar     *query,
	gpointer         user_data
){
	gchar **out = user_data;

	(void)cmds;
	g_free(*out);
	*out = g_strdup(query);
}

/*
 * test_smart_folder_commands:
 *
 * M-x smart-folder-watch picks the folder and asks on, quiet or off;
 * M-x smart-folder opens one (marked seen, ::open-query with its query);
 * M-x smart-folder-delete asks first, and "no" keeps it.
 */
static void
test_smart_folder_commands(void)
{
	Fixture f = { 0 };
	g_autofree gchar *opened = NULL;
	g_autoptr(GError) error = NULL;
	LatticeSmartFolders *folders;
	LatticeSmartFolder *photos;

	fixture_setup(&f);
	g_signal_connect(f.cmds, "open-query", G_CALLBACK(on_open_query), &opened);
	folders = lattice_app_get_smart_folders(f.app);
	g_assert_true(lattice_commands_run(f.cmds, "smart-folder-watch"));
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==,
	                "No smart folders yet: C-c C-f in the query pane, or M-x smart-folder-new");
	photos = lattice_smart_folders_add(folders, "Photos", "attachments | filter kind == \"image\"", &error);
	g_assert_no_error(error);
	g_assert_false(lattice_smart_folder_get_watch(photos));

	/* watched quietly */
	g_assert_true(lattice_commands_run(f.cmds, "smart-folder-watch"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Watch smart folder:");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Watch (now off):");
	type(f.mb, "quiet");
	keys(f.mb, "RET");
	wait_message(f.mb, "Watched quietly: new matches notify without a sound");
	g_assert_true(lattice_smart_folder_get_watch(photos));
	g_assert_true(lattice_smart_folder_get_quiet(photos));

	/* and off again */
	g_assert_true(lattice_commands_run(f.cmds, "smart-folder-watch"));
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Watch (now on):");
	type(f.mb, "off");
	keys(f.mb, "RET");
	wait_message(f.mb, "No longer watched");
	g_assert_false(lattice_smart_folder_get_watch(photos));

	/* opened: its query goes to the query pane */
	g_assert_true(lattice_commands_open_smart_folder(f.cmds, "photos"));
	g_assert_cmpstr(opened, ==, "attachments | filter kind == \"image\"");
	g_assert_false(lattice_commands_open_smart_folder(f.cmds, "nope"));

	/* delete asks; "no" keeps it, "yes" deletes it */
	g_assert_true(lattice_commands_run(f.cmds, "smart-folder-delete"));
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Delete \xe2\x80\x9cPhotos\xe2\x80\x9d?");
	type(f.mb, "no");
	keys(f.mb, "RET");
	g_assert_nonnull(lattice_smart_folders_lookup(folders, "photos"));
	g_assert_true(lattice_commands_run(f.cmds, "smart-folder-delete"));
	keys(f.mb, "RET");
	type(f.mb, "yes");
	keys(f.mb, "RET");
	wait_message(f.mb, "Smart folder deleted");
	g_assert_null(lattice_smart_folders_lookup(folders, "photos"));
	fixture_teardown(&f);
}

/* a candidate's picture: an mxc:// or an absolute path, copied with it;
 * nothing a frontend would fetch from elsewhere */
static void
test_candidate_image(void)
{
	g_autoptr(LatticeCandidate) c = lattice_candidate_new(LATTICE_CANDIDATE_STICKER, "party", "Party", "0");
	g_autoptr(LatticeCandidate) copy = NULL;

	g_assert_null(lattice_candidate_get_image(c));
	lattice_candidate_set_image(c, "mxc://example.org/abc");
	copy = lattice_candidate_copy(c);
	g_assert_cmpstr(lattice_candidate_get_image(copy), ==, "mxc://example.org/abc");
	g_assert_cmpint(lattice_candidate_get_kind(copy), ==, LATTICE_CANDIDATE_STICKER);
	lattice_candidate_set_image(c, "/tmp/party.png");
	g_assert_cmpstr(lattice_candidate_get_image(c), ==, "/tmp/party.png");
	lattice_candidate_set_image(c, "https://example.org/track.png");
	g_assert_null(lattice_candidate_get_image(c));
	lattice_candidate_set_image(c, "party.png");
	g_assert_null(lattice_candidate_get_image(c));
	lattice_candidate_set_image(c, "file:///etc/passwd");
	g_assert_null(lattice_candidate_get_image(c));
	lattice_candidate_set_image(c, NULL);
	g_assert_null(lattice_candidate_get_image(c));
}

static void
on_sticker_out(
	LatticeChatController *controller,
	LatticeEventData      *data,
	const gchar           *local_path,
	gpointer               user_data
){
	(void)controller;
	(void)data;
	(void)local_path;
	(*(guint *)user_data)++;
}

/* Forwarding into a room with an unverified session asks about the session,
 * not about encryption; "yes" forwards once, instead of asking for ever. */
static void
test_forward_unverified(void)
{
	Fixture f = { 0 };
	LatticeChatController *target;
	guint sent = 0;

	fixture_setup(&f);
	lattice_commands_set_room_id(f.cmds, LATTICE_DEMO_ROOM_ID);
	target = lattice_app_get_chat_controller(f.app, "!dm-bob:lattice.demo");
	g_assert_nonnull(lattice_chat_controller_get_unverified(target));
	g_signal_connect(target, "outgoing", G_CALLBACK(on_sticker_out), &sent);
	act_on(&f, "Reviews welcome", "forward");
	type(f.mb, "Bob Martin");
	keys(f.mb, "RET");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_nonnull(strstr(lattice_minibuffer_get_prompt(f.mb), "not verified"));
	type(f.mb, "no");
	keys(f.mb, "RET");
	g_assert_cmpuint(sent, ==, 0);
	g_assert_nonnull(lattice_chat_controller_get_unverified(target));

	act_on(&f, "Reviews welcome", "forward");
	type(f.mb, "Bob Martin");
	keys(f.mb, "RET");
	type(f.mb, "yes");
	keys(f.mb, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(f.mb), ==, "Forwarded");
	g_assert_cmpuint(sent, ==, 1);
	g_signal_handlers_disconnect_by_func(target, on_sticker_out, &sent);
	fixture_teardown(&f);
}

/*
 * test_sticker_picker:
 *
 * M-x sticker-picker on the demo (its pack: lattice, party, ship): the
 * prompt, its candidates with their images, the local packs arriving
 * while it is open, RET sending, C-g not, an argument typed already, no
 * room, nothing matching, and unverified sessions asking first.
 */
static void
test_sticker_picker(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	LatticeStickerStore *store;
	const LatticeCandidate *c;
	guint sent = 0;

	fixture_setup(&f);
	store = lattice_app_get_stickers(f.app);

	/* no room open */
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker"));
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_MESSAGE);

	lattice_commands_set_room_id(f.cmds, LATTICE_DEMO_ROOM_ID);
	controller = lattice_app_get_chat_controller(f.app, LATTICE_DEMO_ROOM_ID);
	g_signal_connect(controller, "outgoing", G_CALLBACK(on_sticker_out), &sent);

	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker"));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(f.mb), ==, "Sticker:");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), ==, 3);
	c = lattice_minibuffer_get_match(f.mb, 0);
	g_assert_cmpint(lattice_candidate_get_kind(c), ==, LATTICE_CANDIDATE_STICKER);
	g_assert_cmpstr(lattice_candidate_get_label(c), ==, "lattice");
	g_assert_cmpstr(lattice_candidate_get_detail(c), ==, "The lattice logo \xc2\xb7 Lattice");
	g_assert_true(g_str_has_prefix(lattice_candidate_get_image(c), "mxc://"));

	/* the local packs load meanwhile: said, then not */
	if (!lattice_sticker_store_is_loaded(store))
	{
		gint64 until = g_get_monotonic_time() + lattice_test_patience(5);

		g_assert_nonnull(lattice_minibuffer_get_note(f.mb));
		while (!lattice_sticker_store_is_loaded(store) && g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
		g_assert_true(lattice_sticker_store_is_loaded(store));
	}
	g_assert_null(lattice_minibuffer_get_note(f.mb));
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), ==, 3);

	/* narrowed by name, by description; nothing sent by C-g */
	type(f.mb, "ship");
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(f.mb), ==, 1);
	keys(f.mb, "C-u");
	type(f.mb, "logo");
	g_assert_cmpstr(lattice_candidate_get_label(lattice_minibuffer_get_match(f.mb, 0)), ==, "lattice");
	keys(f.mb, "C-g");
	g_assert_cmpuint(sent, ==, 0);

	/* only a sticker answers */
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker"));
	type(f.mb, "zzz");
	keys(f.mb, "RET");
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	keys(f.mb, "C-g");
	g_assert_cmpuint(sent, ==, 0);

	/* the second one */
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker"));
	keys(f.mb, "C-n RET");
	g_assert_cmpuint(sent, ==, 1);

	/* a name after the command is typed already */
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker ship"));
	g_assert_cmpstr(lattice_minibuffer_get_input(f.mb), ==, "ship");
	keys(f.mb, "RET");
	g_assert_cmpuint(sent, ==, 2);

	/* unverified sessions: no sends nothing, yes sends it */
	lattice_chat_controller_set_unverified(controller, "@bob:example.org|PHONE", "1 session is not verified");
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker party"));
	keys(f.mb, "RET");
	g_assert_cmpuint(sent, ==, 2);
	g_assert_cmpint(lattice_minibuffer_get_state(f.mb), ==, LATTICE_MINIBUFFER_PROMPT);
	type(f.mb, "no");
	keys(f.mb, "RET");
	g_assert_cmpuint(sent, ==, 2);
	g_assert_nonnull(lattice_chat_controller_get_unverified(controller));
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker party"));
	keys(f.mb, "RET");
	type(f.mb, "yes");
	keys(f.mb, "RET");
	g_assert_cmpuint(sent, ==, 3);

	/* left open as everything goes away */
	g_assert_true(lattice_commands_run(f.cmds, "sticker-picker"));
	lattice_minibuffer_cancel(f.mb);
	g_signal_handlers_disconnect_by_func(controller, on_sticker_out, &sent);
	fixture_teardown(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/minibuffer/prompt", test_prompt);
	g_test_add_func("/minibuffer/editing", test_editing);
	g_test_add_func("/minibuffer/files", test_files);
	g_test_add_func("/minibuffer/files-async", test_files_async);
	g_test_add_func("/minibuffer/echo", test_echo);
	g_test_add_func("/minibuffer/candidate-image", test_candidate_image);
	g_test_add_func("/commands/rooms", test_rooms);
	g_test_add_func("/commands/mute-room", test_mute_room);
	g_test_add_func("/commands/mute-space", test_mute_space);
	g_test_add_func("/commands/sticker-picker", test_sticker_picker);
	g_test_add_func("/commands/find-file-attaches", test_find_file_attaches);
	g_test_add_func("/commands/save", test_save);
	g_test_add_func("/commands/save-video", test_save_video);
	g_test_add_func("/commands/pinned-messages", test_pinned_messages);
	g_test_add_func("/commands/message-actions", test_message_actions);
	g_test_add_func("/commands/forward-unverified", test_forward_unverified);
	g_test_add_func("/commands/search-waits", test_search_waits);
	g_test_add_func("/minibuffer/actions", test_actions);
	g_test_add_func("/commands/search-demo-note", test_search_demo_note);
	g_test_add_func("/commands/headless", test_headless);
	g_test_add_func("/commands/smart-folders", test_smart_folder_commands);
	return g_test_run();
}
