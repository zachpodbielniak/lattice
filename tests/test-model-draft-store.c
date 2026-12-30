/* test-model-draft-store.c - per-room drafts on disk
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs in the private HOME `make tests` provides; every file is under
 * g_get_tmp_dir().
 */

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static gchar *
fresh_path(
	const gchar *name
){
	g_autofree gchar *dir = g_build_filename(g_get_tmp_dir(), "drafts", name, NULL);

	return g_build_filename(dir, "state", "lattice", "drafts.yaml", NULL);
}

static void
test_default_path(void)
{
	g_autofree gchar *path = lattice_draft_store_get_default_path();
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(NULL);

	g_assert_true(g_str_has_suffix(path, G_DIR_SEPARATOR_S "lattice" G_DIR_SEPARATOR_S "drafts.yaml"));
	g_assert_true(g_str_has_prefix(path, g_get_user_state_dir()));
	g_assert_cmpstr(lattice_draft_store_get_path(store), ==, path);
}

static void
test_round_trip(void)
{
	g_autofree gchar *path = fresh_path("round-trip");
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autoptr(LatticeDraftStore) a = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) b = lattice_draft_store_new(path);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) rooms = NULL;
	const gchar *nasty = "line one\nline two\ttabbed \"quoted\" 'single' \\back\\slash\r\n"
	                     "\x01\x1b[31m ctl \x7f del \xc2\x85 nel \xe2\x80\xa8 ls \xe2\x80\xa9 ps "
	                     "\xef\xbb\xbf bom # not a comment: { [ & * ! | > %  \xf0\x9f\x91\x8d \xc3\xa9";
	GStatBuf st;

	/* a missing file is an empty store */
	g_assert_true(lattice_draft_store_load(a, &error));
	g_assert_no_error(error);
	g_assert_null(lattice_draft_store_get(a, NULL, "!r:x"));

	g_assert_true(lattice_draft_store_set(a, NULL, "!room:example.org", nasty, &error));
	g_assert_true(lattice_draft_store_set(a, NULL, "!other:example.org", "short", &error));
	g_assert_true(lattice_draft_store_set(a, NULL, "!'quote\":x", "q", &error));
	g_assert_true(lattice_draft_store_get_dirty(a));
	g_assert_true(lattice_draft_store_save(a, &error));
	g_assert_no_error(error);
	g_assert_false(lattice_draft_store_get_dirty(a));

	/* drafts are message content: 0600 file in a 0700 directory */
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);

	g_assert_true(lattice_draft_store_load(b, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_draft_store_get(b, NULL, "!room:example.org"), ==, nasty);
	g_assert_cmpstr(lattice_draft_store_get(b, NULL, "!other:example.org"), ==, "short");
	g_assert_cmpstr(lattice_draft_store_get(b, NULL, "!'quote\":x"), ==, "q");
	rooms = lattice_draft_store_list_rooms(b);
	g_assert_cmpuint(g_strv_length(rooms), ==, 3);
	g_assert_cmpstr(rooms[0], ==, "!'quote\":x");

	/* an empty draft removes the room */
	g_assert_true(lattice_draft_store_set(b, NULL, "!other:example.org", "", &error));
	g_assert_true(lattice_draft_store_set(b, NULL, "!room:example.org", NULL, &error));
	g_assert_true(lattice_draft_store_save(b, &error));
	g_assert_true(lattice_draft_store_load(a, &error));
	g_assert_null(lattice_draft_store_get(a, NULL, "!other:example.org"));
	g_assert_cmpstr(lattice_draft_store_get(a, NULL, "!'quote\":x"), ==, "q");

	/* saving the same drafts twice writes the same bytes */
	{
		g_autofree gchar *first = NULL;
		g_autofree gchar *second = NULL;

		g_assert_true(lattice_draft_store_save(a, &error));
		g_assert_true(g_file_get_contents(path, &first, NULL, NULL));
		g_assert_true(lattice_draft_store_save(a, &error));
		g_assert_true(g_file_get_contents(path, &second, NULL, NULL));
		g_assert_cmpstr(first, ==, second);
	}
}

