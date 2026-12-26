/* lattice-export.c - exporting a room's history: org, JSON, HTML or text
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_room_export_async() writes what the client holds of a room's
 * history (the loaded timeline; frontends load older history first if
 * the user wants more) to one file:
 *
 *   org    a heading per day, a heading per message ("HH:MM Sender"), a
 *          property drawer (event id, sender, ISO 8601 time, kind), the
 *          body verbatim in an example block, attachments as links
 *   JSON   {"warning", "room", "events": [...]}: each event as received
 *          from the server, the decrypted event under "decrypted" when
 *          matrix-glib decrypted it (offline rooms get a synthesized,
 *          flagged event)
 *   HTML   one page, inline CSS, a Content-Security-Policy that forbids
 *          every remote resource, message HTML through the allowlist
 *          sanitizer, everything else escaped
 *   text   one line per message: "YYYY-MM-DD HH:MM Sender: text", a line
 *          break inside a message shown as a sign
 *
 * Every string in a timeline came from a stranger and is escaped for the
 * format it lands in.  Org is the subtle one: a body is a hostile org
 * document (headings, `#+` keywords, drawers, `[[shell:...]]` /
 * `[[elisp:...]]` links, inline `src_sh{}` blocks).  Bodies therefore go
 * into `#+begin_example` blocks with org's own comma escaping, so nothing
 * inside is markup or a link; one-line values (titles, names, property
 * values) lose their control characters and get a zero-width space (org's
 * documented escape character) inside every link, macro, target and
 * inline-code opener.  In the text format the line is the structure, so a
 * message never ends one: everything an editor may break a line at becomes
 * the sign, and the other control characters (terminal escapes) and the
 * bidi overrides, which reorder a line as it is shown, are removed.
 *
 * The export is plaintext.  For an end-to-end encrypted room the library
 * refuses with %LATTICE_ERROR_NEEDS_CONFIRMATION until the frontend has
 * asked the user and set LatticeExportOptions:confirmed (the same shape as
 * the unverified-session send gate).  Files are written atomically, mode
 * 0600; media (opt-in) goes into a sibling directory, mode 0700, each file
 * 0600, named by lattice (an index and a sanitized name), never by the
 * sender.  Media is downloaded through the account (authenticated,
 * encrypted attachments decrypted and checked) or the demo source.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <stdio.h>
#include <string.h>
#include <glib/gstdio.h>

/* Bytes of a sanitized attachment name (before the index prefix). */
#define EXPORT_MAX_NAME (80)

/* Bytes of an org/HTML one-line value kept (display names, titles). */
#define EXPORT_MAX_LINE (512)

/* ── LatticeExportFormat ─────────────────────────────────────────────── */

GType
lattice_export_format_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_EXPORT_FORMAT_ORG, "LATTICE_EXPORT_FORMAT_ORG", "org" },
		{ LATTICE_EXPORT_FORMAT_JSON, "LATTICE_EXPORT_FORMAT_JSON", "json" },
		{ LATTICE_EXPORT_FORMAT_HTML, "LATTICE_EXPORT_FORMAT_HTML", "html" },
		{ LATTICE_EXPORT_FORMAT_TEXT, "LATTICE_EXPORT_FORMAT_TEXT", "text" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeExportFormat"), values));
	return type_id;
}

/**
 * lattice_export_format_get_extension:
 * @format: a #LatticeExportFormat
 *
 * Returns: (transfer none): the file extension, without the dot ("org",
 *   "json", "html", "txt")
 */
const gchar *
lattice_export_format_get_extension(
	LatticeExportFormat format
){
	switch (format)
	{
	case LATTICE_EXPORT_FORMAT_JSON:
		return "json";
	case LATTICE_EXPORT_FORMAT_HTML:
		return "html";
	case LATTICE_EXPORT_FORMAT_TEXT:
		return "txt";
	case LATTICE_EXPORT_FORMAT_ORG:
	default:
		return "org";
	}
}

/**
 * lattice_export_format_from_string:
 * @name: (nullable): "org", "json", "html" or "text" (any case; "htm" and
 *   "txt" too); %NULL or empty means org
 * @format: (out): the format
 *
 * Parses a format name as typed in `/export`.
 *
 * Returns: %TRUE if @name names a format
 */
gboolean
lattice_export_format_from_string(
	const gchar         *name,
	LatticeExportFormat *format
){
	g_return_val_if_fail(format != NULL, FALSE);
	*format = LATTICE_EXPORT_FORMAT_ORG;
	if (name == NULL || *name == '\0' || g_ascii_strcasecmp(name, "org") == 0)
		return TRUE;
	if (g_ascii_strcasecmp(name, "json") == 0)
	{
		*format = LATTICE_EXPORT_FORMAT_JSON;
		return TRUE;
	}
	if (g_ascii_strcasecmp(name, "html") == 0 || g_ascii_strcasecmp(name, "htm") == 0)
	{
		*format = LATTICE_EXPORT_FORMAT_HTML;
		return TRUE;
	}
	if (g_ascii_strcasecmp(name, "text") == 0 || g_ascii_strcasecmp(name, "txt") == 0)
	{
		*format = LATTICE_EXPORT_FORMAT_TEXT;
		return TRUE;
	}
	return FALSE;
}

/* ── LatticeExportOptions ────────────────────────────────────────────── */

/**
 * LatticeExportOptions:
 *
 * What an export covers.  Defaults: the whole loaded history, state
 * events included, no media, not confirmed.
 */
struct _LatticeExportOptions
{
	GObject  parent_instance;

	gint64   since_ms;
	gint64   until_ms;
	gboolean include_media;
	gboolean include_state;
	gboolean confirmed;
};

G_DEFINE_FINAL_TYPE(LatticeExportOptions, lattice_export_options, G_TYPE_OBJECT)

enum
{
	OPT_PROP_0,
	OPT_PROP_SINCE,
	OPT_PROP_UNTIL,
	OPT_PROP_INCLUDE_MEDIA,
	OPT_PROP_INCLUDE_STATE,
	OPT_PROP_CONFIRMED,
	OPT_N_PROPS
};

static GParamSpec *opt_props[OPT_N_PROPS];

