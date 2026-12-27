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
 *
 * Nothing here writes on the caller's thread (the main loop logs too):
 * lines are queued to a logger thread of their own, which also opens and
 * closes the file.  The queue is bounded; past LOG_QUEUE_MAX waiting lines
 * the newest are dropped and counted, and the count is logged once there
 * is room.  A fatal message waits for the queue, then goes to stderr
 * directly, since the process is about to end.
 *
 * On Android GTK's runtime has set the one writer GLib allows, which
 * passes everything to the system log.  There this file takes the default
 * handler instead (g_log(), so all of lattice's own messages): the same
 * threshold and log file, and the system log in place of stderr.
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

/* the most lines waiting for the logger thread; more are dropped */
#define LOG_QUEUE_MAX (4096)

static GMutex log_lock;
static gint log_threshold = RANK_WARNING;
static gboolean log_to_stderr = TRUE;
static gboolean log_file_on;        /* a file is (being) opened: queue lines for it */
static gboolean log_installed;
static LatticeConfig *log_config;   /* weak: the app owns it */
static gulong log_config_id;

/* the logger thread's own state: only it touches log_fd */
static gint log_fd = -1;
static GAsyncQueue *log_queue;
static gint log_waiting;            /* atomic: lines queued, not yet written */
static gint log_dropped;            /* atomic: lines dropped since the last report */

typedef enum
{
	LOG_JOB_FILE,     /* a line for the log file */
	LOG_JOB_STDERR,   /* a line for stderr */
	LOG_JOB_OPEN,     /* (re)open the file at @text (NULL or "": close it) */
	LOG_JOB_BARRIER   /* wake whoever waits */
} LogJobKind;

typedef struct
{
	GMutex    mutex;
	GCond     cond;
	gboolean  done;
	GError   *error;  /* an OPEN's outcome, for a caller that waits */
} LogBarrier;

typedef struct
{
	LogJobKind  kind;
	gchar      *text;
	LogBarrier *barrier;  /* (nullable) a caller waiting for this job */
} LogJob;

static gboolean open_file(const gchar *configured, GError **error);

static void
write_all(
	gint         fd,
	const gchar *text,
	gsize        len
){
	gsize done;

	for (done = 0; fd >= 0 && done < len;)
	{
		ssize_t n = write(fd, text + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		done += (gsize)n;
	}
}

static gpointer
log_thread(
	gpointer data
){
	/* the queue it serves comes as its argument: the thread starts before
	 * queue() publishes log_queue, so reading the global here could see
	 * NULL (a crash at start-up, now and then) */
	GAsyncQueue *jobs = data;

	for (;;)
	{
		LogJob *job = g_async_queue_pop(jobs);
		GError *error = NULL;
		gint dropped;

		switch (job->kind)
		{
		case LOG_JOB_FILE:
		case LOG_JOB_STDERR:
			g_atomic_int_dec_and_test(&log_waiting);
			dropped = g_atomic_int_exchange(&log_dropped, 0);
			if (dropped > 0 && job->kind == LOG_JOB_FILE)
			{
				g_autofree gchar *note = lattice_log_format_line("lattice", G_LOG_LEVEL_WARNING, NULL,
				                                                  g_get_real_time());
				g_autofree gchar *line = g_strdup_printf("%.*s%d log lines were dropped (too many at once)\n",
				                                          (int)(strlen(note) - 1), note, dropped);

				write_all(log_fd, line, strlen(line));
			}
			write_all(job->kind == LOG_JOB_FILE ? log_fd : STDERR_FILENO, job->text, strlen(job->text));
			break;
		case LOG_JOB_OPEN:
			if (!open_file(job->text, &error))
			{
				if (job->barrier != NULL)
					job->barrier->error = g_steal_pointer(&error);
				else
					g_printerr("lattice: %s\n", error->message);
				g_clear_error(&error);
			}
			break;
		case LOG_JOB_BARRIER:
			break;
		}
		if (job->barrier != NULL)
		{
			g_mutex_lock(&job->barrier->mutex);
			job->barrier->done = TRUE;
			g_cond_signal(&job->barrier->cond);
			g_mutex_unlock(&job->barrier->mutex);
		}
		g_free(job->text);
		g_free(job);
	}
	return NULL;
}

/* the queue and its thread, made once */
static GAsyncQueue *
queue(void)
{
	if (g_once_init_enter_pointer(&log_queue))
	{
		GAsyncQueue *made = g_async_queue_new();
		GThread *thread;

		thread = g_thread_new("lattice-log", log_thread, made);
		g_thread_unref(thread);
		g_once_init_leave_pointer(&log_queue, made);
	}
	return log_queue;
}

/* a job for the thread; a line past the cap is dropped and counted */
static void
push(
	LogJobKind   kind,
	gchar       *text,
	LogBarrier  *barrier
){
	LogJob *job;

	if ((kind == LOG_JOB_FILE || kind == LOG_JOB_STDERR) && barrier == NULL)
	{
		if (g_atomic_int_add(&log_waiting, 1) >= LOG_QUEUE_MAX)
		{
			g_atomic_int_dec_and_test(&log_waiting);
			g_atomic_int_inc(&log_dropped);
			g_free(text);
			return;
		}
	}
	job = g_new0(LogJob, 1);
	job->kind = kind;
	job->text = text;
	job->barrier = barrier;
	g_async_queue_push(queue(), job);
}

/* a job, then wait for the thread to have done it; its error, if any */
static gboolean
push_and_wait(
	LogJobKind   kind,
	gchar       *text,
	GError     **error
){
	LogBarrier barrier;

	g_mutex_init(&barrier.mutex);
	g_cond_init(&barrier.cond);
	barrier.done = FALSE;
	barrier.error = NULL;
	push(kind, text, &barrier);
	g_mutex_lock(&barrier.mutex);
	while (!barrier.done)
		g_cond_wait(&barrier.cond, &barrier.mutex);
	g_mutex_unlock(&barrier.mutex);
	g_mutex_clear(&barrier.mutex);
	g_cond_clear(&barrier.cond);
	if (barrier.error != NULL)
	{
		g_propagate_error(error, barrier.error);
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_log_flush:
 *
 * Waits until every line logged so far is written.  This blocks: for
 * tests, and the exit path once the main loop ended.
 */
void
lattice_log_flush(void)
{
	push_and_wait(LOG_JOB_BARRIER, NULL, NULL);
}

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
 * Queues one message for the log file (when logging.file is set and the
 * level is enabled); the logger thread writes it, never the caller.  The
 * writer does this itself; a frontend with its own log handler (the
 * terminal, which shows messages on its status line) calls it so the file
 * still gets them.
 */
void
lattice_log_write(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message
){
	gboolean file_on;

	if (!lattice_log_level_enabled(level))
		return;
	g_mutex_lock(&log_lock);
	file_on = log_file_on;
	g_mutex_unlock(&log_lock);
	if (!file_on)
		return;
	push(LOG_JOB_FILE, lattice_log_format_line(domain, level, message, g_get_real_time()), NULL);
}

#ifdef __ANDROID__
/* what GTK's runtime had set: it writes to the system log */
static GLogFunc log_system_handler;

static void
lattice_log_handler(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	if (!lattice_log_level_enabled(level))
		return;
	lattice_log_write(domain, level, message);
	/* the process is about to end: everything before it first */
	if ((level & (G_LOG_FLAG_FATAL | G_LOG_LEVEL_ERROR)) != 0)
		lattice_log_flush();
	log_system_handler(domain, level, message, user_data);
}
#else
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
	if (!to_stderr)
		return G_LOG_WRITER_HANDLED;
	/* the process is about to end: everything before it, then this, now */
	if ((level & (G_LOG_FLAG_FATAL | G_LOG_LEVEL_ERROR)) != 0)
	{
		lattice_log_flush();
		return g_log_writer_standard_streams(level, fields, n_fields, user_data);
	}
	{
		g_autofree gchar *text = g_log_writer_format_fields(level, fields, n_fields,
		                                                     g_log_writer_supports_color(STDERR_FILENO));

		push(LOG_JOB_STDERR, g_strconcat(text, "\n", NULL), NULL);
	}
	return G_LOG_WRITER_HANDLED;
}
#endif

/* Closes the log file.  The logger thread only. */
static void
close_file(void)
{
	if (log_fd >= 0)
		close(log_fd);
	log_fd = -1;
}

/* (Re)opens logging.file, closing the old one (a new one that cannot be
 * opened closes the old one too: never the wrong file).  The logger
 * thread only: it makes the folder, opens and checks the file. */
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
	close_file();
	log_fd = fd;
	return TRUE;
}

/* Reads logging.level and logging.file; the file is opened by the logger
 * thread (waited for when @wait: start-up, before any main loop runs). */
static gboolean
apply_config(
	LatticeConfig  *config,
	gboolean        wait,
	GError        **error
){
	g_autofree gchar *level = lattice_config_get_string(config, "logging.level");
	gchar *file = lattice_config_get_string(config, "logging.file");
	gint threshold;

	threshold = g_strcmp0(level, "error") == 0 ? RANK_ERROR
	          : g_strcmp0(level, "info") == 0 ? RANK_INFO
	          : g_strcmp0(level, "debug") == 0 ? RANK_DEBUG : RANK_WARNING;
	g_mutex_lock(&log_lock);
	log_threshold = threshold;
	log_file_on = file != NULL && *file != '\0';
	g_mutex_unlock(&log_lock);
	if (wait)
		return push_and_wait(LOG_JOB_OPEN, file, error);
	push(LOG_JOB_OPEN, file, NULL);
	return TRUE;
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
	/* the logger thread opens the file; it reports a failure itself */
	if (!apply_config(config, FALSE, &error))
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
#ifdef __ANDROID__
		log_system_handler = g_log_set_default_handler(lattice_log_handler, NULL);
#else
		g_log_set_writer_func(lattice_log_writer, NULL, NULL);
#endif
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
	return apply_config(config, TRUE, error);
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
 * Writes what is queued, closes the log file and stops following the
 * configuration (the writer stays: GLib cannot uninstall it).  Waits for
 * the logger thread: call it once the main loop ended.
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
	log_file_on = FALSE;
	g_mutex_unlock(&log_lock);
	/* what was queued is written, then the file closed */
	push_and_wait(LOG_JOB_OPEN, NULL, NULL);
}
