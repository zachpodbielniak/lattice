/* lattice-external-player.c - handing a video to mpv, Clapper, VLC, ...
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * "Open in mpv" for a video link or a video message: lattice looks for
 * the players it knows, as programs on $PATH and as Flatpak apps
 * installed for the user ($XDG_DATA_HOME/flatpak) or system-wide
 * (/var/lib/flatpak), on a worker thread (lattice_external_players_
 * detect_async()); media.video.external_player picks one ("auto": the
 * first found of mpv, Celluloid, Haruna, Clapper, VLC), or
 * media.video.external_command names one ("%u" is the link).
 *
 * The player is started directly, never through a shell, with the link
 * as one argument (after "--" for mpv).  Players that read pages
 * themselves (mpv, Celluloid and Haruna use yt-dlp) get the page; the
 * others get the stream lattice resolved.  A Flatpak app runs through
 * `flatpak run --user|--system ID`; a local file (a video message) is
 * passed with --file-forwarding, so the sandbox sees that file and
 * nothing else.  Only http(s) links and absolute paths are passed on.
 *
 * A start time (a link's "?t=", lattice_video_link_start()) goes to the
 * players that take one: mpv --start=N, Celluloid --mpv-start=N, VLC
 * --start-time=N, and "%t" in media.video.external_command; Haruna and
 * Clapper have no such option and start at the beginning.
 */

#include "lattice.h"

#include <string.h>

static const struct
{
	const gchar *id;
	const gchar *name;
	const gchar *program;
	const gchar *flatpak;
	gboolean     takes_pages;  /* reads a page itself (yt-dlp inside) */
	gboolean     dashdash;     /* ends its options at "--" */
} known[] = {
	{ "mpv", "mpv", "mpv", "io.mpv.Mpv", TRUE, TRUE },
	{ "celluloid", "Celluloid", "celluloid", "io.github.celluloid_player.Celluloid", TRUE, FALSE },
	{ "haruna", "Haruna", "haruna", "org.kde.haruna", TRUE, FALSE },
	{ "clapper", "Clapper", "clapper", "com.github.rafostar.Clapper", FALSE, FALSE },
	{ "vlc", "VLC", "vlc", "org.videolan.VLC", FALSE, FALSE },
};

static const GEnumValue kind_values[] = {
	{ LATTICE_EXTERNAL_PLAYER_PATH, "LATTICE_EXTERNAL_PLAYER_PATH", "path" },
	{ LATTICE_EXTERNAL_PLAYER_FLATPAK_USER, "LATTICE_EXTERNAL_PLAYER_FLATPAK_USER", "flatpak-user" },
	{ LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM, "LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM", "flatpak-system" },
	{ LATTICE_EXTERNAL_PLAYER_CUSTOM, "LATTICE_EXTERNAL_PLAYER_CUSTOM", "custom" },
	{ 0, NULL, NULL }
};

/**
 * lattice_external_player_kind_get_type:
 *
 * Returns: the #GType of #LatticeExternalPlayerKind
 */
GType
lattice_external_player_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeExternalPlayerKind"),
		                                              kind_values));
	return (GType)id;
}

/**
 * LatticeExternalPlayer:
 *
 * A video player lattice can start: where it is and how to call it.
 */
struct _LatticeExternalPlayer
{
	GObject                    parent_instance;

	gchar                     *id;
	gchar                     *name;
	LatticeExternalPlayerKind  kind;
	gchar                     *program;   /* PATH: the program; FLATPAK: flatpak itself */
	gchar                     *flatpak;   /* FLATPAK: the app id */
	GStrv                      custom;    /* CUSTOM: argv with "%u" */
	gboolean                   takes_pages;
	gboolean                   dashdash;
	LatticeConfig             *config;    /* chosen with it: matrix.proxy; NULL: none known */
};

G_DEFINE_FINAL_TYPE(LatticeExternalPlayer, lattice_external_player, G_TYPE_OBJECT)