static void
lattice_export_options_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeExportOptions *self = LATTICE_EXPORT_OPTIONS(object);

	switch (prop_id)
	{
	case OPT_PROP_SINCE:
		g_value_set_int64(value, self->since_ms);
		break;
	case OPT_PROP_UNTIL:
		g_value_set_int64(value, self->until_ms);
		break;
	case OPT_PROP_INCLUDE_MEDIA:
		g_value_set_boolean(value, self->include_media);
		break;
	case OPT_PROP_INCLUDE_STATE:
		g_value_set_boolean(value, self->include_state);
		break;
	case OPT_PROP_CONFIRMED:
		g_value_set_boolean(value, self->confirmed);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
lattice_export_options_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeExportOptions *self = LATTICE_EXPORT_OPTIONS(object);

	switch (prop_id)
	{
	case OPT_PROP_SINCE:
		self->since_ms = g_value_get_int64(value);
		break;
	case OPT_PROP_UNTIL:
		self->until_ms = g_value_get_int64(value);
		break;
	case OPT_PROP_INCLUDE_MEDIA:
		self->include_media = g_value_get_boolean(value);
		break;
	case OPT_PROP_INCLUDE_STATE:
		self->include_state = g_value_get_boolean(value);
		break;
	case OPT_PROP_CONFIRMED:
		self->confirmed = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
lattice_export_options_class_init(
	LatticeExportOptionsClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = lattice_export_options_get_property;
	object_class->set_property = lattice_export_options_set_property;

	/**
	 * LatticeExportOptions:since:
	 *
	 * Oldest event exported, in milliseconds since the epoch (inclusive);
	 * 0 for no lower bound.
	 */
	opt_props[OPT_PROP_SINCE] = g_param_spec_int64("since", NULL, NULL, 0, G_MAXINT64, 0,
	                                               G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeExportOptions:until:
	 *
	 * Events from this time on are left out, in milliseconds since the
	 * epoch (exclusive); 0 for no upper bound.
	 */
	opt_props[OPT_PROP_UNTIL] = g_param_spec_int64("until", NULL, NULL, 0, G_MAXINT64, 0,
	                                               G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeExportOptions:include-media:
	 *
	 * Download attachments (decrypted) into a directory beside the export
	 * (lattice_room_export_media_dir()).  Off by default.
	 */
	opt_props[OPT_PROP_INCLUDE_MEDIA] = g_param_spec_boolean("include-media", NULL, NULL, FALSE,
	                                                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeExportOptions:include-state:
	 *
	 * Export state events (joins, renames, encryption turned on).  On by
	 * default.
	 */
	opt_props[OPT_PROP_INCLUDE_STATE] = g_param_spec_boolean("include-state", NULL, NULL, TRUE,
	                                                         G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeExportOptions:confirmed:
	 *
	 * The user agreed to write an end-to-end encrypted room's messages to
	 * a plaintext file.  Set it only after asking (see
	 * lattice_room_export_needs_confirmation()).
	 */
	opt_props[OPT_PROP_CONFIRMED] = g_param_spec_boolean("confirmed", NULL, NULL, FALSE,
	                                                     G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, OPT_N_PROPS, opt_props);
}

static void
lattice_export_options_init(
	LatticeExportOptions *self
){
	self->include_state = TRUE;
}

/**
 * lattice_export_options_new:
 *
 * Returns: (transfer full): options with the defaults
 */
LatticeExportOptions *
lattice_export_options_new(void)
{
	return g_object_new(LATTICE_TYPE_EXPORT_OPTIONS, NULL);
}

/**
 * lattice_export_options_get_since:
 * @self: a #LatticeExportOptions
 *
 * Returns: the lower time bound in ms (0: none)
 */
gint64
lattice_export_options_get_since(
	LatticeExportOptions *self
){
	g_return_val_if_fail(LATTICE_IS_EXPORT_OPTIONS(self), 0);
	return self->since_ms;
}

/**
 * lattice_export_options_set_since:
 * @self: a #LatticeExportOptions
 * @since_ms: the oldest timestamp exported, in ms (0: no bound)
 */
void
lattice_export_options_set_since(
	LatticeExportOptions *self,
	gint64                since_ms
){
	g_return_if_fail(LATTICE_IS_EXPORT_OPTIONS(self));
	g_object_set(self, "since", MAX(since_ms, (gint64)0), NULL);
}

/**
 * lattice_export_options_get_until:
 * @self: a #LatticeExportOptions
 *
 * Returns: the upper time bound in ms, exclusive (0: none)
 */
gint64
lattice_export_options_get_until(
	LatticeExportOptions *self
){
	g_return_val_if_fail(LATTICE_IS_EXPORT_OPTIONS(self), 0);
	return self->until_ms;
}

/**
 * lattice_export_options_set_until:
 * @self: a #LatticeExportOptions
 * @until_ms: the first timestamp left out, in ms (0: no bound)
 */
void
lattice_export_options_set_until(
	LatticeExportOptions *self,
	gint64                until_ms
){
	g_return_if_fail(LATTICE_IS_EXPORT_OPTIONS(self));
	g_object_set(self, "until", MAX(until_ms, (gint64)0), NULL);
}

/**
 * lattice_export_options_get_include_media:
 * @self: a #LatticeExportOptions
 *
 * Returns: whether attachments are downloaded beside the export
 */
gboolean
lattice_export_options_get_include_media(
	LatticeExportOptions *self
){
	g_return_val_if_fail(LATTICE_IS_EXPORT_OPTIONS(self), FALSE);
	return self->include_media;
}

/**
 * lattice_export_options_set_include_media:
 * @self: a #LatticeExportOptions
 * @include_media: download attachments
 */
void
lattice_export_options_set_include_media(
	LatticeExportOptions *self,
	gboolean              include_media
){
	g_return_if_fail(LATTICE_IS_EXPORT_OPTIONS(self));
	g_object_set(self, "include-media", include_media, NULL);
}

/**
 * lattice_export_options_get_include_state:
 * @self: a #LatticeExportOptions
 *
 * Returns: whether state events are exported
 */
gboolean
lattice_export_options_get_include_state(
	LatticeExportOptions *self
){
	g_return_val_if_fail(LATTICE_IS_EXPORT_OPTIONS(self), TRUE);
	return self->include_state;
}

/**
 * lattice_export_options_set_include_state:
 * @self: a #LatticeExportOptions
 * @include_state: export state events
 */
void
lattice_export_options_set_include_state(
	LatticeExportOptions *self,
	gboolean              include_state
){
	g_return_if_fail(LATTICE_IS_EXPORT_OPTIONS(self));
	g_object_set(self, "include-state", include_state, NULL);
}

/**
 * lattice_export_options_get_confirmed:
 * @self: a #LatticeExportOptions
 *
 * Returns: whether the user agreed to a plaintext export of an encrypted
 *   room
 */
gboolean
lattice_export_options_get_confirmed(
	LatticeExportOptions *self
){
	g_return_val_if_fail(LATTICE_IS_EXPORT_OPTIONS(self), FALSE);
	return self->confirmed;
}

/**
 * lattice_export_options_set_confirmed:
 * @self: a #LatticeExportOptions
 * @confirmed: the user agreed (after the frontend asked)
 */
void
lattice_export_options_set_confirmed(
	LatticeExportOptions *self,
	gboolean              confirmed
){
	g_return_if_fail(LATTICE_IS_EXPORT_OPTIONS(self));
	g_object_set(self, "confirmed", confirmed, NULL);
}

/* Local midnight of a YYYY-MM-DD date, in ms; -1 if it is not one. */
static gint64
parse_day(
	const gchar *text,
	gint         add_days
){
	g_autoptr(GDateTime) dt = NULL;
	g_autoptr(GDateTime) moved = NULL;
	gint y;
	gint m;
	gint d;
	gchar tail;

	if (text == NULL || sscanf(text, "%4d-%2d-%2d%c", &y, &m, &d, &tail) != 3)
		return -1;
	dt = g_date_time_new_local(y, m, d, 0, 0, 0);
	if (dt == NULL)
		return -1;
	moved = g_date_time_add_days(dt, add_days);
	if (moved == NULL)
		return -1;
	return g_date_time_to_unix(moved) * 1000;
}

/**
 * lattice_export_parse_arguments:
 * @arguments: (nullable): what followed `/export`
 * @format: (out): the format (org unless one is named)
 * @path: (out) (transfer full) (nullable): the path typed, or %NULL for
 *   "choose one" (lattice_room_export_suggest_filename())
 * @error: return location for a #GError
 *
 * Parses `/export [org|json|html|text] [PATH] [--media] [--no-state]
 * [--days N] [--since YYYY-MM-DD] [--until YYYY-MM-DD]` (quotes group a
 * path with spaces; nothing is expanded but a leading `~/`, later).  The
 * plaintext confirmation is never an argument: the frontend asks.
 *
 * Returns: (transfer full) (nullable): the options, or %NULL with
 *   %LATTICE_ERROR_INVALID
 */
LatticeExportOptions *
lattice_export_parse_arguments(
	const gchar          *arguments,
	LatticeExportFormat  *format,
	gchar               **path,
	GError              **error
){
	g_autoptr(LatticeExportOptions) options = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *trimmed = NULL;
	gint argc = 0;
	gint i;
	gboolean have_format = FALSE;

	g_return_val_if_fail(format != NULL, NULL);
	g_return_val_if_fail(path != NULL, NULL);
	*format = LATTICE_EXPORT_FORMAT_ORG;
	*path = NULL;
	options = lattice_export_options_new();
	trimmed = g_strstrip(g_strdup(arguments != NULL ? arguments : ""));
	if (*trimmed == '\0')
		return g_steal_pointer(&options);
	if (!g_utf8_validate(arguments, -1, NULL) || strlen(arguments) > 4096 ||
	    !g_shell_parse_argv(arguments, &argc, &argv, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/export: cannot read the arguments");
		return NULL;
	}
	for (i = 0; i < argc; i++)
	{
		const gchar *a = argv[i];
		gint64 v;

		if (strcmp(a, "--media") == 0)
			options->include_media = TRUE;
		else if (strcmp(a, "--no-state") == 0)
			options->include_state = FALSE;
		else if (strcmp(a, "--days") == 0 || strcmp(a, "--since") == 0 || strcmp(a, "--until") == 0)
		{
			gchar *end = NULL;

			if (i + 1 >= argc)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/export: %s needs a value", a);
				return NULL;
			}
			if (strcmp(a, "--days") == 0)
			{
				gint64 days = g_ascii_strtoll(argv[i + 1], &end, 10);

				if (end == argv[i + 1] || *end != '\0' || days < 1 || days > 36500)
				{
					g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
					                    "/export: --days takes a number of days (1-36500)");
					return NULL;
				}
				options->since_ms = g_get_real_time() / 1000 - days * 86400 * 1000;
			}
			else
			{
				/* --until names the last day included */
				v = parse_day(argv[i + 1], strcmp(a, "--until") == 0 ? 1 : 0);
				if (v < 0)
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
					            "/export: %s takes a date (YYYY-MM-DD)", a);
					return NULL;
				}
				if (strcmp(a, "--since") == 0)
					options->since_ms = v;
				else
					options->until_ms = v;
			}
			i++;
		}
		else if (g_str_has_prefix(a, "--"))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/export: unknown option %s", a);
			return NULL;
		}
		else if (!have_format && *path == NULL && lattice_export_format_from_string(a, format))
			have_format = TRUE;
		else if (*path == NULL)
			*path = g_strdup(a);
		else
		{
			g_clear_pointer(path, g_free);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/export: more than one path");
			return NULL;
		}
	}
	if (options->since_ms > 0 && options->until_ms > 0 && options->until_ms <= options->since_ms)
	{
		g_clear_pointer(path, g_free);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/export: the range is empty");
		return NULL;
	}
	return g_steal_pointer(&options);
}

/* ── records: plain data copied from the timeline ────────────────────── */

typedef struct
{
	gchar                   *event_id;
	gchar                   *sender;
	gchar                   *sender_name;
	gint64                   timestamp_ms;
	LatticeTimelineItemKind  kind;
	gchar                   *body;
	gchar                   *formatted_body;
	gchar                   *reply_to;
	gboolean                 edited;
	gboolean                 encrypted;
	LatticeVerification      verification;
	gchar                   *media_mxc;      /* what is written */
	gchar                   *media_address;  /* what is downloaded */
	gchar                   *media_mimetype;
	gchar                   *media_filename;  /* the attachment's name (the body may be a caption) */
	guint64                  media_size;
	gchar                   *raw_json;        /* JSON only: the event as received */
	gchar                   *decrypted_json;  /* JSON only: the decrypted event */
	gchar                   *media_file;      /* relative path, once downloaded */
	gchar                   *media_error;     /* why it was not */
} ExportRecord;

static void
export_record_free(
	gpointer data
){
	ExportRecord *r = data;

	g_free(r->event_id);
	g_free(r->sender);
	g_free(r->sender_name);
	g_free(r->body);
	g_free(r->media_filename);
	g_free(r->formatted_body);
	g_free(r->reply_to);
	g_free(r->media_mxc);
	g_free(r->media_address);
	g_free(r->media_mimetype);
	g_free(r->raw_json);
	g_free(r->decrypted_json);
	g_free(r->media_file);
	g_free(r->media_error);
	g_free(r);
}

/* Valid UTF-8 copy of an untrusted string (NULL stays NULL). */
static gchar *
valid_dup(
	const gchar *s
){
	return (s != NULL) ? g_utf8_make_valid(s, -1) : NULL;
}

/* ── one export in flight ────────────────────────────────────────────── */

typedef struct
{
	LatticeExportFormat  format;
	gchar               *path;
	gchar               *media_dir;      /* absolute, or NULL without media */
	gchar               *media_rel;      /* its basename, for links */
	gboolean             include_media;
	gchar               *room_id;
	gchar               *room_name;
	gboolean             encrypted;
	GPtrArray           *records;        /* ExportRecord */
	guint                next_media;
	LatticeAccount      *account;        /* ref, or NULL */
	LatticeDemoSource   *demo;           /* ref, or NULL */
	gchar               *monospace;
} ExportJob;

static void
export_job_free(
	gpointer data
){
	ExportJob *job = data;

	g_free(job->path);
	g_free(job->media_dir);
	g_free(job->media_rel);
	g_free(job->room_id);
	g_free(job->room_name);
	g_free(job->monospace);
	g_clear_pointer(&job->records, g_ptr_array_unref);
	g_clear_object(&job->account);
	g_clear_object(&job->demo);
	g_free(job);
}

/* ── escaping ────────────────────────────────────────────────────────── */

/*
 * one_line:
 *
 * An untrusted string as one line of plain text: valid UTF-8, every
 * control character (newlines included) a space, trimmed, capped.
 */
static gchar *
one_line(
	const gchar *s
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (s == NULL)
		return g_strdup("");
	valid = g_utf8_make_valid(s, -1);
	out = g_string_new(NULL);
	for (p = valid; *p != '\0' && out->len < EXPORT_MAX_LINE; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) || c == 0x2028 || c == 0x2029)
			g_string_append_c(out, ' ');
		else
			g_string_append_unichar(out, c);
	}
	return g_strstrip(g_string_free(out, FALSE));
}

