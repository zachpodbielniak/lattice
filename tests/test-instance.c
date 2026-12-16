/* test-instance.c - LatticeInstance: one running window per account store
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * On a private D-Bus (GTestDBus), never the real session bus.  The calls
 * under test block, so the running copy and the later start are on two
 * threads, each with its own connection and main context, as two
 * processes would be.
 *
 * Coverage:
 *   - /instance/name: the store's directory decides the name; links,
 *     trailing slashes and a directory that does not exist yet do not
 *     change it; the path is not in it
 *   - /instance/second-start: a second start shows the first window and
 *     does not get the store; checking claims and shows nothing; another store is
 *     independent; once the first copy ends the store is free
 *   - /instance/race: of many starts at once exactly one goes on
 *   - /instance/silent, /instance/leaving, /instance/stranger: a copy
 *     that hangs, one that quits while it is asked, something that is no
 *     lattice on the name
 *   - /instance/no-bus: lattice starts as usual
 *   - /instance/lock: the store's flock: one holder per directory, the
 *     directory 0700 and the file 0600, refused at once or after a wait,
 *     taken once a quitting copy lets go; /instance/lock-link: a planted
 *     link is not followed; /instance/default-store: only the password
 *     database's ~/.local/share/lattice takes the application id
 */

#include <lattice.h>
#include <glib/gstdio.h>

#include <pwd.h>
#include <string.h>
#include <unistd.h>

#define OBJECT_PATH "/org/lattice/Client/Copy"
#define OBJECT_IFACE "org.lattice.Client.Copy"

static GTestDBus *test_bus;

static gboolean
have_bus(void)
{
	if (test_bus == NULL)
	{
		g_test_skip("no dbus-daemon for a private test bus");
		return FALSE;
	}
	return TRUE;
}

static GDBusConnection *
connect_test_bus(void)
{
	GDBusConnection *conn;
	g_autoptr(GError) error = NULL;

	conn = g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test_bus),
		G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL,
		&error);
	g_assert_no_error(error);
	return conn;
}

/* ── a running copy, on its own thread ───────────────────────────────── */

typedef enum
{
	COPY_LATTICE,   /* claims the store as lattice does */
	COPY_SILENT,    /* has the name and never answers */
	COPY_LEAVING,   /* leaves the bus when it is asked */
	COPY_STRANGER   /* has the name and no such object */
} CopyKind;

typedef struct
{
	CopyKind               kind;
	gchar                 *dir;
	GThread               *thread;
	GMainContext          *context;
	GMainLoop             *loop;
	GMutex                 lock;
	GCond                  cond;
	gboolean               ready;
	LatticeInstanceResult  result;
	guint                  shows;
	gchar                 *token;
} Copy;

static void
on_show(
	LatticeInstance *instance,
	const gchar     *token,
	gpointer         user_data
){
	Copy *copy = user_data;

	g_mutex_lock(&copy->lock);
	copy->shows++;
	g_free(copy->token);
	copy->token = g_strdup(token);
	g_mutex_unlock(&copy->lock);
}

static void
odd_method(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *path,
	const gchar           *iface,
	const gchar           *method,
	GVariant              *params,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	Copy *copy = user_data;

	if (copy->kind == COPY_LEAVING)
	{
		g_object_unref(invocation);
		g_dbus_connection_close(conn, NULL, NULL, NULL);
		return;
	}
	/* COPY_SILENT: no answer, ever */
	g_object_unref(invocation);
}

static const GDBusInterfaceVTable odd_vtable = { odd_method, NULL, NULL, { 0 } };