static void
lattice_external_player_finalize(
	GObject *object
){
	LatticeExternalPlayer *self = LATTICE_EXTERNAL_PLAYER(object);

	g_free(self->id);
	g_free(self->name);
	g_free(self->program);
	g_free(self->flatpak);
	g_strfreev(self->custom);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lattice_external_player_parent_class)->finalize(object);
}

static void
lattice_external_player_class_init(
	LatticeExternalPlayerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_external_player_finalize;
}

static void
lattice_external_player_init(
	LatticeExternalPlayer *self
){
	(void)self;
}

/**
 * lattice_external_player_get_id:
 * @self: a #LatticeExternalPlayer
 *
 * Returns: (transfer none): "mpv", "clapper", ... or "custom"
 */
const gchar *
lattice_external_player_get_id(
	LatticeExternalPlayer *self
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), NULL);
	return self->id;
}

/**
 * lattice_external_player_get_name:
 * @self: a #LatticeExternalPlayer
 *
 * Returns: (transfer none): the name a button shows ("mpv", "Clapper")
 */
const gchar *
lattice_external_player_get_name(
	LatticeExternalPlayer *self
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), NULL);
	return self->name;
}

/**
 * lattice_external_player_get_kind:
 * @self: a #LatticeExternalPlayer
 *
 * Returns: where it was found
 */
LatticeExternalPlayerKind
lattice_external_player_get_kind(
	LatticeExternalPlayer *self
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), LATTICE_EXTERNAL_PLAYER_PATH);
	return self->kind;
}

/**
 * lattice_external_player_get_takes_pages:
 * @self: a #LatticeExternalPlayer
 *
 * Returns: whether it opens a video page itself (mpv with yt-dlp);
 *   otherwise it is given the resolved stream
 */
gboolean
lattice_external_player_get_takes_pages(
	LatticeExternalPlayer *self
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), FALSE);
	return self->takes_pages;
}

/**
 * lattice_external_player_describe:
 * @self: a #LatticeExternalPlayer
 *
 * Returns: (transfer full): "mpv", "Clapper (Flatpak, user)", ...
 */
gchar *
lattice_external_player_describe(
	LatticeExternalPlayer *self
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), NULL);
	switch (self->kind)
	{
	case LATTICE_EXTERNAL_PLAYER_FLATPAK_USER:
		return g_strdup_printf("%s (Flatpak, user)", self->name);
	case LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM:
		return g_strdup_printf("%s (Flatpak)", self->name);
	case LATTICE_EXTERNAL_PLAYER_PATH:
	case LATTICE_EXTERNAL_PLAYER_CUSTOM:
	default:
		return g_strdup(self->name);
	}
}

/* what may be passed on: an http(s) link or an absolute local path */
static gboolean
uri_ok(
	const gchar  *uri,
	gboolean     *local,
	GError      **error
){
	g_autoptr(GUri) parsed = NULL;

	*local = FALSE;
	if (uri == NULL || *uri == '\0' || strlen(uri) > 16384 || strchr(uri, '\n') != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "nothing to play");
		return FALSE;
	}
	if (g_path_is_absolute(uri))
	{
		*local = TRUE;
		return TRUE;
	}
	parsed = g_uri_parse(uri, G_URI_FLAGS_ENCODED, NULL);
	if (parsed == NULL || (g_strcmp0(g_uri_get_scheme(parsed), "https") != 0 &&
	                       g_strcmp0(g_uri_get_scheme(parsed), "http") != 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "only web links and local files are played");
		return FALSE;
	}
	return TRUE;
}

/*
 * player_options:
 *
 * A known player's own options.  mpv: --force-window=yes, so an audio
 * file opens a window too (with its controls, closed like any window)
 * instead of playing headless in the background with no way to stop it
 * but the terminal it has not got.  Harmless for a video.  Then the
 * start time (@start seconds, 0 for none) where the player takes one.
 */