/* Org's escape character: a zero-width space. */
#define ORG_ZWSP "\xe2\x80\x8b"

/*
 * org_inline:
 *
 * A one-line untrusted value for an org heading, keyword or property:
 * one_line(), then a zero-width space inside every opener org would act
 * on: links "[[", their ends "]]", macros "{{{", targets "<<", inline
 * source/call blocks "src_" / "call_", and a leading "#+" or ":" (keyword,
 * drawer).  The two link forms that need no brackets are broken too: an
 * angle link "<type:path>" (after its "<", when a letter follows) and the
 * plain links whose following runs something, "shell:" and "elisp:"
 * (before the colon, so org no longer reads a link type there).  A sender
 * named `<elisp:(...)>` would otherwise put a link that evaluates code
 * into every heading of theirs.  Nothing is removed, so the text still
 * reads the same.
 */
static gchar *
org_inline(
	const gchar *s
){
	g_autofree gchar *line = NULL;
	GString *out;
	const gchar *p;

	line = one_line(s);
	out = g_string_new(NULL);
	if (line[0] == '#' || line[0] == ':')
		g_string_append(out, ORG_ZWSP);
	for (p = line; *p != '\0'; p++)
	{
		/* "shell:" -> "shell<ZWSP>:" (and "elisp:"), whatever precedes it */
		if (p[0] == ':' && out->len >= 5 &&
		    (g_ascii_strncasecmp(out->str + out->len - 5, "shell", 5) == 0 ||
		     g_ascii_strncasecmp(out->str + out->len - 5, "elisp", 5) == 0))
			g_string_append(out, ORG_ZWSP);
		g_string_append_c(out, *p);
		if ((p[0] == '[' && p[1] == '[') || (p[0] == ']' && p[1] == ']') || (p[0] == '{' && p[1] == '{') ||
		    (p[0] == '<' && p[1] == '<') || (p[0] == '@' && p[1] == '@') ||
		    (p[0] == '<' && g_ascii_isalpha(p[1])))
			g_string_append(out, ORG_ZWSP);
		else if ((strncmp(p, "src", 3) == 0 && p[3] == '_') || (strncmp(p, "call", 4) == 0 && p[4] == '_'))
		{
			/* "src_" -> "src<ZWSP>_" */
			g_string_append_len(out, p + 1, (p[0] == 's') ? 2 : 3);
			p += (p[0] == 's') ? 2 : 3;
			g_string_append(out, ORG_ZWSP);
		}
	}
	return g_string_free(out, FALSE);
}

/*
 * org_example:
 *
 * An untrusted body as the inside of a #+begin_example block: valid
 * UTF-8, control characters other than tab and newline dropped (a
 * carriage return ends a line), and org's comma escape on every line that
 * starts (after blanks) with "*" or "#+" (or an already escaped ",*" /
 * ",#+"), so neither a heading nor "#+end_example" can end the block.
 * The text is cleaned before it is split: what decides about the escape
 * is exactly what is written, never a line that a character dropped
 * later still hides.
 */
static void
org_example(
	GString     *out,
	const gchar *body
){
	g_autofree gchar *valid = NULL;
	g_autoptr(GString) clean = NULL;
	gchar **lines;
	const gchar *b;
	guint i;

	valid = g_utf8_make_valid(body != NULL ? body : "", -1);
	clean = g_string_sized_new(strlen(valid));
	for (b = valid; *b != '\0'; b = g_utf8_next_char(b))
	{
		gunichar ch = g_utf8_get_char(b);

		if (ch == '\r')
		{
			/* "\r\n" is one line's end, a lone "\r" is one too */
			if (b[1] != '\n')
				g_string_append_c(clean, '\n');
		}
		else if ((ch >= 0x20 && ch != 0x7f && !(ch >= 0x80 && ch < 0xa0)) || ch == '\t' || ch == '\n')
			g_string_append_unichar(clean, ch);
	}
	lines = g_strsplit(clean->str, "\n", -1);
	g_string_append(out, "#+begin_example\n");
	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *p = lines[i];
		const gchar *q;
		const gchar *c;

		/* a trailing newline is not an extra empty line */
		if (lines[i + 1] == NULL && *p == '\0' && i > 0)
			break;
		q = p;
		while (*q == ' ' || *q == '\t')
			q++;
		c = q;
		while (*c == ',')
			c++;
		g_string_append_len(out, p, q - p);
		if (*c == '*' || (c[0] == '#' && c[1] == '+'))
			g_string_append_c(out, ',');
		g_string_append(out, q);
		g_string_append_c(out, '\n');
	}
	g_string_append(out, "#+end_example\n");
	g_strfreev(lines);
}

/* An mxc:// address with only safe characters, else NULL. */
static gboolean
safe_mxc(
	const gchar *mxc
){
	const gchar *p;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || strlen(mxc) > 255)
		return FALSE;
	for (p = mxc + 6; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_' && *p != ':' && *p != '/')
			return FALSE;
	return TRUE;
}

