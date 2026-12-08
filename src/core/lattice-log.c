/* lattice-log.c - logging.level and logging.file
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One GLib log writer for the process (g_log_set_writer_func(), installed
 * by lattice_log_setup(), which the binary calls once the config is
 * loaded):
 *
 *   - logging.level (error, warning, info, debug) is the threshold:
 *     error also covers criticals, info covers g_message() and g_info();
 *     anything below it is dropped, whatever G_MESSAGES_DEBUG says;
 *   - lines go to stderr (unless a frontend owns the terminal and turned
 *     that off, lattice_log_set_stderr()) and, with logging.file set, are
 *     appended to that file: created 0600 (an existing file is narrowed
 *     to 0600), its directory 0700, never through a symbolic link;
 *   - every line is "time domain LEVEL: message" in UTC, control
 *     characters replaced and cut to LATTICE_LOG_MAX_LINE bytes.
 *
 * Changes to logging.* apply at once.  Logs never carry tokens, keys or
 * message content: that is the callers' rule (AGENTS.md), this writer
 * only keeps a stranger's control characters out of the terminal.
 */

#include "lattice.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* thresholds, by logging.level */
enum
{
	RANK_ERROR,
	RANK_WARNING,
	RANK_INFO,
	RANK_DEBUG
};

static GMutex log_lock;
static gint log_threshold = RANK_WARNING;
static gint log_fd = -1;
static gboolean log_to_stderr = TRUE;
static gboolean log_installed;
static LatticeConfig *log_config;   /* weak: the app owns it */
static gulong log_config_id;

static gint
rank_of(
	GLogLevelFlags level
){
	if (level & (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL))
		return RANK_ERROR;
	if (level & G_LOG_LEVEL_WARNING)
		return RANK_WARNING;
	if (level & (G_LOG_LEVEL_MESSAGE | G_LOG_LEVEL_INFO))
		return RANK_INFO;
	return RANK_DEBUG;
}

static const gchar *
level_name(
	GLogLevelFlags level
){
	if (level & G_LOG_LEVEL_ERROR)
		return "ERROR";
	if (level & G_LOG_LEVEL_CRITICAL)
		return "CRITICAL";
	if (level & G_LOG_LEVEL_WARNING)
		return "WARNING";
	if (level & G_LOG_LEVEL_MESSAGE)
		return "MESSAGE";
	if (level & G_LOG_LEVEL_INFO)
		return "INFO";
	return "DEBUG";
}

/**
 * lattice_log_level_enabled:
 * @level: a GLib log level
 *
 * Returns: whether logging.level lets messages of @level through
 */
gboolean
lattice_log_level_enabled(
	GLogLevelFlags level
){
	gint threshold;

	g_mutex_lock(&log_lock);
	threshold = log_threshold;
	g_mutex_unlock(&log_lock);
	return rank_of(level) <= threshold;
}

/**
 * lattice_log_format_line:
 * @domain: (nullable): the log domain
 * @level: the level
 * @message: (nullable): the message
 * @time_us: the time (g_get_real_time())
 *
 * One log line: "2026-12-08T01:02:03.456Z Lattice WARNING: message\n",
 * UTC, control characters as spaces, invalid UTF-8 repaired, cut to
 * %LATTICE_LOG_MAX_LINE bytes on a character boundary.
 *
 * Returns: (transfer full): the line, ending in a newline
 */
gchar *
lattice_log_format_line(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gint64          time_us
){
	g_autoptr(GDateTime) when = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *valid = NULL;
	GString *line;
	const gchar *p;

	when = g_date_time_new_from_unix_utc_usec(time_us);
	stamp = (when != NULL) ? g_date_time_format(when, "%Y-%m-%dT%H:%M:%S.%fZ") : g_strdup("?");
	/* microseconds to milliseconds: drop the last three digits */
	if (stamp != NULL && strlen(stamp) == 27)
	{
		stamp[23] = 'Z';
		stamp[24] = '\0';
	}
	line = g_string_new(stamp);
	g_string_append_printf(line, " %s %s: ", domain != NULL ? domain : "lattice", level_name(level));
	valid = g_utf8_make_valid(message != NULL ? message : "", -1);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		gsize n = (gsize)(g_utf8_next_char(p) - p);

		if (line->len + n + 1 > LATTICE_LOG_MAX_LINE)
			break;
		if (g_unichar_iscntrl(c) || c == 0x2028 || c == 0x2029 || (c >= 0x202a && c <= 0x202e))
			g_string_append_c(line, ' ');
		else
			g_string_append_len(line, p, (gssize)n);
	}
	g_string_append_c(line, '\n');
	return g_string_free(line, FALSE);
}

/**
 * lattice_log_write:
 * @domain: (nullable): the log domain
 * @level: the level
 * @message: (nullable): the message
 *
 * Writes one message to the log file (when logging.file is set and the
 * level is enabled).  The writer does this itself; a frontend with its
 * own log handler (the terminal, which shows messages on its status
 * line) calls it so the file still gets them.
 */
void
lattice_log_write(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message
){
	g_autofree gchar *line = NULL;
	gsize len;
	gsize done;

	if (!lattice_log_level_enabled(level))
		return;
	line = lattice_log_format_line(domain, level, message, g_get_real_time());
	len = strlen(line);
	g_mutex_lock(&log_lock);
	for (done = 0; log_fd >= 0 && done < len;)
	{
		ssize_t n = write(log_fd, line + done, len - done);

		if (n <= 0)
			break;
		done += (gsize)n;
	}
	g_mutex_unlock(&log_lock);
}