static void
player_options(
	LatticeExternalPlayer *self,
	guint                  start,
	GStrvBuilder          *builder
){
	if (g_strcmp0(self->id, "mpv") == 0)
		g_strv_builder_add(builder, "--force-window=yes");
	if (start == 0)
		return;
	if (g_strcmp0(self->id, "mpv") == 0)
		g_strv_builder_take(builder, g_strdup_printf("--start=%u", start));
	else if (g_strcmp0(self->id, "celluloid") == 0)
		g_strv_builder_take(builder, g_strdup_printf("--mpv-start=%u", start));
	else if (g_strcmp0(self->id, "vlc") == 0)
		g_strv_builder_take(builder, g_strdup_printf("--start-time=%u", start));
}

/**
 * lattice_external_player_build_argv:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @error: return location for a #GError
 *
 * The command that plays @uri from the beginning (see the file's
 * comment); nothing runs.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): argv
 */
gchar **
lattice_external_player_build_argv(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	GError                **error
){
	return lattice_external_player_build_argv_at(self, uri, 0, error);
}

/**
 * lattice_external_player_build_argv_at:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @start: where to start, in seconds (0: the beginning; at most
 *   %LATTICE_VIDEO_MAX_START_S)
 * @error: return location for a #GError
 *
 * The command that plays @uri from @start, for the players that take a
 * start time (see the file's comment); the others start at the
 * beginning.  In a custom command "%t" is @start.  Nothing runs.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): argv
 */
gchar **
lattice_external_player_build_argv_at(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
){
	g_autofree gchar *seconds = NULL;
	GStrvBuilder *builder;
	gchar **out;
	gboolean local;
	gboolean placed = FALSE;
	guint i;

	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), NULL);
	if (!uri_ok(uri, &local, error))
		return NULL;
	if (start > LATTICE_VIDEO_MAX_START_S)
		start = 0;
	seconds = g_strdup_printf("%u", start);
	builder = g_strv_builder_new();
	switch (self->kind)
	{
	case LATTICE_EXTERNAL_PLAYER_CUSTOM:
		/* "%u" (alone or inside an argument) is the link, else it goes
		 * last; "%t" is the start in seconds.  The link is put in last,
		 * so a "%t" inside it is never replaced. */
		for (i = 0; self->custom[i] != NULL; i++)
		{
			g_auto(GStrv) times = g_strsplit(self->custom[i], "%t", -1);
			g_autofree gchar *timed = g_strjoinv(seconds, times);

			if (strstr(timed, "%u") != NULL)
			{
				g_auto(GStrv) parts = g_strsplit(timed, "%u", -1);

				g_strv_builder_take(builder, g_strjoinv(uri, parts));
				placed = TRUE;
			}
			else
				g_strv_builder_add(builder, timed);
		}
		if (!placed)
			g_strv_builder_add(builder, uri);
		break;
	case LATTICE_EXTERNAL_PLAYER_FLATPAK_USER:
	case LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM:
		g_strv_builder_add_many(builder, self->program, "run",
		                        self->kind == LATTICE_EXTERNAL_PLAYER_FLATPAK_USER ? "--user" : "--system", NULL);
		/* a local file: the portal gives the sandbox that file only */
		if (local)
			g_strv_builder_add(builder, "--file-forwarding");
		g_strv_builder_add(builder, self->flatpak);
		player_options(self, start, builder);
		if (self->dashdash)
			g_strv_builder_add(builder, "--");
		if (local)
			g_strv_builder_add_many(builder, "@@", uri, "@@", NULL);
		else
			g_strv_builder_add(builder, uri);
		break;
	case LATTICE_EXTERNAL_PLAYER_PATH:
	default:
		g_strv_builder_add(builder, self->program);
		player_options(self, start, builder);
		if (self->dashdash)
			g_strv_builder_add(builder, "--");
		g_strv_builder_add(builder, uri);
		break;
	}
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

static void
on_player_exited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)user_data;
	(void)g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
}