/*
 * org_link_path:
 *
 * A relative path as the target of an org link: brackets and backslashes
 * escaped with a backslash (org 9.3 link syntax), control characters
 * dropped.  The directory part is the user's own file name, the rest is
 * lattice's.
 */
static gchar *
org_link_path(
	const gchar *path
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = path; *p != '\0'; p++)
	{
		if ((guchar)*p < 0x20 || *p == 0x7f)
			continue;
		if (*p == '[' || *p == ']' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	return g_string_free(out, FALSE);
}

/* HTML text: valid UTF-8, escaped, control characters dropped. */
static void
html_text(
	GString     *out,
	const gchar *s,
	gboolean     newlines_as_br
){
	g_autofree gchar *valid = NULL;
	const gchar *p;

	if (s == NULL)
		return;
	valid = g_utf8_make_valid(s, -1);
	for (p = valid; *p != '\0'; p++)
	{
		guchar ch = (guchar)*p;

		switch (ch)
		{
		case '<':
			g_string_append(out, "&lt;");
			break;
		case '>':
			g_string_append(out, "&gt;");
			break;
		case '&':
			g_string_append(out, "&amp;");
			break;
		case '"':
			g_string_append(out, "&quot;");
			break;
		case '\'':
			g_string_append(out, "&#39;");
			break;
		case '\n':
			g_string_append(out, newlines_as_br ? "<br>\n" : " ");
			break;
		default:
			if ((ch < 0x20 && ch != '\t') || ch == 0x7f)
				break;
			g_string_append_c(out, (gchar)ch);
			break;
		}
	}
}

/* The four-digit index of an attachment name, in @buffer. */
static const gchar *
base_index(
	guint  index,
	gchar *buffer
){
	g_snprintf(buffer, 16, "%04u", index);
	return buffer;
}

/*
 * safe_file_name:
 *
 * A file name lattice chooses for an attachment: "NNNN-" plus the
 * sender's name reduced to [A-Za-z0-9._-] (no leading dot, capped),
 * so it can never leave the media directory or hide.
 */
static gchar *
safe_file_name(
	guint        index,
	const gchar *name
){
	GString *out;
	const gchar *p;
	gchar buffer[16];
	g_autofree gchar *base = NULL;

	base = (name != NULL && *name != '\0') ? g_path_get_basename(name) : g_strdup("attachment");
	out = g_string_new(NULL);
	for (p = base; *p != '\0' && out->len < EXPORT_MAX_NAME; p++)
	{
		if (g_ascii_isalnum(*p) || *p == '-' || *p == '_' || (*p == '.' && out->len > 0))
			g_string_append_c(out, *p);
		else if (out->len > 0 && out->str[out->len - 1] != '_')
			g_string_append_c(out, '_');
	}
	if (out->len == 0)
		g_string_append(out, "attachment");
	g_string_prepend(out, "-");
	g_string_prepend(out, base_index(index, buffer));
	return g_string_free(out, FALSE);
}

/* ── time ────────────────────────────────────────────────────────────── */

static GDateTime *
local_time(
	gint64 ms
){
	GDateTime *dt = g_date_time_new_from_unix_local(ms / 1000);

	return (dt != NULL) ? dt : g_date_time_new_from_unix_utc(0);
}

static const gchar *
kind_name(
	LatticeTimelineItemKind kind
){
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:
		return "text";
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		return "notice";
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
		return "emote";
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		return "image";
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		return "file";
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		return "audio";
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		return "video";
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
		return "sticker";
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
		return "state";
	case LATTICE_TIMELINE_ITEM_KIND_REDACTED:
		return "redacted";
	case LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE:
		return "undecryptable";
	case LATTICE_TIMELINE_ITEM_KIND_CALL:
		return "call";
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
		return "poll";
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		return "location";
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		return "game";
	default:
		return "other";
	}
}

static const gchar *
kind_msgtype(
	LatticeTimelineItemKind kind
){
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		return "m.notice";
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
		return "m.emote";
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		return "m.image";
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		return "m.file";
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		return "m.audio";
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		return "m.video";
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		return "m.location";
	default:
		return "m.text";
	}
}

#define PLAINTEXT_WARNING \
	"This file holds the plaintext of an end-to-end encrypted Matrix room. Anyone who can read it can read " \
	"the conversation: store it encrypted, and delete it when it is no longer needed."

#define EXPORT_NOTE \
	"This file is a plaintext copy of a Matrix room's history as lattice held it."

/* ── org ─────────────────────────────────────────────────────────────── */

static void
render_org(
	ExportJob *job,
	GString   *out
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *now_iso = g_date_time_format_iso8601(now);
	g_autofree gchar *title = org_inline(job->room_name);
	g_autofree gchar *room_id = org_inline(job->room_id);
	g_autofree gchar *last_day = NULL;
	guint i;

	g_string_append_printf(out, "#+title: %s\n", title);
	g_string_append_printf(out, "#+description: Matrix chat export of %s (lattice %s)\n", room_id,
	                       lattice_get_version());
	g_string_append(out, "#+authors: lattice\n");
	g_string_append(out, "#+categories: matrix chat-export\n");
	g_string_append_printf(out, "#+created: %s\n#+updated: %s\n#+version: 1\n", now_iso, now_iso);
	g_string_append(out, "#+startup: overview\n\n");
	g_string_append_printf(out, "# %s\n", EXPORT_NOTE);
	if (job->encrypted)
		g_string_append_printf(out, "# WARNING: %s\n", PLAINTEXT_WARNING);
	g_string_append(out, "\n");

	for (i = 0; i < job->records->len; i++)
	{
		ExportRecord *r = g_ptr_array_index(job->records, i);
		g_autoptr(GDateTime) dt = local_time(r->timestamp_ms);
		g_autofree gchar *day = g_date_time_format(dt, "%Y-%m-%d %A");
		g_autofree gchar *hm = g_date_time_format(dt, "%H:%M");
		g_autofree gchar *iso = g_date_time_format_iso8601(dt);
		g_autofree gchar *name = org_inline(r->sender_name != NULL && *r->sender_name != '\0' ? r->sender_name
		                                                                                   : r->sender);
		g_autofree gchar *sender = org_inline(r->sender);
		g_autofree gchar *event_id = org_inline(r->event_id);

		/* a heading per day */
		if (g_strcmp0(day, last_day) != 0)
		{
			g_string_append_printf(out, "* %s\n", day);
			g_free(last_day);
			last_day = g_steal_pointer(&day);
		}
		g_string_append_printf(out, "** %s %s\n", hm, name);
		g_string_append(out, ":PROPERTIES:\n");
		g_string_append_printf(out, ":EVENT_ID: %s\n:SENDER: %s\n:TIME: %s\n:KIND: %s\n", event_id, sender, iso,
		                       kind_name(r->kind));
		if (r->encrypted)
			g_string_append_printf(out, ":ENCRYPTED: t\n:SENDER_VERIFICATION: %s\n",
			                       lattice_verification_describe(r->verification));
		if (r->edited)
			g_string_append(out, ":EDITED: t\n");
		if (r->reply_to != NULL)
		{
			g_autofree gchar *reply = org_inline(r->reply_to);

			g_string_append_printf(out, ":REPLY_TO: %s\n", reply);
		}
		g_string_append(out, ":END:\n");
		org_example(out, r->body);

		/* attachments: a file: link lattice named, or the mxc address */
		if (r->media_mxc != NULL)
		{
			g_autofree gchar *label = org_inline(r->media_filename != NULL ? r->media_filename : "attachment");
			gchar *b;

			/* a link description cannot hold brackets */
			for (b = label; *b != '\0'; b++)
				if (*b == '[' || *b == ']')
					*b = (*b == '[') ? '(' : ')';
			if (r->media_file != NULL)
			{
				g_autofree gchar *target = org_link_path(r->media_file);

				g_string_append_printf(out, "- Attachment: [[file:%s][%s]]\n", target, label);
			}
			else if (safe_mxc(r->media_mxc))
				g_string_append_printf(out, "- Attachment: %s =%s=\n", label, r->media_mxc);
			else
				g_string_append_printf(out, "- Attachment: %s\n", label);
		}
	}
}

/* ── text ────────────────────────────────────────────────────────────── */

/* What a line break inside a message is shown as. */
#define TEXT_LINE_BREAK " \xe2\x86\xb5 "

/* Whether @c is something an editor or a terminal may break a line at. */
static gboolean
breaks_line(
	gunichar c
){
	return (c >= 0x0a && c <= 0x0d) || c == 0x85 || c == 0x2028 || c == 0x2029;
}

