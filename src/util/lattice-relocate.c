/* lattice-relocate.c - lattice from a folder that moves (the AppImage)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An AppImage is mounted at another path every time it starts, with its
 * own GLib modules, GStreamer plugins, icons and image loaders in it.  The
 * libraries learn where those are from environment variables, and every
 * program lattice starts would inherit them: a browser or a video player
 * of the system would then load our plugins into its own libraries.  So
 * lattice sets them itself, has GLib read what it reads only once, and
 * puts the old values back before anything else runs.
 *
 * What cannot be put back that early (GTK and GStreamer start later, and
 * the image decoder looks for bwrap on PATH each time) stays set; lattice_relocate_get_child_environ() is the environment without it.
 *
 * All of it is for `make RELOCATABLE=1` only.  In every other build these
 * functions do nothing and lattice is where it was installed.
 */

#include "util/lattice-relocate.h"

#include <stdlib.h>

#ifdef LATTICE_HAVE_SPELL
#include <enchant.h>
#endif

/* The variables that stay set, with what they were before (NULL: unset). */
typedef struct
{
	const gchar *name;
	gchar       *before;
} Kept;

static Kept kept[] = {
	{ "PATH", NULL },
	{ "GTK_PATH", NULL },
	{ "GST_PLUGIN_SYSTEM_PATH_1_0", NULL },
	{ "GST_PLUGIN_PATH_1_0", NULL },
	{ "GST_PLUGIN_SCANNER_1_0", NULL },
	{ "GST_REGISTRY_1_0", NULL }
};

/* The folder that stands in for /usr; NULL when lattice is installed. */
static gchar *root = NULL;

#ifdef LATTICE_RELOCATABLE

/*
 * find_root:
 *
 * The folder above the one with the program: <root>/bin/lattice.  It has
 * to look like ours, so that a RELOCATABLE=1 build started from its build
 * folder behaves as an installed one.
 */
static gchar *
find_root(void)
{
	g_autofree gchar *program = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *dir = program != NULL ? g_path_get_dirname(program) : NULL;
	g_autofree gchar *up = dir != NULL ? g_path_get_dirname(dir) : NULL;
	g_autofree gchar *share = up != NULL ? g_build_filename(up, "share", "lattice", NULL) : NULL;

	if (share == NULL || !g_file_test(share, G_FILE_TEST_IS_DIR))
		return NULL;
	return g_steal_pointer(&up);
}

static void
restore(
	const gchar *name,
	const gchar *value
){
	if (value != NULL)
		g_setenv(name, value, TRUE);
	else
		g_unsetenv(name);
}

/*
 * read_once:
 *
 * GLib's modules (TLS, dconf), the settings schemas and the data folders
 * (icons, image loaders) are looked up once per process, at first use.
 * This is that first use, with our folders named; afterwards the
 * environment is as it was.
 */
static void
read_once(void)
{
	g_autofree gchar *old_data = g_strdup(g_getenv("XDG_DATA_DIRS"));
	g_autofree gchar *old_modules = g_strdup(g_getenv("GIO_MODULE_DIR"));
	g_autofree gchar *data = NULL;
	g_autofree gchar *modules = g_build_filename(root, "lib", "gio", "modules", NULL);

	data = g_strdup_printf("%s/share:%s", root,
	                       old_data != NULL && old_data[0] != '\0' ? old_data : "/usr/local/share:/usr/share");
	g_setenv("XDG_DATA_DIRS", data, TRUE);
	g_setenv("GIO_MODULE_DIR", modules, TRUE);
	(void)g_get_system_data_dirs();
	(void)g_tls_backend_get_default();
	(void)g_settings_schema_source_get_default();
	restore("XDG_DATA_DIRS", old_data);
	restore("GIO_MODULE_DIR", old_modules);
}

/* GStreamer's plugins, GTK's input methods, and the bwrap that lets the
 * image loaders see ours. */