/*
 * check_proxy:
 *
 * A player fetches a link by itself, and there is no option every one of
 * them has (and keeps to: a playlist, a redirect, yt-dlp inside it) that
 * would send all of it through matrix.proxy.  So with a proxy set a link is
 * a question to the user first.  A file is read here: nothing to ask.
 */
static gboolean
check_proxy(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	GError                **error
){
	g_autofree gchar *proxy = self->config != NULL ? lattice_config_get_string(self->config, "matrix.proxy") : NULL;

	if (proxy == NULL || *proxy == '\0' || g_path_is_absolute(uri))
		return TRUE;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
	            "%s connects by itself, not through your proxy (matrix.proxy): the site would see your own address.",
	            self->name);
	return FALSE;
}

/* the player on @uri, detached; NULL when it cannot start */
static GSubprocess *
spawn(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
){
	g_auto(GStrv) argv = lattice_external_player_build_argv_at(self, uri, start, error);
	g_autoptr(GError) local = NULL;
	GSubprocess *process;

	if (argv == NULL)
		return NULL;
	process = lattice_relocate_subprocess_new((const gchar * const *)argv,
	                                          G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &local);
	if (process == NULL)
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "cannot start %s: %s", self->name, local->message);
	return process;
}

/**
 * lattice_external_player_launch:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @error: return location for a #GError
 *
 * Starts the player on @uri, detached (its output silenced; it is reaped
 * when it exits, without anybody waiting).
 *
 * A player connects by itself.  When it was chosen with a configuration
 * (lattice_external_players_choose()) that has `matrix.proxy` set, a link
 * is refused with %LATTICE_ERROR_NEEDS_CONFIRMATION, whose message says so:
 * ask, and on a yes call lattice_external_player_launch_direct().
 *
 * Returns: %TRUE when it started
 */
gboolean
lattice_external_player_launch(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	GError                **error
){
	return lattice_external_player_launch_at(self, uri, 0, error);
}

/**
 * lattice_external_player_launch_at:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @start: where to start, in seconds (0: the beginning)
 * @error: return location for a #GError
 *
 * lattice_external_player_launch() from @start, for the players that
 * take a start time (lattice_external_player_build_argv_at()), with the
 * same question about `matrix.proxy`.
 *
 * Returns: %TRUE when it started
 */
gboolean
lattice_external_player_launch_at(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), FALSE);
	g_return_val_if_fail(uri != NULL, FALSE);
	return check_proxy(self, uri, error) && lattice_external_player_launch_direct(self, uri, start, error);
}

/**
 * lattice_external_player_launch_direct:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @start: where to start, in seconds (0: the beginning)
 * @error: return location for a #GError
 *
 * lattice_external_player_launch_at() for a user who agreed that the player
 * connects without `matrix.proxy`.  Never call it without that yes.
 *
 * |[<!-- language="C" -->
 * if (!lattice_external_player_launch_at (player, uri, 0, &error) &&
 *     g_error_matches (error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) &&
 *     ask (error->message))
 *   lattice_external_player_launch_direct (player, uri, 0, NULL);
 * ]|
 *
 * Returns: %TRUE when it started
 */
gboolean
lattice_external_player_launch_direct(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
){
	g_autoptr(GSubprocess) process = NULL;

	g_return_val_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self), FALSE);
	process = spawn(self, uri, start, error);
	if (process == NULL)
		return FALSE;
	g_subprocess_wait_async(process, NULL, on_player_exited, NULL);
	return TRUE;
}

static void
on_launched_exited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;

	(void)g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_external_player_launch_async:
 * @self: a #LatticeExternalPlayer
 * @uri: an http(s) link or an absolute path
 * @cancellable: (nullable): a #GCancellable (the player is not stopped)
 * @callback: (scope async): called once the player exited (or could not
 *   start)
 * @user_data: data for @callback
 *
 * lattice_external_player_launch() that says when the player is done,
 * so a private copy of a video message can be wiped then.  A link with
 * `matrix.proxy` set is the same question
 * (%LATTICE_ERROR_NEEDS_CONFIRMATION).
 */