/*
 * text_line:
 *
 * An untrusted string as part of one line of the text format: valid
 * UTF-8, every run of line breaks (with the blanks around it)
 * TEXT_LINE_BREAK, tabs spaces, every other control character and the
 * bidi overrides and isolates dropped.  Nothing is cut short: the export
 * is searched for what it holds.
 */
static void
text_line(
	GString     *out,
	const gchar *s
){
	g_autofree gchar *valid = NULL;
	const gchar *p;
	gsize start = out->len;
	gboolean pending = FALSE;

	if (s == NULL)
		return;
	valid = g_utf8_make_valid(s, -1);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (breaks_line(c))
		{
			pending = TRUE;
			continue;
		}
		if (c == '\t')
			c = ' ';
		if (c < 0x20 || (c >= 0x7f && c < 0xa0) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069))
			continue;
		/* blanks at the start and after a break say nothing */
		if (c == ' ' && (pending || out->len == start))
			continue;
		if (pending)
		{
			while (out->len > start && out->str[out->len - 1] == ' ')
				g_string_truncate(out, out->len - 1);
			if (out->len > start)
				g_string_append(out, TEXT_LINE_BREAK);
			pending = FALSE;
		}
		g_string_append_unichar(out, c);
	}
	while (out->len > start && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
}

/* A colon, or a character drawn like one: after a name it reads as the
 * start of that person's message. */
static gboolean
text_has_colon(
	const gchar *text
){
	static const gunichar colons[] = {
		':', 0xff1a /* fullwidth */, 0x2236 /* ratio */, 0xa789 /* modifier colon */,
		0xfe13 /* vertical */, 0xfe55 /* small */, 0x02d0 /* triangular */, 0x0589 /* Armenian */,
		0x05c3 /* Hebrew sof pasuq */, 0x16ec /* runic */, 0x1803 /* Mongolian */, 0x205a /* two dots */,
		0x2e2c /* squared four dots */, 0xa4fd /* Lisu */,
	};
	const gchar *p;
	guint i;

	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		for (i = 0; i < G_N_ELEMENTS(colons); i++)
			if (c == colons[i])
				return TRUE;
	}
	return FALSE;
}

/*
 * text_sender:
 *
 * Who a message is from: the name the room shows, which matrix-glib has
 * already told apart from other members' names.  A name that would read
 * as the start of somebody else's message ("Alice: I agree", also with a
 * look-alike colon such as U+FF1A) or as a row of the room's own ("* ...")
 * is followed by the sender's id.
 */
static void
text_sender(
	GString            *out,
	const ExportRecord *r
){
	gsize start = out->len;
	gboolean odd;

	text_line(out, r->sender_name);
	if (out->len == start)
	{
		text_line(out, r->sender);
		return;
	}
	odd = out->str[start] == '*' || text_has_colon(out->str + start);
	if (odd && g_strcmp0(out->str + start, r->sender) != 0)
	{
		g_string_append(out, " (");
		text_line(out, r->sender);
		g_string_append_c(out, ')');
	}
}

/*
 * render_text:
 *
 * One line per message.  The lines that are lattice's own start with "#";
 * a message's with its date, so neither can be taken for the other.
 */