static void
set_kept(void)
{
	g_autofree gchar *plugins = g_build_filename(root, "lib", "gstreamer-1.0", NULL);
	g_autofree gchar *scanner = g_build_filename(root, "libexec", "gst-plugin-scanner", NULL);
	g_autofree gchar *registry = g_build_filename(g_get_user_cache_dir(), "lattice", "gstreamer-registry.bin", NULL);
	const gchar *old_path = g_getenv("PATH");
	g_autofree gchar *path = g_strdup_printf("%s/libexec/lattice:%s", root,
	                                         old_path != NULL ? old_path : "/usr/local/bin:/usr/bin:/bin");
	g_autofree gchar *gtk = g_build_filename(root, "lib", "gtk-4.0", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kept); i++)
		kept[i].before = g_strdup(g_getenv(kept[i].name));
	g_setenv("PATH", path, TRUE);
	g_setenv("GTK_PATH", gtk, TRUE);
	g_setenv("GST_PLUGIN_SYSTEM_PATH_1_0", plugins, TRUE);
	/* the user's own plugins are built for the system's GStreamer */
	g_unsetenv("GST_PLUGIN_PATH_1_0");
	g_setenv("GST_PLUGIN_SCANNER_1_0", scanner, TRUE);
	g_setenv("GST_REGISTRY_1_0", registry, TRUE);
}

#endif /* LATTICE_RELOCATABLE */

/**
 * lattice_relocate_init:
 *
 * Finds lattice's own files when it runs from an AppImage.  The first call
 * of main(), before there is another thread: it changes the environment.
 * Does nothing in a build that is not `RELOCATABLE=1`, or a second time.
 */
void
lattice_relocate_init(void)
{
#ifdef LATTICE_RELOCATABLE
	if (root != NULL || (root = find_root()) == NULL)
		return;
	/* not the name of the AppImage file */
	g_set_prgname("lattice");
	read_once();
	set_kept();
#ifdef LATTICE_HAVE_SPELL
	/* the spell checkers it loads are in our folder */
	enchant_set_prefix_dir(root);
#endif
#endif
}

/**
 * lattice_relocate_get_root:
 *
 * Returns: (nullable) (transfer none): the folder that stands in for /usr,
 *   or %NULL when lattice runs from where it was installed
 */
const gchar *
lattice_relocate_get_root(void)
{
	return root;
}

/**
 * lattice_relocate_get_program:
 *
 * The file to start for another lattice process.  The program inside an
 * AppImage is gone when the one that mounted it ends, and a daemon
 * outlives its window, so that is the AppImage itself.
 *
 * Returns: (nullable) (transfer full): the AppImage's path, or %NULL when
 *   lattice does not run from one
 */
gchar *
lattice_relocate_get_program(void)
{
#ifdef LATTICE_RELOCATABLE
	const gchar *image = g_getenv("APPIMAGE");
	const gchar *mount = g_getenv("APPDIR");
	g_autofree gchar *usr = NULL;
	gchar *real;
	gboolean ours;

	if (root == NULL || image == NULL || mount == NULL || !g_path_is_absolute(image))
		return NULL;
	/* a terminal that is an AppImage hands its own variables down */
	usr = g_build_filename(mount, "usr", NULL);
	real = realpath(usr, NULL);
	ours = g_strcmp0(real, root) == 0;
	free(real);
	return ours && g_file_test(image, G_FILE_TEST_IS_EXECUTABLE) ? g_strdup(image) : NULL;
#else
	return NULL;
#endif
}

/**
 * lattice_relocate_get_child_environ:
 *
 * The environment for a program that is not lattice's own (an editor, a
 * video player): this process's, without what lattice_relocate_init() set.
 *
 * Returns: (transfer full) (array zero-terminated=1): the environment
 */
gchar **
lattice_relocate_get_child_environ(void)
{
	gchar **env = g_get_environ();
	guint i;

	if (root == NULL)
		return env;
	for (i = 0; i < G_N_ELEMENTS(kept); i++)
	{
		if (kept[i].before != NULL)
			env = g_environ_setenv(env, kept[i].name, kept[i].before, TRUE);
		else
			env = g_environ_unsetenv(env, kept[i].name);
	}
	return env;
}

/**
 * lattice_relocate_subprocess_new:
 * @argv: (array zero-terminated=1): a program that is not lattice's own
 *   and its arguments
 * @flags: how its input and output are connected
 * @error: (nullable): return location for an error
 *
 * g_subprocess_newv() with lattice_relocate_get_child_environ().
 *
 * Returns: (nullable) (transfer full): the process, or %NULL with @error
 *   set (%G_SPAWN_ERROR)
 */
GSubprocess *
lattice_relocate_subprocess_new(
	const gchar * const  *argv,
	GSubprocessFlags      flags,
	GError              **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_auto(GStrv) env = NULL;

	if (root == NULL)
		return g_subprocess_newv(argv, flags, error);
	launcher = g_subprocess_launcher_new(flags);
	env = lattice_relocate_get_child_environ();
	g_subprocess_launcher_set_environ(launcher, env);
	return g_subprocess_launcher_spawnv(launcher, argv, error);
}