void
lattice_external_player_launch_async(
	LatticeExternalPlayer *self,
	const gchar           *uri,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GSubprocess) process = NULL;
	GError *error = NULL;

	g_return_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_external_player_launch_async);
	if (check_proxy(self, uri, &error))
		process = spawn(self, uri, 0, &error);
	if (process == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_subprocess_wait_async(process, NULL, on_launched_exited, g_object_ref(task));
}

/**
 * lattice_external_player_launch_finish:
 * @self: a #LatticeExternalPlayer
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once the player ran and exited
 */
gboolean
lattice_external_player_launch_finish(
	LatticeExternalPlayer  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── a file from a room, as a private copy ───────────────────────────── */

typedef struct
{
	gchar *dir;
	gchar *path;
} Copy;

static void
copy_free(
	gpointer data
){
	Copy *c = data;

	/* whatever happened: nothing of it stays */
	lattice_file_wipe_dir_async(c->dir, NULL, NULL, NULL);
	g_free(c->dir);
	g_free(c->path);
	g_free(c);
}

static void
on_copy_played(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	if (!lattice_external_player_launch_finish(LATTICE_EXTERNAL_PLAYER(source), result, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

static void
on_copy_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	Copy *c = g_task_get_task_data(task);
	GError *error = NULL;

	(void)source;
	if (!lattice_file_write_finish(result, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	lattice_external_player_launch_async(g_task_get_source_object(task), c->path, g_task_get_cancellable(task), on_copy_played,
	                                     g_object_ref(task));
}

/* a name that is only letters, digits, dots, dashes and underscores */
static gchar *
plain_name(
	const gchar *filename
){
	g_autofree gchar *base = filename != NULL ? g_path_get_basename(filename) : g_strdup("media");
	gchar *p;

	for (p = base; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
			*p = '_';
	if (base[0] == '.' || base[0] == '\0')
		return g_strconcat("media", base, NULL);
	return g_steal_pointer(&base);
}

/*
 * plain_name_for_player:
 *
 * plain_name(), but never the ending of a playlist: a player that goes by
 * the name would read the file's bytes as a list of addresses.
 */
static gchar *
plain_name_for_player(
	const gchar *filename
){
	static const gchar *const lists[] = {
		".m3u", ".m3u8", ".pls", ".xspf", ".asx", ".wax", ".wvx", ".mpd", ".ism", ".sdp", ".url", ".cue", ".edl",
		".ram", ".rm", ".smil", ".smi", ".wpl", ".strm", ".txt", ".conf", ".lua"
	};
	g_autofree gchar *name = plain_name(filename);
	g_autofree gchar *lower = g_ascii_strdown(name, -1);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(lists); i++)
		if (g_str_has_suffix(lower, lists[i]))
			return g_strconcat(name, ".media", NULL);
	return g_steal_pointer(&name);
}

/**
 * lattice_external_player_play_bytes_async:
 * @self: a #LatticeExternalPlayer
 * @bytes: a downloaded, decrypted file
 * @filename: (nullable): its name in the room, for its ending
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): called when the player exited
 * @user_data: data for @callback
 *
 * Plays a file of a room in the external player: it gets a copy with mode
 * `0600` in a private directory (in memory, under `$XDG_RUNTIME_DIR`),
 * written on lattice's I/O thread and wiped when the player exits or
 * cannot be started.  A file that is no sound or film itself (a playlist, say:
 * lattice_media_check_playable()) is refused.
 */
void
lattice_external_player_play_bytes_async(
	LatticeExternalPlayer *self,
	GBytes                *bytes,
	const gchar           *filename,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *name = NULL;
	GError *error = NULL;
	Copy *c;
	gchar *dir;

	g_return_if_fail(LATTICE_IS_EXTERNAL_PLAYER(self));
	g_return_if_fail(bytes != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_external_player_play_bytes_async);
	if (!lattice_media_check_playable(bytes, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	dir = lattice_file_make_private_dir("lattice-play", &error);
	if (dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	name = plain_name_for_player(filename);
	c = g_new0(Copy, 1);
	c->dir = dir;
	c->path = g_build_filename(dir, name, NULL);
	g_task_set_task_data(task, c, copy_free);
	lattice_file_write_async(c->path, bytes, 0600, cancellable, on_copy_written, g_object_ref(task));
}

/**
 * lattice_external_player_play_bytes_finish:
 * @self: a #LatticeExternalPlayer
 * @result: the result
 * @error: (nullable): return location for a #GError
 *
 * Finishes lattice_external_player_play_bytes_async().
 *
 * Returns: %TRUE when the player played it and exited
 */
gboolean
lattice_external_player_play_bytes_finish(
	LatticeExternalPlayer  *self,
	GAsyncResult           *result,
	GError                **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_external_player_new_custom:
 * @command: media.video.external_command ("mpv --force-window %u")
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the player, or %NULL with
 *   %LATTICE_ERROR_CONFIG
 */
LatticeExternalPlayer *
lattice_external_player_new_custom(
	const gchar  *command,
	GError      **error
){
	LatticeExternalPlayer *self;
	g_auto(GStrv) argv = NULL;

	if (command == NULL || !g_shell_parse_argv(command, NULL, &argv, NULL) || argv[0] == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "media.video.external_command is not a command lattice can run");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_EXTERNAL_PLAYER, NULL);
	self->id = g_strdup("custom");
	self->name = g_path_get_basename(argv[0]);
	self->kind = LATTICE_EXTERNAL_PLAYER_CUSTOM;
	self->custom = g_steal_pointer(&argv);
	/* a custom player is trusted to read pages (most such setups are mpv) */
	self->takes_pages = TRUE;
	return self;
}

/* a program on @path (a $PATH-like list), or NULL */
static gchar *
find_in(
	const gchar *path,
	const gchar *program
){
	g_auto(GStrv) dirs = NULL;
	guint i;

	if (path == NULL)
		return NULL;
	dirs = g_strsplit(path, G_SEARCHPATH_SEPARATOR_S, -1);
	for (i = 0; dirs[i] != NULL; i++)
	{
		g_autofree gchar *full = NULL;

		if (*dirs[i] == '\0')
			continue;
		full = g_build_filename(dirs[i], program, NULL);
		if (g_file_test(full, G_FILE_TEST_IS_EXECUTABLE) && !g_file_test(full, G_FILE_TEST_IS_DIR))
			return g_steal_pointer(&full);
	}
	return NULL;
}

static LatticeExternalPlayer *
player_new(
	guint                      index,
	LatticeExternalPlayerKind  kind,
	const gchar               *program
){
	LatticeExternalPlayer *self = g_object_new(LATTICE_TYPE_EXTERNAL_PLAYER, NULL);

	self->id = g_strdup(known[index].id);
	self->name = g_strdup(known[index].name);
	self->kind = kind;
	self->program = g_strdup(program);
	self->flatpak = kind != LATTICE_EXTERNAL_PLAYER_PATH ? g_strdup(known[index].flatpak) : NULL;
	self->takes_pages = known[index].takes_pages;
	self->dashdash = known[index].dashdash;
	return self;
}

/**
 * lattice_external_players_detect_in:
 * @path: (nullable): a $PATH-like list of folders
 * @user_exports: (nullable): the user's Flatpak exports/bin folder
 * @system_exports: (nullable): the system's Flatpak exports/bin folder
 *
 * The players found, in preference order (mpv, Celluloid, Haruna,
 * Clapper, VLC), each first as a program, then a user Flatpak, then a
 * system one; a Flatpak app counts only when `flatpak` is on @path.
 * Reads the disk: lattice_external_players_detect_async() runs it off
 * the main loop.
 *
 * Returns: (transfer full): a #GListModel of #LatticeExternalPlayer
 */
GListModel *
lattice_external_players_detect_in(
	const gchar *path,
	const gchar *user_exports,
	const gchar *system_exports
){
	GListStore *found = g_list_store_new(LATTICE_TYPE_EXTERNAL_PLAYER);
	g_autofree gchar *flatpak = find_in(path, "flatpak");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(known); i++)
	{
		g_autofree gchar *program = find_in(path, known[i].program);
		const gchar *dirs[2] = { user_exports, system_exports };
		guint d;

		if (program != NULL)
		{
			g_autoptr(LatticeExternalPlayer) p = player_new(i, LATTICE_EXTERNAL_PLAYER_PATH, program);

			g_list_store_append(found, p);
		}
		for (d = 0; flatpak != NULL && d < 2; d++)
		{
			g_autofree gchar *export = dirs[d] != NULL ? g_build_filename(dirs[d], known[i].flatpak, NULL) : NULL;

			if (export != NULL && g_file_test(export, G_FILE_TEST_EXISTS))
			{
				g_autoptr(LatticeExternalPlayer) p = player_new(i, d == 0 ? LATTICE_EXTERNAL_PLAYER_FLATPAK_USER
				                                                           : LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM,
				                                                flatpak);

				g_list_store_append(found, p);
			}
		}
	}
	return G_LIST_MODEL(found);
}

static void
detect_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autofree gchar *user = g_build_filename(g_get_user_data_dir(), "flatpak", "exports", "bin", NULL);

	(void)source;
	(void)data;
	(void)cancellable;
	g_task_return_pointer(task, lattice_external_players_detect_in(g_getenv("PATH"), user,
	                                                               "/var/lib/flatpak/exports/bin"),
	                      g_object_unref);
}

/**
 * lattice_external_players_detect_async:
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the players found
 * @user_data: data for @callback
 *
 * lattice_external_players_detect_in() for this session ($PATH, the
 * user's and the system's Flatpak installations) on a worker thread.
 */
void
lattice_external_players_detect_async(
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);

	g_task_set_source_tag(task, lattice_external_players_detect_async);
	g_task_run_in_thread(task, detect_thread);
}

/**
 * lattice_external_players_detect_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): a #GListModel of #LatticeExternalPlayer
 */
GListModel *
lattice_external_players_detect_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_external_players_choose:
 * @found: (nullable): what lattice_external_players_detect_finish() found
 * @config: (nullable): the configuration (media.video.external_player,
 *   media.video.external_command)
 * @error: return location for a #GError
 *
 * The player to use: "custom" is the command; "auto" the first found;
 * an id that player (a program before a Flatpak).
 * %LATTICE_ERROR_NOT_FOUND when there is none.  The player keeps @config,
 * so that it asks before it goes around `matrix.proxy`
 * (lattice_external_player_launch()).
 *
 * Returns: (transfer full) (nullable): the player
 */
LatticeExternalPlayer *
lattice_external_players_choose(
	GListModel     *found,
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *want = config != NULL ? lattice_config_get_string(config, "media.video.external_player") : NULL;
	guint n = found != NULL ? g_list_model_get_n_items(found) : 0;
	guint i;

	if (want == NULL || *want == '\0')
	{
		g_free(want);
		want = g_strdup("auto");
	}
	if (strcmp(want, "custom") == 0)
	{
		g_autofree gchar *command = lattice_config_get_string(config, "media.video.external_command");

		LatticeExternalPlayer *own = lattice_external_player_new_custom(command, error);

		if (own != NULL)
			g_set_object(&own->config, config);
		return own;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeExternalPlayer) p = g_list_model_get_item(found, i);

		if (strcmp(want, "auto") == 0 || strcmp(want, p->id) == 0)
		{
			g_set_object(&p->config, config);
			return g_steal_pointer(&p);
		}
	}
	if (strcmp(want, "auto") == 0)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                    "no video player found (mpv, Celluloid, Haruna, Clapper or VLC, as a program or a Flatpak)");
	else
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s is not installed (as a program or a Flatpak)",
		            want);
	return NULL;
}