static void
render_text(
	ExportJob *job,
	GString   *out
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *today = g_date_time_format(now, "%Y-%m-%d %H:%M");
	guint i;

	g_string_append(out, "# ");
	text_line(out, job->room_name);
	g_string_append_printf(out, "\n# %s Saved %s.\n", EXPORT_NOTE, today);
	if (job->encrypted)
		g_string_append_printf(out, "# WARNING: %s\n", PLAINTEXT_WARNING);
	g_string_append(out, "\n");

	for (i = 0; i < job->records->len; i++)
	{
		ExportRecord *r = g_ptr_array_index(job->records, i);
		g_autoptr(GDateTime) dt = local_time(r->timestamp_ms);
		g_autofree gchar *when = g_date_time_format(dt, "%Y-%m-%d %H:%M");

		g_string_append_printf(out, "%s ", when);
		/* "Alice changed the topic": the text already says who */
		if (r->kind == LATTICE_TIMELINE_ITEM_KIND_STATE || r->kind == LATTICE_TIMELINE_ITEM_KIND_CALL)
		{
			g_string_append(out, "* ");
			text_line(out, r->body);
			g_string_append_c(out, '\n');
			continue;
		}
		text_sender(out, r);
		g_string_append(out, ": ");
		if (r->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			g_string_append(out, "[deleted]");
		else if (r->kind == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
			g_string_append(out, "[could not be decrypted on this computer]");
		else
		{
			if (r->media_mxc != NULL)
			{
				g_string_append_printf(out, "[%s", kind_name(r->kind));
				if (r->media_filename != NULL && *r->media_filename != '\0')
				{
					g_string_append(out, ": ");
					text_line(out, r->media_filename);
				}
				if (r->media_file != NULL)
				{
					g_string_append(out, ", saved as ");
					text_line(out, r->media_file);
				}
				g_string_append_c(out, ']');
			}
			/* a caption, or the message; an attachment's bare name once */
			if (r->media_mxc == NULL)
				text_line(out, r->body);
			else if (r->body != NULL && *r->body != '\0' && g_strcmp0(r->body, r->media_filename) != 0)
			{
				g_string_append_c(out, ' ');
				text_line(out, r->body);
			}
		}
		g_string_append_c(out, '\n');
	}
}

/* ── HTML ────────────────────────────────────────────────────────────── */

static const gchar html_css[] =
	"body{font-family:system-ui,sans-serif;max-width:52em;margin:2em auto;padding:0 1em;color:#1e1e2e;"
	"background:#fafafa;line-height:1.45}"
	"header{border-bottom:1px solid #ccc;margin-bottom:1em}"
	"h1{font-size:1.5em;margin:.2em 0}h2{font-size:1.1em;margin-top:1.6em;color:#555}"
	".meta{color:#666;font-size:.9em}"
	".warning{background:#fdecea;border:1px solid #e0a0a0;padding:.6em;border-radius:4px}"
	"article{margin:.6em 0;padding:.3em .6em;border-left:3px solid #ddd}"
	"article.state{color:#666;font-style:italic;border-left-color:#eee}"
	".head{font-size:.85em;color:#555}.sender{font-weight:bold;color:#1e1e2e}"
	".body{white-space:normal;overflow-wrap:anywhere}"
	"pre,code{font-family:monospace;background:#eee;border-radius:3px}"
	"pre{padding:.5em;overflow-x:auto}blockquote{border-left:3px solid #ccc;margin:0;padding-left:.8em}"
	"img{max-width:100%;height:auto}.badge{font-size:.8em;color:#a33}";

static void
render_html(
	ExportJob *job,
	GString   *out
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *now_iso = g_date_time_format_iso8601(now);
	g_autofree gchar *name = one_line(job->room_name);
	g_autofree gchar *last_day = NULL;
	guint i;

	/* no remote resource of any kind: images only from beside the file */
	g_string_append(out, "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n");
	g_string_append(out, "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; "
	                     "style-src 'unsafe-inline'; img-src 'self'; media-src 'self'; form-action 'none'; "
	                     "base-uri 'none'\">\n");
	g_string_append(out, "<meta name=\"referrer\" content=\"no-referrer\">\n<title>");
	html_text(out, name, FALSE);
	g_string_append_printf(out, "</title>\n<style>%s</style>\n</head>\n<body>\n<header>\n<h1>", html_css);
	html_text(out, name, FALSE);
	g_string_append(out, "</h1>\n<p class=\"meta\">");
	html_text(out, job->room_id, FALSE);
	g_string_append(out, " &middot; exported ");
	html_text(out, now_iso, FALSE);
	g_string_append_printf(out, " by lattice %s</p>\n<p class=\"meta\">%s</p>\n", lattice_get_version(), EXPORT_NOTE);
	if (job->encrypted)
		g_string_append_printf(out, "<p class=\"warning\">%s</p>\n", PLAINTEXT_WARNING);
	g_string_append(out, "</header>\n<main>\n");

	for (i = 0; i < job->records->len; i++)
	{
		ExportRecord *r = g_ptr_array_index(job->records, i);
		g_autoptr(GDateTime) dt = local_time(r->timestamp_ms);
		g_autofree gchar *day = g_date_time_format(dt, "%Y-%m-%d %A");
		g_autofree gchar *hm = g_date_time_format(dt, "%H:%M");
		g_autofree gchar *iso = g_date_time_format_iso8601(dt);
		g_autofree gchar *sender_name = one_line(r->sender_name != NULL && *r->sender_name != '\0'
		                                          ? r->sender_name : r->sender);

		if (g_strcmp0(day, last_day) != 0)
		{
			if (last_day != NULL)
				g_string_append(out, "</section>\n");
			g_string_append(out, "<section>\n<h2>");
			html_text(out, day, FALSE);
			g_string_append(out, "</h2>\n");
			g_free(last_day);
			last_day = g_steal_pointer(&day);
		}
		g_string_append_printf(out, "<article class=\"%s\" id=\"m%u\">\n<div class=\"head\"><time datetime=\"",
		                       kind_name(r->kind), i);
		html_text(out, iso, FALSE);
		g_string_append(out, "\">");
		html_text(out, hm, FALSE);
		g_string_append(out, "</time> <span class=\"sender\" title=\"");
		html_text(out, r->sender, FALSE);
		g_string_append(out, "\">");
		html_text(out, sender_name, FALSE);
		g_string_append(out, "</span>");
		if (r->edited)
			g_string_append(out, " <span class=\"meta\">(edited)</span>");
		if (r->encrypted && r->verification != LATTICE_VERIFICATION_VERIFIED &&
		    r->verification != LATTICE_VERIFICATION_NONE)
		{
			g_string_append(out, " <span class=\"badge\">");
			html_text(out, lattice_verification_describe(r->verification), FALSE);
			g_string_append(out, "</span>");
		}
		g_string_append(out, "</div>\n<div class=\"body\">");

		/* formatted bodies only through the allowlist sanitizer */
		if (r->formatted_body != NULL && *r->formatted_body != '\0')
		{
			g_autoptr(LatticeRichText) rich = lattice_html_sanitize(r->formatted_body, -1, job->monospace);

			g_string_append(out, lattice_rich_text_get_display_html(rich));
		}
		else
			html_text(out, r->body, TRUE);
		g_string_append(out, "</div>\n");

		if (r->media_mxc != NULL)
		{
			g_string_append(out, "<div class=\"attachment\">");
			if (r->media_file != NULL)
			{
				/* the directory part comes from the user's file name: escaped */
				g_autofree gchar *href = g_uri_escape_string(r->media_file, "/", FALSE);

				if (r->kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || r->kind == LATTICE_TIMELINE_ITEM_KIND_STICKER)
				{
					g_string_append(out, "<img src=\"");
					html_text(out, href, FALSE);
					g_string_append(out, "\" alt=\"");
					html_text(out, r->media_filename, FALSE);
					g_string_append(out, "\"><br>");
				}
				g_string_append(out, "<a href=\"");
				html_text(out, href, FALSE);
				g_string_append(out, "\">");
				html_text(out, r->media_filename != NULL ? r->media_filename : "attachment", FALSE);
				g_string_append(out, "</a>");
			}
			else
			{
				g_string_append(out, "Attachment (not saved): ");
				html_text(out, r->media_filename != NULL ? r->media_filename : "attachment", FALSE);
				if (safe_mxc(r->media_mxc))
				{
					g_string_append(out, " <code>");
					html_text(out, r->media_mxc, FALSE);
					g_string_append(out, "</code>");
				}
			}
			g_string_append(out, "</div>\n");
		}
		g_string_append(out, "</article>\n");
	}
	if (last_day != NULL)
		g_string_append(out, "</section>\n");
	g_string_append(out, "</main>\n</body>\n</html>\n");
}

/* ── JSON ────────────────────────────────────────────────────────────── */

/* A Matrix-shaped event for a record that has no server JSON (offline). */
static JsonNode *
synthesize_event(
	ExportRecord *r
){
	g_autoptr(JsonBuilder) b = json_builder_new();

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "event_id");
	json_builder_add_string_value(b, r->event_id != NULL ? r->event_id : "");
	json_builder_set_member_name(b, "sender");
	json_builder_add_string_value(b, r->sender != NULL ? r->sender : "");
	json_builder_set_member_name(b, "origin_server_ts");
	json_builder_add_int_value(b, r->timestamp_ms);
	json_builder_set_member_name(b, "type");
	json_builder_add_string_value(b, r->kind == LATTICE_TIMELINE_ITEM_KIND_STATE ? "lattice.state"
	                                 : r->kind == LATTICE_TIMELINE_ITEM_KIND_STICKER ? "m.sticker"
	                                 : "m.room.message");
	json_builder_set_member_name(b, "content");
	json_builder_begin_object(b);
	if (r->kind != LATTICE_TIMELINE_ITEM_KIND_STATE && r->kind != LATTICE_TIMELINE_ITEM_KIND_STICKER)
	{
		json_builder_set_member_name(b, "msgtype");
		json_builder_add_string_value(b, kind_msgtype(r->kind));
	}
	json_builder_set_member_name(b, "body");
	json_builder_add_string_value(b, r->body != NULL ? r->body : "");
	if (r->formatted_body != NULL)
	{
		json_builder_set_member_name(b, "format");
		json_builder_add_string_value(b, "org.matrix.custom.html");
		json_builder_set_member_name(b, "formatted_body");
		json_builder_add_string_value(b, r->formatted_body);
	}
	if (r->media_mxc != NULL)
	{
		/* a caption's file name (spec v1.10): the body alone was the name */
		if (r->media_filename != NULL && g_strcmp0(r->media_filename, r->body) != 0)
		{
			json_builder_set_member_name(b, "filename");
			json_builder_add_string_value(b, r->media_filename);
		}
		json_builder_set_member_name(b, "url");
		json_builder_add_string_value(b, r->media_mxc);
		json_builder_set_member_name(b, "info");
		json_builder_begin_object(b);
		if (r->media_mimetype != NULL)
		{
			json_builder_set_member_name(b, "mimetype");
			json_builder_add_string_value(b, r->media_mimetype);
		}
		json_builder_set_member_name(b, "size");
		json_builder_add_int_value(b, (gint64)MIN(r->media_size, (guint64)G_MAXINT64));
		json_builder_end_object(b);
	}
	json_builder_end_object(b);
	json_builder_set_member_name(b, "lattice_synthesized");
	json_builder_add_boolean_value(b, TRUE);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}

/* @json parsed as an object, or NULL. */
static JsonNode *
parse_object(
	const gchar *json
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	if (json == NULL)
		return NULL;
	parser = json_parser_new_immutable();
	if (!json_parser_load_from_data(parser, json, -1, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return NULL;
	return json_node_copy(root);
}

static void
render_json(
	ExportJob *job,
	GString   *out
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *now_iso = g_date_time_format_iso8601(now);
	g_autofree gchar *text = NULL;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "warning");
	json_builder_add_string_value(b, job->encrypted ? PLAINTEXT_WARNING : EXPORT_NOTE);
	json_builder_set_member_name(b, "format");
	json_builder_add_string_value(b, "lattice-chat-export");
	json_builder_set_member_name(b, "version");
	json_builder_add_int_value(b, 1);
	json_builder_set_member_name(b, "exported_at");
	json_builder_add_string_value(b, now_iso);
	json_builder_set_member_name(b, "generator");
	json_builder_add_string_value(b, lattice_get_version());
	json_builder_set_member_name(b, "room");
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "room_id");
	json_builder_add_string_value(b, job->room_id);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, job->room_name);
	json_builder_set_member_name(b, "encrypted");
	json_builder_add_boolean_value(b, job->encrypted);
	json_builder_end_object(b);

	json_builder_set_member_name(b, "events");
	json_builder_begin_array(b);
	for (i = 0; i < job->records->len; i++)
	{
		ExportRecord *r = g_ptr_array_index(job->records, i);
		JsonNode *event;
		JsonObject *obj;

		event = parse_object(r->raw_json);
		if (event == NULL)
			event = synthesize_event(r);
		obj = json_node_get_object(event);
		if (r->decrypted_json != NULL)
		{
			JsonNode *decrypted = parse_object(r->decrypted_json);

			if (decrypted != NULL)
				json_object_set_member(obj, "decrypted", decrypted);
		}
		if (r->media_file != NULL)
			json_object_set_string_member(obj, "lattice_media_file", r->media_file);
		json_builder_add_value(b, event);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);

	root = json_builder_get_root(b);
	json_generator_set_root(gen, root);
	json_generator_set_pretty(gen, TRUE);
	text = json_generator_to_data(gen, NULL);
	g_string_append(out, text);
	g_string_append_c(out, '\n');
}

/* ── the worker: render and write ────────────────────────────────────── */

static void
export_write_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	ExportJob *job = task_data;
	g_autoptr(GString) out = g_string_new(NULL);
	GError *error = NULL;

	switch (job->format)
	{
	case LATTICE_EXPORT_FORMAT_JSON:
		render_json(job, out);
		break;
	case LATTICE_EXPORT_FORMAT_HTML:
		render_html(job, out);
		break;
	case LATTICE_EXPORT_FORMAT_TEXT:
		render_text(job, out);
		break;
	case LATTICE_EXPORT_FORMAT_ORG:
	default:
		render_org(job, out);
		break;
	}
	if (g_task_return_error_if_cancelled(task))
		return;
	if (!lattice_file_write_atomic(job->path, out->str, (gssize)out->len, 0600, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	/* an existing file keeps its mode through the rename: make sure */
	if (g_chmod(job->path, 0600) != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot restrict %s to its owner",
		                        job->path);
		return;
	}
	g_task_return_int(task, (gssize)job->records->len);
}