static GLogWriterOutput
lattice_log_writer(
	GLogLevelFlags   level,
	const GLogField *fields,
	gsize            n_fields,
	gpointer         user_data
){
	const gchar *domain = NULL;
	const gchar *message = NULL;
	gboolean to_stderr;
	gsize i;

	if (!lattice_log_level_enabled(level))
		return G_LOG_WRITER_HANDLED;
	for (i = 0; i < n_fields; i++)
	{
		if (g_strcmp0(fields[i].key, "GLIB_DOMAIN") == 0 && fields[i].length < 0)
			domain = fields[i].value;
		else if (g_strcmp0(fields[i].key, "MESSAGE") == 0 && fields[i].length < 0)
			message = fields[i].value;
	}
	lattice_log_write(domain, level, message);
	g_mutex_lock(&log_lock);
	to_stderr = log_to_stderr;
	g_mutex_unlock(&log_lock);
	if (to_stderr)
		return g_log_writer_standard_streams(level, fields, n_fields, user_data);
	return G_LOG_WRITER_HANDLED;
}

/* Closes the log file (a new one could not be opened: never the old one). */
static void
close_file(void)
{
	g_mutex_lock(&log_lock);
	if (log_fd >= 0)
		close(log_fd);
	log_fd = -1;
	g_mutex_unlock(&log_lock);
}

/* (Re)opens logging.file, closing the old one. */
static gboolean
open_file(
	const gchar  *configured,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	gint fd = -1;
	struct stat st;

	if (configured != NULL && *configured != '\0')
	{
		path = lattice_path_expand(configured);
		dir = g_path_get_dirname(path);
		if (g_mkdir_with_parents(dir, 0700) != 0)
		{
			close_file();
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot make %s: %s", dir, g_strerror(errno));
			return FALSE;
		}
		fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (fd < 0)
		{
			close_file();
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot open the log file %s: %s", path,
			            g_strerror(errno));
			return FALSE;
		}
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		{
			close(fd);
			close_file();
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "the log file %s is not a regular file", path);
			return FALSE;
		}
		/* someone else's looser mode is narrowed: logs are private */
		if ((st.st_mode & 0077) != 0)
			(void)fchmod(fd, 0600);
	}
	g_mutex_lock(&log_lock);
	if (log_fd >= 0)
		close(log_fd);
	log_fd = fd;
	g_mutex_unlock(&log_lock);
	return TRUE;
}

/* Reads logging.level and logging.file. */
static gboolean
apply_config(
	LatticeConfig  *config,
	GError        **error
){
	g_autofree gchar *level = lattice_config_get_string(config, "logging.level");
	g_autofree gchar *file = lattice_config_get_string(config, "logging.file");
	gint threshold;

	threshold = g_strcmp0(level, "error") == 0 ? RANK_ERROR
	          : g_strcmp0(level, "info") == 0 ? RANK_INFO
	          : g_strcmp0(level, "debug") == 0 ? RANK_DEBUG : RANK_WARNING;
	g_mutex_lock(&log_lock);
	log_threshold = threshold;
	g_mutex_unlock(&log_lock);
	return open_file(file, error);
}

static void
on_logging_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	g_autoptr(GError) error = NULL;

	if (!g_str_has_prefix(key, "logging."))
		return;
	if (!apply_config(config, &error))
		g_printerr("lattice: %s\n", error->message);
}

static void
on_config_gone(
	gpointer  data,
	GObject  *where
){
	log_config = NULL;
	log_config_id = 0;
}

/**
 * lattice_log_setup:
 * @config: the configuration (logging.level, logging.file)
 * @error: return location for a #GError
 *
 * Installs lattice's log writer (once per process; later calls only
 * re-read @config) and follows logging.* from then on.  A log file that
 * cannot be opened is %LATTICE_ERROR_IO; logging to stderr goes on.
 *
 * Returns: %TRUE when the log file (if any) is open
 */
gboolean
lattice_log_setup(
	LatticeConfig  *config,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(config), FALSE);
	if (!log_installed)
	{
		log_installed = TRUE;
		g_log_set_writer_func(lattice_log_writer, NULL, NULL);
	}
	if (log_config != config)
	{
		if (log_config != NULL)
		{
			g_signal_handler_disconnect(log_config, log_config_id);
			g_object_weak_unref(G_OBJECT(log_config), on_config_gone, NULL);
		}
		log_config = config;
		log_config_id = g_signal_connect(config, "changed", G_CALLBACK(on_logging_changed), NULL);
		g_object_weak_ref(G_OBJECT(config), on_config_gone, NULL);
	}
	return apply_config(config, error);
}

/**
 * lattice_log_set_stderr:
 * @enabled: whether log lines go to stderr
 *
 * A frontend that owns the terminal (curses) turns stderr off while it
 * runs; the log file keeps everything.
 */
void
lattice_log_set_stderr(
	gboolean enabled
){
	g_mutex_lock(&log_lock);
	log_to_stderr = enabled;
	g_mutex_unlock(&log_lock);
}

/**
 * lattice_log_shutdown:
 *
 * Closes the log file and stops following the configuration (the writer
 * stays: GLib cannot uninstall it).
 */
void
lattice_log_shutdown(void)
{
	if (log_config != NULL)
	{
		g_signal_handler_disconnect(log_config, log_config_id);
		g_object_weak_unref(G_OBJECT(log_config), on_config_gone, NULL);
		log_config = NULL;
		log_config_id = 0;
	}
	g_mutex_lock(&log_lock);
	if (log_fd >= 0)
		close(log_fd);
	log_fd = -1;
	g_mutex_unlock(&log_lock);
}