static void
test_caps_and_refusals(void)
{
	g_autofree gchar *path = fresh_path("caps");
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(path);
	GError *error;
	gchar *big;
	guint i;

	error = NULL;
	big = g_malloc(LATTICE_DRAFT_MAX_BYTES + 2);
	memset(big, 'x', LATTICE_DRAFT_MAX_BYTES + 1);
	big[LATTICE_DRAFT_MAX_BYTES + 1] = '\0';
	g_assert_true(lattice_draft_store_set(store, NULL, "!r:x", "kept", &error));
	g_assert_false(lattice_draft_store_set(store, NULL, "!r:x", big, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpstr(lattice_draft_store_get(store, NULL, "!r:x"), ==, "kept");
	big[LATTICE_DRAFT_MAX_BYTES] = '\0';
	g_assert_true(lattice_draft_store_set(store, NULL, "!r:x", big, &error));
	g_free(big);

	g_assert_false(lattice_draft_store_set(store, NULL, "!r:x", "bad \xff utf8", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_draft_store_set(store, NULL, NULL, "x", &error));
	g_clear_error(&error);
	g_assert_false(lattice_draft_store_set(store, NULL, "", "x", &error));
	g_clear_error(&error);
	g_assert_false(lattice_draft_store_set(store, NULL, "!r\n:x", "x", &error));
	g_clear_error(&error);

	/* the room cap drops the least recently changed */
	for (i = 0; i < LATTICE_DRAFT_MAX_ROOMS + 10; i++)
	{
		g_autofree gchar *room = g_strdup_printf("!room%04u:x", i);

		g_assert_true(lattice_draft_store_set(store, NULL, room, "d", NULL));
	}
	{
		g_auto(GStrv) rooms = lattice_draft_store_list_rooms(store);

		g_assert_cmpuint(g_strv_length(rooms), ==, LATTICE_DRAFT_MAX_ROOMS);
	}
	g_assert_nonnull(lattice_draft_store_get(store, NULL, "!room0509:x"));
}

/* Two accounts in one room: each its own; one from before there were
 * accounts is whoever's changes it first. */
static void
test_accounts(void)
{
	g_autofree gchar *path = fresh_path("accounts");
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) again = lattice_draft_store_new(path);
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_draft_store_set(store, NULL, "!old:x", "from 0.61", &error));
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!r:x", "mine", &error));
	g_assert_true(lattice_draft_store_set(store, "@work:x", "!r:x", "the work one", &error));
	g_assert_true(lattice_draft_store_save(store, &error));
	g_assert_no_error(error);

	g_assert_true(lattice_draft_store_load(again, &error));
	g_assert_cmpstr(lattice_draft_store_get(again, "@me:x", "!r:x"), ==, "mine");
	g_assert_cmpstr(lattice_draft_store_get(again, "@work:x", "!r:x"), ==, "the work one");
	g_assert_null(lattice_draft_store_get(again, "@third:x", "!r:x"));
	g_assert_null(lattice_draft_store_get(again, NULL, "!r:x"));
	/* sent by one: the other's stays */
	g_assert_true(lattice_draft_store_set(again, "@me:x", "!r:x", NULL, &error));
	g_assert_null(lattice_draft_store_get(again, "@me:x", "!r:x"));
	g_assert_cmpstr(lattice_draft_store_get(again, "@work:x", "!r:x"), ==, "the work one");

	/* the old one, the same text kept again: it has an account now */
	g_assert_cmpstr(lattice_draft_store_get(again, "@me:x", "!old:x"), ==, "from 0.61");
	g_assert_cmpstr(lattice_draft_store_get(again, "@work:x", "!old:x"), ==, "from 0.61");
	g_assert_true(lattice_draft_store_set(again, "@work:x", "!old:x", "from 0.61", &error));
	g_assert_cmpstr(lattice_draft_store_get(again, "@work:x", "!old:x"), ==, "from 0.61");
	g_assert_null(lattice_draft_store_get(again, "@me:x", "!old:x"));
	g_assert_true(lattice_draft_store_save(again, &error));
	g_assert_true(lattice_draft_store_load(store, &error));
	g_assert_no_error(error);
	g_assert_null(lattice_draft_store_get(store, "@me:x", "!old:x"));
	g_assert_null(lattice_draft_store_get(store, "@me:x", "!r:x"));
	g_assert_cmpstr(lattice_draft_store_get(store, "@work:x", "!old:x"), ==, "from 0.61");

	/* an id that would read as another key */
	g_assert_false(lattice_draft_store_set(store, "@a:x !r:x", "!r:x", "t", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_draft_store_set(store, "", "!r:x", "t", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* More than an event holds comes back after a restart, whatever is in it,
 * and all of them together never make a file that is not read again. */
static void
test_long_texts(void)
{
	g_autofree gchar *path = fresh_path("long");
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(path);
	g_autoptr(LatticeDraftStore) again = lattice_draft_store_new(path);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = g_strnfill(LATTICE_DRAFT_MAX_BYTES, 'x');
	/* each a six-byte escape in the file */
	g_autofree gchar *escapes = g_strnfill(1024 * 1024, '\001');
	g_auto(GStrv) kept = NULL;
	guint i;

	/* the longest there may be, and one that is six times as long on disk */
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!longest:x", text, &error));
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!escapes:x", escapes, &error));
	g_assert_true(lattice_draft_store_save(store, &error));
	g_assert_true(lattice_draft_store_load(again, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_draft_store_get(again, "@me:x", "!longest:x"), ==, text);
	g_assert_cmpstr(lattice_draft_store_get(again, "@me:x", "!escapes:x"), ==, escapes);
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!longest:x", NULL, &error));
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!escapes:x", NULL, &error));

	/* all together have a limit too: the last ones stay */
	for (i = 0; i < 6; i++)
	{
		g_autofree gchar *room = g_strdup_printf("!long%02u:x", i);

		text[0] = (gchar)('a' + i);
		g_assert_true(lattice_draft_store_set(store, "@me:x", room, text, &error));
		g_assert_no_error(error);
	}
	kept = lattice_draft_store_list_rooms(store);
	g_assert_cmpuint(g_strv_length(kept), ==, LATTICE_DRAFT_MAX_TOTAL / LATTICE_DRAFT_MAX_BYTES);
	g_assert_cmpstr(lattice_draft_store_get(store, "@me:x", "!long05:x"), ==, text);
}

/* A lower limit is for what is written, not for what is there already. */
static void
test_max_bytes(void)
{
	g_autofree gchar *path = fresh_path("max-bytes");
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(path);
	g_autoptr(GError) error = NULL;
	guint most = 0;

	g_object_get(store, "max-bytes", &most, NULL);
	g_assert_cmpuint(most, ==, LATTICE_DRAFT_MAX_BYTES);
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!r:x", "longer than four", &error));
	g_assert_true(lattice_draft_store_save(store, &error));
	g_object_set(store, "max-bytes", 4u, NULL);
	g_assert_true(lattice_draft_store_load(store, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_draft_store_get(store, "@me:x", "!r:x"), ==, "longer than four");
	g_assert_true(lattice_draft_store_set(store, "@me:x", "!r:x", "four", &error));
	g_assert_false(lattice_draft_store_set(store, "@me:x", "!r:x", "fives", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_cmpstr(lattice_draft_store_get(store, "@me:x", "!r:x"), ==, "four");
}

static void
write_file(
	const gchar *path,
	const gchar *contents,
	gssize       len
){
	g_autofree gchar *dir = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, contents, len, NULL));
}

static void
test_damaged_files(void)
{
	g_autofree gchar *path = fresh_path("damaged");
	g_autoptr(LatticeDraftStore) store = lattice_draft_store_new(path);
	GError *error;

	error = NULL;
	/* not YAML */
	write_file(path, "drafts: [unclosed\n  - : :\n\t{", -1);
	g_assert_false(lattice_draft_store_load(store, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* NUL bytes, binary */
	write_file(path, "drafts:\0\xff\xfe", 10);
	g_assert_false(lattice_draft_store_load(store, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* wrong shapes are skipped, good entries kept */
	write_file(path,
	           "drafts:\n"
	           "  \"!good:x\":\n    text: \"fine\"\n    updated: 5\n"
	           "  \"!list:x\":\n    text: [1, 2]\n"
	           "  \"!scalar:x\": \"not a mapping\"\n"
	           "  \"!empty:x\":\n    text: \"\"\n"
	           "  \"!num:x\":\n    text: 12\n    updated: nonsense\n", -1);
	g_assert_true(lattice_draft_store_load(store, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_draft_store_get(store, NULL, "!good:x"), ==, "fine");
	g_assert_null(lattice_draft_store_get(store, NULL, "!list:x"));
	g_assert_null(lattice_draft_store_get(store, NULL, "!scalar:x"));
	g_assert_null(lattice_draft_store_get(store, NULL, "!empty:x"));
	g_assert_cmpstr(lattice_draft_store_get(store, NULL, "!num:x"), ==, "12");

	/* a top level that is not a mapping, an empty file */
	write_file(path, "- just\n- a list\n", -1);
	g_assert_true(lattice_draft_store_load(store, &error));
	g_assert_null(lattice_draft_store_get(store, NULL, "!good:x"));
	write_file(path, "", 0);
	g_assert_true(lattice_draft_store_load(store, &error));

	/* too large */
	{
		/* sparse: nothing of it is on the disk, and it is not read */
		g_assert_cmpint(truncate(path, (off_t)LATTICE_DRAFT_MAX_FILE + 1), ==, 0);
		g_assert_false(lattice_draft_store_load(store, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
	}

	/* unwritable: the directory is a file */
	{
		g_autofree gchar *blocker = g_build_filename(g_get_tmp_dir(), "drafts-blocker", NULL);
		g_autofree gchar *bad = g_build_filename(blocker, "drafts.yaml", NULL);
		g_autoptr(LatticeDraftStore) s2 = NULL;

		g_assert_true(g_file_set_contents(blocker, "x", 1, NULL));
		s2 = lattice_draft_store_new(bad);
		g_assert_true(lattice_draft_store_set(s2, NULL, "!r:x", "t", NULL));
		g_assert_false(lattice_draft_store_save(s2, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
		g_clear_error(&error);
	}
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/drafts/default-path", test_default_path);
	g_test_add_func("/drafts/accounts", test_accounts);
	g_test_add_func("/drafts/long-texts", test_long_texts);
	g_test_add_func("/drafts/max-bytes", test_max_bytes);
	g_test_add_func("/drafts/round-trip", test_round_trip);
	g_test_add_func("/drafts/caps", test_caps_and_refusals);
	g_test_add_func("/drafts/damaged", test_damaged_files);
	return g_test_run();
}