/* ── media, one attachment at a time ─────────────────────────────────── */

static void export_next_media(GTask *task);

/* a written attachment: recorded, then the walk goes on */
typedef struct
{
	GTask        *task;
	ExportRecord *record;
	gchar        *rel;
} MediaWrite;

static void
on_media_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	MediaWrite *w = user_data;
	ExportJob *job = g_task_get_task_data(w->task);
	g_autoptr(GError) error = NULL;

	(void)source;
	if (lattice_file_write_finish(result, &error))
		w->record->media_file = g_steal_pointer(&w->rel);
	else
		w->record->media_error = g_strdup("could not be written");
	job->next_media++;
	export_next_media(w->task);
	g_free(w->rel);
	g_free(w);
}

/*
 * save_media:
 *
 * One attachment into the media folder, written on lattice's I/O thread;
 * the walk goes on (export_next_media()) when it is on disk.
 */
static void
save_media(
	GTask        *task,
	ExportRecord *r,
	guint         index,
	GBytes       *bytes
){
	ExportJob *job = g_task_get_task_data(task);
	g_autofree gchar *name = NULL;
	g_autofree gchar *full = NULL;
	MediaWrite *w;

	if ((gint64)g_bytes_get_size(bytes) > LATTICE_EXPORT_MAX_MEDIA_BYTES)
	{
		r->media_error = g_strdup("too large");
		job->next_media++;
		export_next_media(task);
		return;
	}
	name = safe_file_name(index, r->media_filename);
	full = g_build_filename(job->media_dir, name, NULL);
	w = g_new0(MediaWrite, 1);
	w->task = task;
	w->record = r;
	w->rel = g_strdup_printf("%s/%s", job->media_rel, name);
	lattice_file_write_async(full, bytes, 0600, NULL, on_media_written, w);
}

static void
on_media_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	ExportJob *job = g_task_get_task_data(task);
	ExportRecord *r = g_ptr_array_index(job->records, job->next_media);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_account_download_media_finish(LATTICE_ACCOUNT(source), result, NULL, &error);
	if (bytes != NULL)
	{
		save_media(task, r, job->next_media + 1, bytes);
		return;
	}
	r->media_error = g_strdup("could not be downloaded");
	job->next_media++;
	export_next_media(task);
}

/*
 * export_next_media:
 *
 * Walks the records from job->next_media, downloading each attachment
 * (sequentially: an export must not flood the homeserver), then hands
 * the rendering to a worker thread.
 */
static void
export_next_media(
	GTask *task
){
	ExportJob *job = g_task_get_task_data(task);

	if (g_task_return_error_if_cancelled(task))
	{
		g_object_unref(task);
		return;
	}
	while (job->include_media && job->next_media < job->records->len)
	{
		ExportRecord *r = g_ptr_array_index(job->records, job->next_media);

		if (r->media_mxc == NULL || !g_str_has_prefix(r->media_mxc, "mxc://"))
		{
			job->next_media++;
			continue;
		}
		if (r->media_size > (guint64)LATTICE_EXPORT_MAX_MEDIA_BYTES)
		{
			r->media_error = g_strdup("too large");
			job->next_media++;
			continue;
		}
		if (job->account != NULL)
		{
			lattice_account_download_media_async(job->account, r->media_address, 0, 0, g_task_get_cancellable(task),
			                                     on_media_downloaded, task);
			return;
		}
		if (job->demo != NULL)
		{
			g_autoptr(GBytes) bytes = lattice_demo_source_get_media(job->demo, r->media_mxc, NULL);

			if (bytes != NULL)
			{
				save_media(task, r, job->next_media + 1, bytes);
				return;
			}
			r->media_error = g_strdup("not available");
		}
		job->next_media++;
	}
	g_task_run_in_thread(task, export_write_thread);
	g_object_unref(task);
}

/* ── collecting ──────────────────────────────────────────────────────── */

/* The event as received and its decrypted form, from matrix-glib. */
static void
fill_raw_json(
	ExportRecord *r,
	MatrixRoom   *room
){
	MatrixTimeline *timeline;
	MatrixEvent *event;

	if (room == NULL || r->event_id == NULL)
		return;
	timeline = matrix_room_get_timeline(room);
	if (timeline == NULL)
		return;
	event = matrix_timeline_lookup_event(timeline, r->event_id);
	if (event == NULL)
		return;
	r->raw_json = matrix_event_to_json_string(event);
	if (MATRIX_IS_ENCRYPTED_EVENT(event))
	{
		MatrixEvent *decrypted = matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event));

		if (decrypted != NULL)
			r->decrypted_json = matrix_event_to_json_string(decrypted);
	}
}

/* Copies the exportable rows of @timeline into job->records. */
static void
collect(
	ExportJob            *job,
	LatticeTimelineModel *timeline,
	LatticeExportOptions *options,
	MatrixRoom           *mroom
){
	guint n;
	guint i;

	n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		LatticeTimelineItemKind kind;
		ExportRecord *r;
		gint64 ts;

		/* day dividers, the unread marker and warnings are not history;
		 * a local echo that never reached the server is not either */
		if (lattice_timeline_item_is_virtual(item) ||
		    lattice_timeline_item_get_send_state(item) != LATTICE_SEND_STATE_SENT ||
		    lattice_timeline_item_get_event_id(item) == NULL)
			continue;
		kind = lattice_timeline_item_get_kind(item);
		if (kind == LATTICE_TIMELINE_ITEM_KIND_STATE && !options->include_state)
			continue;
		ts = lattice_timeline_item_get_timestamp(item);
		if (options->since_ms > 0 && ts < options->since_ms)
			continue;
		if (options->until_ms > 0 && ts >= options->until_ms)
			continue;

		r = g_new0(ExportRecord, 1);
		r->event_id = valid_dup(lattice_timeline_item_get_event_id(item));
		r->sender = valid_dup(lattice_timeline_item_get_sender_id(item));
		r->sender_name = valid_dup(lattice_timeline_item_get_sender_name(item));
		r->timestamp_ms = ts;
		r->kind = kind;
		r->body = valid_dup(lattice_timeline_item_get_body(item));
		r->media_filename = valid_dup(lattice_timeline_item_get_media_filename(item));
		r->formatted_body = valid_dup(lattice_timeline_item_get_formatted_body(item));
		r->reply_to = valid_dup(lattice_timeline_item_get_reply_to(item));
		r->edited = lattice_timeline_item_get_edited(item);
		r->encrypted = lattice_timeline_item_get_encrypted(item);
		r->verification = lattice_timeline_item_get_verification(item);
		r->media_address = valid_dup(lattice_timeline_item_get_media_mxc(item));
		r->media_mxc = lattice_convert_media_uri(r->media_address);
		r->media_mimetype = valid_dup(lattice_timeline_item_get_media_mimetype(item));
		r->media_size = lattice_timeline_item_get_media_size(item);
		if (job->format == LATTICE_EXPORT_FORMAT_JSON)
			fill_raw_json(r, mroom);
		g_ptr_array_add(job->records, r);
	}
}

/* ── public entry points ─────────────────────────────────────────────── */

/**
 * lattice_room_export_needs_confirmation:
 * @room: a #LatticeRoom
 *
 * An export is plaintext; for an end-to-end encrypted room the frontend
 * must ask before exporting (and then set
 * LatticeExportOptions:confirmed).  lattice_room_export_async() refuses
 * with %LATTICE_ERROR_NEEDS_CONFIRMATION otherwise.
 *
 * Returns: whether exporting @room needs the user's confirmation
 */
gboolean
lattice_room_export_needs_confirmation(
	LatticeRoom *room
){
	g_return_val_if_fail(LATTICE_IS_ROOM(room), TRUE);
	/* a room whose details are still coming may be */
	return !lattice_room_get_ready(room) || lattice_room_get_encrypted(room);
}

/**
 * lattice_room_export_suggest_filename:
 * @room: a #LatticeRoom
 * @format: the export format
 *
 * A file name for the save dialog: the room's name reduced to safe
 * characters, today's date and the format's extension
 * ("Weekend_plans-2026-12-07.org").
 *
 * Returns: (transfer full): the file name (no directory)
 */