static gpointer
copy_thread(
	gpointer data
){
	Copy *copy = data;
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(LatticeInstance) instance = NULL;
	guint object_id = 0;

	g_main_context_push_thread_default(copy->context);
	conn = connect_test_bus();
	instance = lattice_instance_new(copy->dir);
	if (copy->kind == COPY_LATTICE)
	{
		g_signal_connect(instance, "show", G_CALLBACK(on_show), copy);
		copy->result = lattice_instance_claim(instance, conn, "second-token");
	}
	else
	{
		g_autoptr(GVariant) reply = NULL;

		if (copy->kind != COPY_STRANGER)
		{
			g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(
				"<node><interface name='" OBJECT_IFACE "'><method name='Show'><arg type='s' direction='in'/></method>"
				"<method name='Ping'/></interface></node>", NULL);

			object_id = g_dbus_connection_register_object(conn, OBJECT_PATH, info->interfaces[0], &odd_vtable, copy,
			                                              NULL, NULL);
			g_assert_cmpuint(object_id, !=, 0);
		}
		reply = g_dbus_connection_call_sync(conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		                                    "org.freedesktop.DBus", "RequestName",
		                                    g_variant_new("(su)", lattice_instance_get_bus_name(instance), 4u), NULL,
		                                    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
		g_assert_nonnull(reply);
	}
	g_mutex_lock(&copy->lock);
	copy->ready = TRUE;
	g_cond_signal(&copy->cond);
	g_mutex_unlock(&copy->lock);
	g_main_loop_run(copy->loop);
	if (object_id != 0)
		g_dbus_connection_unregister_object(conn, object_id);
	g_clear_object(&instance);
	if (!g_dbus_connection_is_closed(conn))
	{
		g_dbus_connection_flush_sync(conn, NULL, NULL);
		g_dbus_connection_close_sync(conn, NULL, NULL);
	}
	while (g_main_context_iteration(copy->context, FALSE))
		;
	g_main_context_pop_thread_default(copy->context);
	return NULL;
}

static Copy *
copy_new(
	CopyKind     kind,
	const gchar *dir
){
	Copy *copy = g_new0(Copy, 1);

	copy->kind = kind;
	copy->dir = g_strdup(dir);
	copy->context = g_main_context_new();
	copy->loop = g_main_loop_new(copy->context, FALSE);
	g_mutex_init(&copy->lock);
	g_cond_init(&copy->cond);
	copy->thread = g_thread_new("copy", copy_thread, copy);
	return copy;
}

static void
copy_wait_ready(
	Copy *copy
){
	g_mutex_lock(&copy->lock);
	while (!copy->ready)
		g_cond_wait(&copy->cond, &copy->lock);
	g_mutex_unlock(&copy->lock);
}

static gboolean
quit_loop(
	gpointer data
){
	g_main_loop_quit(data);
	return G_SOURCE_REMOVE;
}

static void
copy_free(
	Copy *copy
){
	copy_wait_ready(copy);
	/* on its context: a quit before the loop runs would be lost */
	g_main_context_invoke(copy->context, quit_loop, copy->loop);
	g_thread_join(copy->thread);
	g_main_loop_unref(copy->loop);
	g_main_context_unref(copy->context);
	g_mutex_clear(&copy->lock);
	g_cond_clear(&copy->cond);
	g_free(copy->dir);
	g_free(copy->token);
	g_free(copy);
}

static gchar *
fresh_dir(void)
{
	gchar *dir;

	g_assert_cmpint(g_mkdir_with_parents(g_get_user_data_dir(), 0700), ==, 0);
	dir = g_build_filename(g_get_user_data_dir(), "store-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(dir, 0700));
	return dir;
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void
assert_same_name(
	const gchar *a,
	const gchar *b,
	gboolean     same
){
	g_autoptr(LatticeInstance) one = lattice_instance_new(a);
	g_autoptr(LatticeInstance) two = lattice_instance_new(b);

	g_assert_true(g_dbus_is_name(lattice_instance_get_bus_name(one)));
	if (same)
		g_assert_cmpstr(lattice_instance_get_bus_name(one), ==, lattice_instance_get_bus_name(two));
	else
		g_assert_cmpstr(lattice_instance_get_bus_name(one), !=, lattice_instance_get_bus_name(two));
}

static void
test_name(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autofree gchar *other = fresh_dir();
	g_autofree gchar *slash = g_strconcat(dir, "/", NULL);
	g_autofree gchar *dots = g_strconcat(dir, "/x/../.", NULL);
	g_autofree gchar *link = g_strconcat(dir, "-link", NULL);
	g_autofree gchar *later = g_build_filename(dir, "not", "yet", NULL);
	g_autofree gchar *later_link = g_build_filename(link, "not", "yet", NULL);
	g_autoptr(LatticeInstance) instance = NULL;
	g_autofree gchar *base = g_path_get_basename(dir);

	assert_same_name(dir, dir, TRUE);
	assert_same_name(dir, other, FALSE);
	assert_same_name(dir, slash, TRUE);
	assert_same_name(dir, dots, TRUE);
	if (symlink(dir, link) == 0)
	{
		assert_same_name(dir, link, TRUE);
		/* a first start makes the directory after it claimed it */
		assert_same_name(later, later_link, TRUE);
	}
	instance = lattice_instance_new(later);
	g_assert_null(strstr(lattice_instance_get_bus_name(instance), base));
	g_assert_null(strstr(lattice_instance_get_bus_name(instance), "yet"));
	g_assert_cmpint(g_mkdir_with_parents(later, 0700), ==, 0);
	{
		g_autoptr(LatticeInstance) after = lattice_instance_new(later);

		g_assert_cmpstr(lattice_instance_get_bus_name(instance), ==, lattice_instance_get_bus_name(after));
	}
}

static void
test_second_start(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autofree gchar *other = fresh_dir();
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(LatticeInstance) second = NULL;
	g_autoptr(LatticeInstance) elsewhere = NULL;
	g_autofree gchar *huge = g_strnfill(5000, 'x');
	Copy *first;

	if (!have_bus())
		return;
	first = copy_new(COPY_LATTICE, dir);
	copy_wait_ready(first);
	g_assert_cmpint(first->result, ==, LATTICE_INSTANCE_ALONE);

	conn = connect_test_bus();
	second = lattice_instance_new(dir);
	g_assert_cmpint(lattice_instance_claim(second, conn, "a-token"), ==, LATTICE_INSTANCE_SHOWN);
	g_mutex_lock(&first->lock);
	g_assert_cmpuint(first->shows, ==, 1);
	g_assert_cmpstr(first->token, ==, "a-token");
	g_mutex_unlock(&first->lock);
	/* a token no launcher makes is not passed on */
	g_assert_cmpint(lattice_instance_claim(second, conn, huge), ==, LATTICE_INSTANCE_SHOWN);
	g_assert_cmpint(lattice_instance_check(second, conn), ==, LATTICE_INSTANCE_RUNNING);
	g_mutex_lock(&first->lock);
	/* and checking shows nothing */
	g_assert_cmpuint(first->shows, ==, 2);
	g_assert_null(first->token);
	g_mutex_unlock(&first->lock);
	g_assert_nonnull(lattice_instance_result_describe(LATTICE_INSTANCE_SHOWN));
	g_assert_nonnull(lattice_instance_result_describe(LATTICE_INSTANCE_RUNNING));
	g_assert_nonnull(lattice_instance_result_describe(LATTICE_INSTANCE_SILENT));
	g_assert_null(lattice_instance_result_describe(LATTICE_INSTANCE_ALONE));

	/* another profile has nothing to do with it */
	elsewhere = lattice_instance_new(other);
	g_assert_cmpint(lattice_instance_check(elsewhere, conn), ==, LATTICE_INSTANCE_ALONE);
	g_assert_cmpint(lattice_instance_claim(elsewhere, conn, NULL), ==, LATTICE_INSTANCE_ALONE);
	g_assert_cmpint(lattice_instance_claim(elsewhere, conn, NULL), ==, LATTICE_INSTANCE_ALONE);

	/* the first copy ends: the store is free, and checking does not take it */
	copy_free(first);
	g_assert_cmpint(lattice_instance_check(second, conn), ==, LATTICE_INSTANCE_ALONE);
	first = copy_new(COPY_LATTICE, dir);
	copy_wait_ready(first);
	g_assert_cmpint(first->result, ==, LATTICE_INSTANCE_ALONE);
	copy_free(first);
	g_assert_cmpint(lattice_instance_claim(second, conn, NULL), ==, LATTICE_INSTANCE_ALONE);
	/* given back, it can be claimed again */
	lattice_instance_release(second);
	lattice_instance_release(second);
	first = copy_new(COPY_LATTICE, dir);
	copy_wait_ready(first);
	g_assert_cmpint(first->result, ==, LATTICE_INSTANCE_ALONE);
	copy_free(first);
	g_dbus_connection_close_sync(conn, NULL, NULL);
}

static void
test_race(void)
{
	g_autofree gchar *dir = fresh_dir();
	Copy *copies[6];
	guint winners = 0;
	guint i;

	if (!have_bus())
		return;
	for (i = 0; i < G_N_ELEMENTS(copies); i++)
		copies[i] = copy_new(COPY_LATTICE, dir);
	for (i = 0; i < G_N_ELEMENTS(copies); i++)
	{
		copy_wait_ready(copies[i]);
		if (copies[i]->result == LATTICE_INSTANCE_ALONE)
			winners++;
		else
			g_assert_cmpint(copies[i]->result, ==, LATTICE_INSTANCE_SHOWN);
	}
	g_assert_cmpuint(winners, ==, 1);
	for (i = 0; i < G_N_ELEMENTS(copies); i++)
		copy_free(copies[i]);
}

static void
test_silent(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(LatticeInstance) second = NULL;
	Copy *first;

	if (!have_bus())
		return;
	first = copy_new(COPY_SILENT, dir);
	copy_wait_ready(first);
	conn = connect_test_bus();
	second = lattice_instance_new(dir);
	lattice_instance_set_timeout(second, 200);
	/* it may still be writing to the store: never a second copy */
	g_assert_cmpint(lattice_instance_claim(second, conn, NULL), ==, LATTICE_INSTANCE_SILENT);
	g_assert_cmpint(lattice_instance_check(second, conn), ==, LATTICE_INSTANCE_SILENT);
	copy_free(first);
	g_dbus_connection_close_sync(conn, NULL, NULL);
}

static void
test_leaving(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(LatticeInstance) second = NULL;
	Copy *first;

	if (!have_bus())
		return;
	first = copy_new(COPY_LEAVING, dir);
	copy_wait_ready(first);
	conn = connect_test_bus();
	second = lattice_instance_new(dir);
	g_assert_cmpint(lattice_instance_claim(second, conn, NULL), ==, LATTICE_INSTANCE_ALONE);
	/* and it holds the store now */
	copy_free(first);
	first = copy_new(COPY_LATTICE, dir);
	/* this thread's loop answers it */
	while (!g_atomic_int_get(&first->ready))
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	copy_wait_ready(first);
	g_assert_cmpint(first->result, ==, LATTICE_INSTANCE_SHOWN);
	copy_free(first);
	g_dbus_connection_close_sync(conn, NULL, NULL);
}

static void
test_stranger(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autoptr(GDBusConnection) conn = NULL;
	g_autoptr(LatticeInstance) second = NULL;
	Copy *first;

	if (!have_bus())
		return;
	first = copy_new(COPY_STRANGER, dir);
	copy_wait_ready(first);
	conn = connect_test_bus();
	second = lattice_instance_new(dir);
	/* a name somebody squats on does not keep lattice from starting */
	g_test_expect_message("Lattice", G_LOG_LEVEL_WARNING, "Another program holds*");
	g_assert_cmpint(lattice_instance_claim(second, conn, NULL), ==, LATTICE_INSTANCE_ALONE);
	g_test_assert_expected_messages();
	copy_free(first);
	g_dbus_connection_close_sync(conn, NULL, NULL);
}

/* A lock taken by the other copy, given back after @ms on its own thread. */
typedef struct
{
	LatticeInstance *holder;
	guint            ms;
} LetGo;

static gpointer
let_go(
	gpointer data
){
	LetGo *go = data;

	g_usleep((gulong)go->ms * 1000);
	g_clear_object(&go->holder);
	return NULL;
}

/* The store's lock: one holder per directory, with or without a bus. */
static void
test_lock(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autofree gchar *other = fresh_dir();
	g_autofree gchar *later = g_build_filename(dir, "not", "yet", NULL);
	g_autofree gchar *file = g_build_filename(later, "lattice.lock", NULL);
	g_autoptr(LatticeInstance) first = lattice_instance_new(later);
	g_autoptr(LatticeInstance) second = lattice_instance_new(later);
	g_autoptr(LatticeInstance) elsewhere = lattice_instance_new(other);
	g_autoptr(GError) error = NULL;
	GStatBuf st;
	gint64 start;
	LetGo go;
	GThread *thread;

	/* a first start makes the directory 0700 and the file 0600 */
	g_assert_false(lattice_instance_is_locked(first));
	g_assert_true(lattice_instance_lock(first, 0, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_instance_is_locked(first));
	g_assert_true(lattice_instance_lock(first, 0, &error));
	g_assert_cmpint(g_stat(later, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_assert_cmpint(g_stat(file, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	/* a second copy (a terminal, a web server, a window) is refused, also
	 * after waiting a little, and the message names no secret */
	g_assert_false(lattice_instance_lock(second, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_clear_error(&error);
	start = g_get_monotonic_time();
	g_assert_false(lattice_instance_lock(second, 200, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT);
	g_assert_cmpint(g_get_monotonic_time() - start, >=, 150 * 1000);
	g_clear_error(&error);
	g_assert_false(lattice_instance_is_locked(second));

	/* another store is independent */
	g_assert_true(lattice_instance_lock(elsewhere, 0, &error));
	g_assert_no_error(error);

	/* a copy that is quitting lets go while the next one waits */
	go.holder = g_steal_pointer(&first);
	go.ms = 100;
	thread = g_thread_new("let-go", let_go, &go);
	g_assert_true(lattice_instance_lock(second, 5000, &error));
	g_assert_no_error(error);
	g_thread_join(thread);
}

/* The lock file is never followed through a link (a planted one fails). */
static void
test_lock_link(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autofree gchar *target = g_build_filename(dir, "elsewhere", NULL);
	g_autofree gchar *file = g_build_filename(dir, "lattice.lock", NULL);
	g_autoptr(LatticeInstance) instance = lattice_instance_new(dir);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(symlink(target, file), ==, 0);
	g_assert_false(lattice_instance_lock(instance, 0, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_assert_false(g_file_test(target, G_FILE_TEST_EXISTS));
	g_assert_false(lattice_instance_is_locked(instance));
}

/* Only ~/.local/share/lattice of the password database's home is the
 * default store, whatever $HOME says (the tests run with a private one). */
static void
test_default_store(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autoptr(LatticeInstance) profile = lattice_instance_new(dir);
	struct passwd *pw = getpwuid(getuid());

	g_assert_false(lattice_instance_is_default_store(profile));
	if (pw != NULL && pw->pw_dir != NULL && pw->pw_dir[0] == '/')
	{
		g_autofree gchar *home = g_build_filename(pw->pw_dir, ".local", "share", "lattice", NULL);
		g_autoptr(LatticeInstance) main_store = lattice_instance_new(home);

		g_assert_true(lattice_instance_is_default_store(main_store));
	}
}

static void
test_no_bus(void)
{
	g_autofree gchar *dir = fresh_dir();
	g_autoptr(LatticeInstance) instance = lattice_instance_new(dir);

	g_assert_cmpint(lattice_instance_claim(instance, NULL, NULL), ==, LATTICE_INSTANCE_ALONE);
	g_assert_cmpint(lattice_instance_check(instance, NULL), ==, LATTICE_INSTANCE_ALONE);
	lattice_instance_release(instance);
}

int
main(
	int    argc,
	char **argv
){
	g_autofree gchar *daemon = NULL;
	gint status;

	/* with a bus GIO would load GVfs, which asks it for a daemon */
	g_setenv("GIO_USE_VFS", "local", TRUE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/instance/name", test_name);
	g_test_add_func("/instance/no-bus", test_no_bus);
	g_test_add_func("/instance/second-start", test_second_start);
	g_test_add_func("/instance/race", test_race);
	g_test_add_func("/instance/silent", test_silent);
	g_test_add_func("/instance/leaving", test_leaving);
	g_test_add_func("/instance/stranger", test_stranger);
	g_test_add_func("/instance/lock", test_lock);
	g_test_add_func("/instance/lock-link", test_lock_link);
	g_test_add_func("/instance/default-store", test_default_store);
	/* a private bus of our own; never the session's */
	daemon = g_find_program_in_path("dbus-daemon");
	if (daemon != NULL)
	{
		test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
		g_test_dbus_up(test_bus);
	}
	status = g_test_run();
	if (test_bus != NULL)
	{
		g_test_dbus_down(test_bus);
		g_object_unref(test_bus);
	}
	return status;
}