gchar *
lattice_room_export_suggest_filename(
	LatticeRoom         *room,
	LatticeExportFormat  format
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *date = g_date_time_format(now, "%Y-%m-%d");
	g_autofree gchar *safe = NULL;
	const gchar *name;
	GString *out;
	const gchar *p;

	g_return_val_if_fail(LATTICE_IS_ROOM(room), NULL);
	name = lattice_room_get_display_name(room);
	out = g_string_new(NULL);
	for (p = (name != NULL) ? name : ""; *p != '\0' && out->len < 60; p++)
	{
		if (g_ascii_isalnum(*p) || *p == '-')
			g_string_append_c(out, *p);
		else if (out->len > 0 && out->str[out->len - 1] != '_')
			g_string_append_c(out, '_');
	}
	while (out->len > 0 && out->str[out->len - 1] == '_')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0)
		g_string_append(out, "chat");
	safe = g_string_free(out, FALSE);
	return g_strdup_printf("%s-%s.%s", safe, date, lattice_export_format_get_extension(format));
}

/**
 * lattice_room_export_media_dir:
 * @path: an export file path
 *
 * Where an export with media saves its attachments: beside @path, named
 * after it without its extension plus "_files" ("chat.org" ->
 * "chat_files").
 *
 * Returns: (transfer full): the directory path
 */
gchar *
lattice_room_export_media_dir(
	const gchar *path
){
	g_autofree gchar *dir = NULL;
	g_autofree gchar *base = NULL;
	gchar *dot;

	g_return_val_if_fail(path != NULL, NULL);
	dir = g_path_get_dirname(path);
	base = g_path_get_basename(path);
	dot = strrchr(base, '.');
	if (dot != NULL && dot != base)
		*dot = '\0';
	{
		g_autofree gchar *name = g_strconcat(base, "_files", NULL);

		return g_build_filename(dir, name, NULL);
	}
}

/*
 * export_prepare_thread:
 *
 * The I/O thread: the export file is not a directory, and the media
 * directory (beside the file, private, never a symlink) exists.
 */
static void
export_prepare_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ExportJob *job = data;

	(void)source;
	(void)cancellable;
	if (g_file_test(job->path, G_FILE_TEST_IS_DIR))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "the export needs a file path (absolute, or starting with ~/)");
		return;
	}
	if (job->include_media)
	{
		if (g_file_test(job->media_dir, G_FILE_TEST_IS_SYMLINK) ||
		    (g_file_test(job->media_dir, G_FILE_TEST_EXISTS) && !g_file_test(job->media_dir, G_FILE_TEST_IS_DIR)))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                        "%s exists and is not a directory", job->media_dir);
			return;
		}
		if (g_mkdir_with_parents(job->media_dir, 0700) != 0)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot create %s", job->media_dir);
			return;
		}
		(void)g_chmod(job->media_dir, 0700);
	}
	g_task_return_boolean(task, TRUE);
}

static void
on_export_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	GError *error = NULL;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	export_next_media(task);
}

/* How many messages the daemon wrote. */
static gpointer
read_exported(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)error;
	g_object_set_data(G_OBJECT(task), "lattice-events",
	                  GUINT_TO_POINTER((guint)CLAMP(lattice_ipc_get_int(reply, "events", 0), 0, G_MAXINT)));
	return NULL;
}

static void
on_exported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	(void)source;
	if (g_task_propagate_boolean(G_TASK(result), &error))
		g_task_return_int(task, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(result), "lattice-events")));
	else
		g_task_return_error(task, error);
}

/**
 * lattice_room_export_async:
 * @room: a #LatticeRoom (of a signed-in account, or the demo)
 * @format: the file format
 * @path: where to write (`~/` is expanded; must end up absolute)
 * @options: (nullable): what to include; %NULL for the defaults
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_export_finish()
 * @user_data: data for @callback
 *
 * Writes the history the client holds of @room to @path, atomically and
 * mode 0600; with LatticeExportOptions:include-media, attachments are
 * downloaded (decrypted) into lattice_room_export_media_dir() (0700,
 * files 0600) and linked.  An attachment that cannot be fetched is
 * linked by its address instead and does not fail the export.
 *
 * Fails with %LATTICE_ERROR_NEEDS_CONFIRMATION for an end-to-end
 * encrypted room unless LatticeExportOptions:confirmed is set (the
 * message is the text to show the user), %LATTICE_ERROR_INVALID for a
 * relative path or one that is a directory, %LATTICE_ERROR_NOT_FOUND when
 * the room has no timeline, and %LATTICE_ERROR_IO when writing fails.
 */
void
lattice_room_export_async(
	LatticeRoom          *room,
	LatticeExportFormat   format,
	const gchar          *path,
	LatticeExportOptions *options,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(LatticeExportOptions) defaults = NULL;
	GTask *task;
	ExportJob *job;
	LatticeAccount *account;
	LatticeTimelineModel *timeline;
	g_autofree gchar *expanded = NULL;

	g_return_if_fail(LATTICE_IS_ROOM(room));
	g_return_if_fail(options == NULL || LATTICE_IS_EXPORT_OPTIONS(options));
	task = g_task_new(room, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_room_export_async);
	if (options == NULL)
		options = defaults = lattice_export_options_new();

	/* the plaintext gate comes first: nothing is read or written before */
	if (lattice_room_export_needs_confirmation(room) && !options->confirmed)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                        "This room is end-to-end encrypted. The export is a plaintext file: anyone who "
		                        "can read it can read the conversation. Export anyway?");
		g_object_unref(task);
		return;
	}
	if (format > LATTICE_EXPORT_FORMAT_TEXT)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "unknown export format");
		g_object_unref(task);
		return;
	}
	expanded = (path != NULL && *path != '\0') ? lattice_path_expand(path) : NULL;
	if (expanded == NULL || !g_path_is_absolute(expanded))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "the export needs a file path (absolute, or starting with ~/)");
		g_object_unref(task);
		return;
	}

	/* where the history lives: the account's timeline, or the demo's */
	account = lattice_room_get_account_internal(room);
	/* the daemon has more of it than a client: the events as they came */
	if (lattice_remote_ask_internal(account, room, lattice_room_export_async, read_exported, NULL, cancellable, on_exported,
	                                task, "room.export", "room", 's', lattice_room_get_room_id(room), "format", 's',
	                                lattice_export_format_get_extension(format), "path", 's', expanded, "since", 'i',
	                                options->since_ms, "until", 'i', options->until_ms, "media", 'b', options->include_media,
	                                "state", 'b', options->include_state, "confirmed", 'b', options->confirmed, NULL))
		return;
	if (account != NULL)
		timeline = lattice_account_get_timeline(account, lattice_room_get_room_id(room));
	else
		timeline = lattice_room_get_offline_timeline_internal(room);
	if (timeline == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "this room has no history to export");
		g_object_unref(task);
		return;
	}

	job = g_new0(ExportJob, 1);
	job->format = format;
	job->path = g_steal_pointer(&expanded);
	job->include_media = options->include_media;
	job->room_id = valid_dup(lattice_room_get_room_id(room));
	job->room_name = valid_dup(lattice_room_get_display_name(room));
	if (job->room_name == NULL)
		job->room_name = g_strdup(job->room_id != NULL ? job->room_id : "");
	if (job->room_id == NULL)
		job->room_id = g_strdup("");
	job->encrypted = lattice_room_get_encrypted(room);
	job->records = g_ptr_array_new_with_free_func(export_record_free);
	job->account = (account != NULL) ? g_object_ref(account) : NULL;
	if (account == NULL && lattice_room_get_offline_demo_internal(room) != NULL)
		job->demo = g_object_ref(lattice_room_get_offline_demo_internal(room));
	job->monospace = g_strdup("monospace");
	g_task_set_task_data(task, job, export_job_free);

	collect(job, timeline, options, lattice_room_get_matrix_room_internal(room));

	if (job->include_media)
	{
		g_autofree gchar *base = NULL;

		job->media_dir = lattice_room_export_media_dir(job->path);
		base = g_path_get_basename(job->media_dir);
		job->media_rel = g_steal_pointer(&base);
	}
	job->next_media = 0;
	/* the paths are checked (and the media folder made) on the I/O thread */
	{
		g_autoptr(GTask) prepare = g_task_new(NULL, cancellable, on_export_prepared, task);

		g_task_set_task_data(prepare, job, NULL);
		lattice_io_run_in_thread(prepare, export_prepare_thread);
	}
}

/**
 * lattice_room_export_finish:
 * @room: a #LatticeRoom
 * @result: the #GAsyncResult
 * @n_events: (out) (optional): how many events were written
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the file was written
 */
gboolean
lattice_room_export_finish(
	LatticeRoom   *room,
	GAsyncResult  *result,
	guint         *n_events,
	GError       **error
){
	gssize n;

	g_return_val_if_fail(LATTICE_IS_ROOM(room), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, room), FALSE);
	n = g_task_propagate_int(G_TASK(result), error);
	if (n < 0)
		return FALSE;
	if (n_events != NULL)
		*n_events = (guint)n;
	return TRUE;
}
