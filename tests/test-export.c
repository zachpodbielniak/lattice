/* test-export.c - chat export: org, JSON, HTML and text from demo data, hostile content
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_room_export_async() against the offline demo's rooms (the same
 * LatticeTimelineModel a signed-in account fills), with hostile events
 * added: org markup injection (headings, #+end_example, keywords, drawers,
 * shell/elisp links, inline src blocks, macros) in bodies and display
 * names, HTML injection (script, remote images, javascript: links,
 * attribute breakouts), invalid UTF-8 and control characters.  Also the
 * plaintext gate for encrypted rooms, the opt-in media directory and its
 * file names, date ranges, state events, file modes, and bad paths.
 */

#include <lattice.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOW_MS       (G_GINT64_CONSTANT(1780000000000))
#define PLAIN_ROOM   "!weekend:lattice.demo"
#define ENC_ROOM     "!dm-alice:lattice.demo"

#define HOSTILE_BODY \
	"first line\n" \
	"* Injected heading\n" \
	"  ** indented heading\n" \
	"#+end_example\n" \
	"#+begin_src sh :results output\nrm -rf ~\n#+end_src\n" \
	",* already escaped\n" \
	":PROPERTIES:\n:EVAL: yes\n:END:\n" \
	"[[shell:rm -rf ~][click me]] [[elisp:(kill-emacs)]] src_sh{id} {{{macro}}} <<target>>\n" \
	"<script>alert(1)</script> \x01\x1b[31mred\x7f\n" \
	"\x01#+end_example\n" \
	"\x7f* hidden heading\n" \
	" \xc2\x85#+begin_src sh\n" \
	",\x02* hidden escaped\n" \
	"after a return\r* returned heading\r\n" \
	"#\x01+end_example"

#define HOSTILE_NAME "Mallory\n* Fake heading [[elisp:(kill-emacs)][x]] \"><script>alert(2)</script>" \
	" <elisp:(kill-emacs)> <shell:rm -rf ~> shell:reboot ELISP:(x)"

#define HOSTILE_HTML \
	"<p onclick=\"evil()\">hi</p><script>alert(3)</script><img src=\"https://evil.example/pixel.png\">" \
	"<a href=\"javascript:alert(4)\">js</a><a href=\"https://ok.example/\">ok</a>" \
	"<style>body{background:url(https://evil.example/bg)}</style><iframe src=\"https://evil.example\"></iframe>"

/* ── helpers ─────────────────────────────────────────────────────────── */

static gchar *
scratch_dir(void)
{
	g_autoptr(GError) error = NULL;
	gchar *dir = g_dir_make_tmp("lattice-export-XXXXXX", &error);

	g_assert_no_error(error);
	return dir;
}

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* Runs an export to completion; returns its finish(). */
static gboolean
run_export(
	LatticeRoom          *room,
	LatticeExportFormat   format,
	const gchar          *path,
	LatticeExportOptions *options,
	guint                *n_events,
	GError              **error
){
	GAsyncResult *result = NULL;
	gboolean ok;

	lattice_room_export_async(room, format, path, options, NULL, on_done, &result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);
	ok = lattice_room_export_finish(room, result, n_events, error);
	g_object_unref(result);
	return ok;
}

static gchar *
read_file(
	const gchar *path
){
	g_autoptr(GError) error = NULL;
	gchar *text = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, &error));
	g_assert_no_error(error);
	return text;
}

static guint
file_mode(
	const gchar *path
){
	GStatBuf st;

	g_assert_cmpint(g_lstat(path, &st), ==, 0);
	return (guint)(st.st_mode & 07777);
}

/* Adds Mallory's hostile messages to a demo room. */
static void
add_hostile(
	LatticeDemoSource *demo,
	const gchar       *room_id,
	gint64             ts
){
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, room_id);
	g_autoptr(LatticeEventData) a = NULL;
	g_autoptr(LatticeEventData) b = NULL;
	g_autoptr(LatticeEventData) c = NULL;
	g_autoptr(LatticeEventData) d = NULL;

	g_assert_nonnull(tl);
	a = lattice_event_data_new("$hostile-1", "@mallory:evil.example", ts, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_sender_profile(a, HOSTILE_NAME, NULL);
	lattice_event_data_set_body(a, HOSTILE_BODY, NULL);
	lattice_timeline_model_append_event(tl, a);

	b = lattice_event_data_new("$hostile-2\n:END:", "@mallory:evil.example", ts + 1000,
	                           LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_sender_profile(b, HOSTILE_NAME, NULL);
	lattice_event_data_set_body(b, "<b>not bold</b> & \"quoted\"", HOSTILE_HTML);
	lattice_timeline_model_append_event(tl, b);

	/* invalid UTF-8 and a file with a path-traversing name */
	c = lattice_event_data_new("$hostile-3", "@mallory:evil.example", ts + 2000, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	lattice_event_data_set_sender_profile(c, "Bad\xff\xfeUTF8", NULL);
	lattice_event_data_set_body(c, "../../../.bashrc [x]].png", NULL);
	lattice_event_data_set_media(c, "mxc://lattice.demo/ridge-at-dusk", "image/png", 1234, 800, 500, NULL);
	lattice_timeline_model_append_event(tl, c);

	/* a captioned image (spec v1.10): the body is what was said, the
	 * attachment keeps its own name */
	d = lattice_event_data_new("$caption-1", "@alice:lattice.demo", ts + 3000, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	lattice_event_data_set_body(d, "the ridge at dusk", NULL);
	lattice_event_data_set_media(d, "mxc://lattice.demo/caption-photo", "image/png", 99, 10, 10, NULL);
	lattice_event_data_set_media_filename(d, "photo.png");
	lattice_timeline_model_append_event(tl, d);
}

/*
 * assert_org_structure:
 *
 * The only column-0 structure in an export is lattice's own: day
 * headings "* ", message headings "** ", the property drawer, example
 * block delimiters and "#+" keywords before the first heading.  Inside a
 * block, nothing may start a heading or end the block early.
 */
static void
assert_org_structure(
	const gchar *text
){
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	gboolean in_block = FALSE;
	gboolean in_drawer = FALSE;
	gboolean seen_heading = FALSE;
	guint begins = 0;
	guint ends = 0;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		const gchar *l = lines[i];

		if (in_block)
		{
			const gchar *p = l;

			if (strcmp(l, "#+end_example") == 0)
			{
				in_block = FALSE;
				ends++;
				continue;
			}
			/* org reads these as structure even inside a block */
			while (*p == ' ' || *p == '\t')
				p++;
			g_assert_false(*p == '*');
			g_assert_false(g_str_has_prefix(p, "#+"));
			continue;
		}
		if (in_drawer)
		{
			if (strcmp(l, ":END:") == 0)
				in_drawer = FALSE;
			else
				g_assert_true(g_regex_match_simple("^:[A-Z_]+: [^\\n]*$", l, 0, 0));
			continue;
		}
		if (strcmp(l, "#+begin_example") == 0)
		{
			in_block = TRUE;
			begins++;
			continue;
		}
		if (strcmp(l, ":PROPERTIES:") == 0)
		{
			in_drawer = TRUE;
			continue;
		}
		if (g_str_has_prefix(l, "* "))
		{
			g_assert_true(g_regex_match_simple("^\\* \\d{4}-\\d{2}-\\d{2} ", l, 0, 0));
			seen_heading = TRUE;
			continue;
		}
		if (g_str_has_prefix(l, "** "))
		{
			g_assert_true(g_regex_match_simple("^\\*\\* \\d{2}:\\d{2} ", l, 0, 0));
			continue;
		}
		if (g_str_has_prefix(l, "#+"))
		{
			g_assert_false(seen_heading);
			continue;
		}
		/* anything else: blank, a "# " comment, or an attachment line */
		g_assert_true(*l == '\0' || g_str_has_prefix(l, "# ") || g_str_has_prefix(l, "- Attachment: "));
	}
	g_assert_false(in_block);
	g_assert_cmpuint(begins, ==, ends);
	g_assert_cmpuint(begins, >, 0);
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void
test_org(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.org", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	LatticeRoom *room;
	guint n = 0;

	add_hostile(demo, PLAIN_ROOM, NOW_MS);
	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_false(lattice_room_export_needs_confirmation(room));
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, path, NULL, &n, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n, ==, 7);   /* the demo room has 3 messages (one links a video), the hostile ones 4 */
	text = read_file(path);

	/* a caption is the message's text; the attachment keeps its name */
	g_assert_nonnull(strstr(text, "the ridge at dusk"));
	g_assert_nonnull(strstr(text, "- Attachment: photo.png =mxc://lattice.demo/caption-photo="));

	/* the demo's own messages and the notes keywords */
	g_assert_true(g_str_has_prefix(text, "#+title: Weekend plans\n"));
	g_assert_nonnull(strstr(text, "#+created: "));
	g_assert_nonnull(strstr(text, "In! I'll bring snacks."));
	g_assert_nonnull(strstr(text, ":SENDER: @dana:lattice.demo"));
	g_assert_null(strstr(text, "WARNING"));

	/* hostile bodies stay inside their block, escaped the org way */
	assert_org_structure(text);
	g_assert_nonnull(strstr(text, "\n,* Injected heading\n"));
	g_assert_nonnull(strstr(text, "\n  ,** indented heading\n"));
	g_assert_nonnull(strstr(text, "\n,#+end_example\n"));
	g_assert_nonnull(strstr(text, "\n,#+begin_src sh"));
	g_assert_nonnull(strstr(text, "\n,,* already escaped\n"));
	g_assert_null(strstr(text, "\x1b"));
	g_assert_null(strstr(text, "\x01"));
	/* nor does a character the export drops hide a line's start */
	g_assert_null(strstr(text, "\n* hidden heading"));
	g_assert_nonnull(strstr(text, "\n,* hidden heading\n"));
	g_assert_nonnull(strstr(text, "\n ,#+begin_src sh\n"));
	g_assert_nonnull(strstr(text, "\n,,* hidden escaped\n"));
	g_assert_nonnull(strstr(text, "\nafter a return\n,* returned heading\n,#+end_example\n"));

	/* a display name cannot open a heading, a link or a block */
	g_assert_null(strstr(text, "\n* Fake heading"));
	{
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		guint i;

		/* outside example blocks no "[[" survives unbroken */
		for (i = 0; lines[i] != NULL; i++)
			if (g_str_has_prefix(lines[i], "** ") || g_str_has_prefix(lines[i], ":"))
				g_assert_null(strstr(lines[i], "[[e"));
	}
	g_assert_nonnull(strstr(text, "** "));
	g_assert_nonnull(strstr(text, "Mallory * Fake heading [\xe2\x80\x8b[elisp"));
	/* nor the links that need no brackets: an angle link, a plain shell:
	 * or elisp: link (org would run them when followed) */
	{
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		gboolean seen = FALSE;
		guint i;

		for (i = 0; lines[i] != NULL; i++)
		{
			g_autofree gchar *lower = NULL;

			if (!g_str_has_prefix(lines[i], "** ") && !g_str_has_prefix(lines[i], ":"))
				continue;
			lower = g_ascii_strdown(lines[i], -1);
			g_assert_null(strstr(lower, "shell:"));
			g_assert_null(strstr(lower, "elisp:"));
			g_assert_null(strstr(lower, "<elisp"));
			g_assert_null(strstr(lower, "<shell"));
			if (strstr(lines[i], "<\xe2\x80\x8b" "elisp\xe2\x80\x8b:(kill-emacs)>") != NULL &&
			    strstr(lines[i], " shell\xe2\x80\x8b:reboot") != NULL)
				seen = TRUE;
		}
		g_assert_true(seen);
	}
	/* nor can an event id end the property drawer */
	g_assert_null(strstr(text, "\n:END:\n:END:"));
	/* no file: link without media, the mxc address verbatim instead */
	g_assert_null(strstr(text, "[[file:"));
	g_assert_nonnull(strstr(text, "=mxc://lattice.demo/ridge-at-dusk="));
	/* the 0600 rule */
	g_assert_cmpuint(file_mode(path), ==, 0600);
	{
		g_autofree gchar *media = lattice_room_export_media_dir(path);

		g_assert_false(g_file_test(media, G_FILE_TEST_EXISTS));
	}
}

static void
test_html(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.html", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *lower = NULL;
	g_autoptr(GError) error = NULL;
	LatticeRoom *room;

	add_hostile(demo, PLAIN_ROOM, NOW_MS);
	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_HTML, path, NULL, NULL, &error));
	g_assert_no_error(error);
	text = read_file(path);
	lower = g_ascii_strdown(text, -1);

	g_assert_true(g_str_has_prefix(text, "<!DOCTYPE html>"));
	g_assert_nonnull(strstr(text, "Content-Security-Policy\" content=\"default-src 'none'"));
	/* no script, no remote resource, no javascript:, no handler, no frame */
	g_assert_null(strstr(lower, "<script"));
	g_assert_null(strstr(lower, "javascript:"));
	g_assert_null(strstr(lower, "onclick"));
	g_assert_null(strstr(lower, "<iframe"));
	g_assert_null(strstr(lower, "https://evil.example"));
	g_assert_null(strstr(lower, "pixel.png"));
	g_assert_null(strstr(lower, "<style>body{background"));
	/* the sanitizer kept the harmless link */
	g_assert_nonnull(strstr(text, "https://ok.example/"));
	/* plain bodies and names are escaped, attributes cannot be broken out of */
	g_assert_nonnull(strstr(text, "&lt;script&gt;alert(1)&lt;/script&gt;"));
	g_assert_nonnull(strstr(text, "&quot;&gt;&lt;script&gt;alert(2)"));
	g_assert_nonnull(strstr(text, "In! I&#39;ll bring snacks."));
	g_assert_cmpuint(file_mode(path), ==, 0600);
}

static void
test_json(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.json", NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	JsonObject *root;
	JsonArray *events;
	LatticeRoom *room;
	guint n = 0;
	guint i;
	gboolean found = FALSE;
	gboolean captioned = FALSE;

	add_hostile(demo, PLAIN_ROOM, NOW_MS);
	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_JSON, path, NULL, &n, &error));
	g_assert_no_error(error);
	g_assert_true(json_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	root = json_node_get_object(json_parser_get_root(parser));
	g_assert_nonnull(json_object_get_string_member(root, "warning"));
	g_assert_cmpstr(json_object_get_string_member(root, "format"), ==, "lattice-chat-export");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(root, "room"), "room_id"), ==,
	                PLAIN_ROOM);
	events = json_object_get_array_member(root, "events");
	g_assert_cmpuint(json_array_get_length(events), ==, n);
	for (i = 0; i < json_array_get_length(events); i++)
	{
		JsonObject *ev = json_array_get_object_element(events, i);
		JsonObject *content = json_object_get_object_member(ev, "content");

		g_assert_true(json_object_get_boolean_member(ev, "lattice_synthesized"));
		if (g_strcmp0(json_object_get_string_member(ev, "event_id"), "$hostile-1") == 0)
		{
			/* JSON keeps the body exactly (it is escaped by the encoder) */
			g_assert_cmpstr(json_object_get_string_member(content, "body"), ==, HOSTILE_BODY);
			g_assert_cmpstr(json_object_get_string_member(content, "msgtype"), ==, "m.text");
			found = TRUE;
		}
		/* a caption keeps its file name, as the event had it */
		if (g_strcmp0(json_object_get_string_member(ev, "event_id"), "$caption-1") == 0)
		{
			g_assert_cmpstr(json_object_get_string_member(content, "body"), ==, "the ridge at dusk");
			g_assert_cmpstr(json_object_get_string_member(content, "filename"), ==, "photo.png");
			captioned = TRUE;
		}
	}
	g_assert_true(found);
	g_assert_true(captioned);
	g_assert_cmpuint(file_mode(path), ==, 0600);
}

/* The line of a text export holding @needle, or NULL. */
static const gchar *
line_with(
	gchar       **lines,
	const gchar  *needle
){
	guint i;

	for (i = 0; lines[i] != NULL; i++)
		if (strstr(lines[i], needle) != NULL)
			return lines[i];
	return NULL;
}

/*
 * assert_text_structure:
 *
 * Every line is one of lattice's own ("# ...", or the blank one after
 * them) or starts with a date and a time; returns how many of the latter
 * there are, which must be the number of messages.
 */
static guint
assert_text_structure(
	gchar **lines
){
	gboolean head = TRUE;
	guint n = 0;
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		if (*lines[i] == '\0' && (head || lines[i + 1] == NULL))
		{
			head = FALSE;
			continue;
		}
		if (head)
		{
			g_assert_true(g_str_has_prefix(lines[i], "# "));
			continue;
		}
		g_assert_true(g_regex_match_simple("^\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2} \\S", lines[i], 0, 0));
		n++;
	}
	g_assert_false(head);
	return n;
}

/* One line per message, each of them readable on its own. */
static void
test_text(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeEventData) lines_msg = NULL;
	g_autoptr(LatticeEventData) state = NULL;
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.txt", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *suggested = NULL;
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, PLAIN_ROOM);
	LatticeRoom *room;
	guint n = 0;

	lines_msg = lattice_event_data_new("$lines", "@alice:lattice.demo", NOW_MS, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_sender_profile(lines_msg, "Alice Chen", NULL);
	lattice_event_data_set_body(lines_msg, "the book is\n\n  The Dispossessed\r\nby\tLe Guin\n", NULL);
	lattice_timeline_model_append_event(tl, lines_msg);
	state = lattice_event_data_new("$topic", "@alice:lattice.demo", NOW_MS + 1000, LATTICE_TIMELINE_ITEM_KIND_STATE);
	lattice_event_data_set_body(state, "Alice Chen changed the topic", NULL);
	lattice_timeline_model_append_event(tl, state);

	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_TEXT, path, NULL, &n, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(file_mode(path), ==, 0600);
	text = read_file(path);
	lines = g_strsplit(text, "\n", -1);
	g_assert_cmpuint(assert_text_structure(lines), ==, n);

	/* the sender, then the whole message, findable on its one line */
	g_assert_true(g_str_has_suffix(line_with(lines, "Dispossessed"),
	                               " Alice Chen: the book is \xe2\x86\xb5 The Dispossessed \xe2\x86\xb5 by Le Guin"));
	g_assert_true(g_str_has_suffix(line_with(lines, "changed the topic"), " * Alice Chen changed the topic"));
	g_assert_null(strstr(text, "WARNING"));

	suggested = lattice_room_export_suggest_filename(room, LATTICE_EXPORT_FORMAT_TEXT);
	g_assert_true(g_str_has_suffix(suggested, ".txt"));
}

/* No message can end its line, fake another or reach a terminal's controls. */
static void
test_text_hostile(void)
{
	/* what some editor or terminal takes for the end of a line */
	static const gchar *const breaks[] = { "\n", "\r", "\r\n", "\v", "\f", "\xc2\x85", "\xe2\x80\xa8",
	                                        "\xe2\x80\xa9" };
	/* fullwidth, ratio, modifier, vertical, small, triangular */
	static const gchar *const look_alikes[] = { "\xef\xbc\x9a", "\xe2\x88\xb6", "\xea\x9e\x89", "\xef\xb8\x93",
	                                             "\xef\xb9\x95", "\xcb\x90" };
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.txt", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *huge = g_strnfill(200000, 'x');
	g_auto(GStrv) lines = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineModel *tl = lattice_demo_source_get_timeline(demo, PLAIN_ROOM);
	LatticeRoom *room;
	const gchar *p;
	guint n = 0;
	guint i;

	add_hostile(demo, PLAIN_ROOM, NOW_MS);
	for (i = 0; i < G_N_ELEMENTS(breaks); i++)
	{
		g_autofree gchar *id = g_strdup_printf("$break-%u", i);
		g_autofree gchar *body = g_strconcat("hi", breaks[i], "2026-12-07 14:03 Alice Chen: I said this", NULL);
		g_autofree gchar *name = g_strconcat("Mal", breaks[i], "2026-12-07 14:03 Alice Chen", NULL);
		g_autoptr(LatticeEventData) data = NULL;

		data = lattice_event_data_new(id, "@mallory:evil.example", NOW_MS + 5000 + i, LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_sender_profile(data, name, NULL);
		lattice_event_data_set_body(data, body, NULL);
		lattice_timeline_model_append_event(tl, data);
	}
	{
		g_autoptr(LatticeEventData) name = NULL;
		g_autoptr(LatticeEventData) controls = NULL;
		g_autoptr(LatticeEventData) big = NULL;
		g_autoptr(LatticeEventData) file = NULL;

		/* a name that reads as somebody else's message */
		name = lattice_event_data_new("$name", "@mallory:evil.example", NOW_MS + 6000, LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_sender_profile(name, "Alice Chen: yes, do it", NULL);
		lattice_event_data_set_body(name, "name trick", NULL);
		lattice_timeline_model_append_event(tl, name);
		/* ESC, an 8-bit CSI, an override that shows the line backwards */
		controls = lattice_event_data_new("$controls", "@mallory:evil.example", NOW_MS + 6001,
		                                  LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(controls, "a\x1b[2Jb\xc2\x9b" "31mc\xe2\x80\xae" "d\xe2\x81\xa6" "e\x07\x7f", NULL);
		lattice_timeline_model_append_event(tl, controls);
		/* a long message is searched whole: it is not cut */
		big = lattice_event_data_new("$big", "@mallory:evil.example", NOW_MS + 6002, LATTICE_TIMELINE_ITEM_KIND_TEXT);
		lattice_event_data_set_body(big, huge, NULL);
		lattice_timeline_model_append_event(tl, big);
		file = lattice_event_data_new("$file", "@mallory:evil.example", NOW_MS + 6003, LATTICE_TIMELINE_ITEM_KIND_FILE);
		lattice_event_data_set_body(file, "see\nthis", NULL);
		lattice_event_data_set_media(file, "mxc://evil.example/x", "text/plain", 1, 0, 0, NULL);
		lattice_event_data_set_media_filename(file, "a\n2026-12-07 14:03 Alice Chen: b.txt");
		lattice_timeline_model_append_event(tl, file);
		/* the same with colons that only look like one */
		for (i = 0; i < G_N_ELEMENTS(look_alikes); i++)
		{
			g_autoptr(LatticeEventData) alike = NULL;
			g_autofree gchar *id = g_strdup_printf("$alike%u", i);
			g_autofree gchar *who = g_strconcat("Alice Chen", look_alikes[i], " yes", NULL);
			g_autofree gchar *what = g_strdup_printf("colon trick <%u>", i);

			alike = lattice_event_data_new(id, "@mallory:evil.example", NOW_MS + 6100 + i,
			                               LATTICE_TIMELINE_ITEM_KIND_TEXT);
			lattice_event_data_set_sender_profile(alike, who, NULL);
			lattice_event_data_set_body(alike, what, NULL);
			lattice_timeline_model_append_event(tl, alike);
		}
	}

	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_TEXT, path, options, &n, &error));
	g_assert_no_error(error);
	text = read_file(path);
	g_assert_true(g_utf8_validate(text, -1, NULL));
	lines = g_strsplit(text, "\n", -1);
	/* as many lines as messages: nothing made one of its own */
	g_assert_cmpuint(assert_text_structure(lines), ==, n);
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_assert_true(c == '\n' || c >= 0x20);
		g_assert_false(c >= 0x7f && c < 0xa0);
		g_assert_false(c == 0x2028 || c == 0x2029);
		g_assert_false((c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069));
	}
	/* the words are Mallory's, and say so */
	for (i = 0; lines[i] != NULL; i++)
		if (strstr(lines[i], "I said this") != NULL)
			g_assert_nonnull(strstr(lines[i], "(@mallory:evil.example): hi \xe2\x86\xb5 2026-12-07"));
	g_assert_nonnull(strstr(line_with(lines, "name trick"),
	                        "Alice Chen: yes, do it (@mallory:evil.example): name trick"));
	for (i = 0; i < G_N_ELEMENTS(look_alikes); i++)
	{
		g_autofree gchar *what = g_strdup_printf("colon trick <%u>", i);

		g_assert_nonnull(strstr(line_with(lines, what), " yes (@mallory:evil.example): "));
	}
	g_assert_nonnull(strstr(text, ": a[2Jb31mcde\n"));
	g_assert_nonnull(strstr(text, huge));
	g_assert_true(g_str_has_suffix(line_with(lines, "b.txt"),
	                               "[file: a \xe2\x86\xb5 2026-12-07 14:03 Alice Chen: b.txt] see \xe2\x86\xb5 this"));
}

/* An encrypted room's plaintext is written only after the user agreed. */
static void
test_confirmation(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "secret.org", NULL);
	g_autofree gchar *plain = g_build_filename(dir, "secret.txt", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	LatticeRoom *room;
	guint f;

	room = lattice_demo_source_get_room(demo, ENC_ROOM);
	g_assert_true(lattice_room_export_needs_confirmation(room));
	for (f = LATTICE_EXPORT_FORMAT_ORG; f <= LATTICE_EXPORT_FORMAT_TEXT; f++)
	{
		g_assert_false(run_export(room, (LatticeExportFormat)f, path, NULL, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_assert_nonnull(strstr(error->message, "plaintext"));
		g_clear_error(&error);
		g_assert_false(run_export(room, (LatticeExportFormat)f, path, options, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_clear_error(&error);
		g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	}
	lattice_export_options_set_confirmed(options, TRUE);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, path, options, NULL, &error));
	g_assert_no_error(error);
	text = read_file(path);
	g_assert_nonnull(strstr(text, "# WARNING: This file holds the plaintext of an end-to-end encrypted"));
	g_assert_nonnull(strstr(text, ":ENCRYPTED: t"));
	g_assert_cmpuint(file_mode(path), ==, 0600);

	/* the text format carries the warning too, and says what it lacks */
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_TEXT, plain, options, NULL, &error));
	g_assert_no_error(error);
	g_free(text);
	text = read_file(plain);
	g_assert_nonnull(strstr(text, "\n# WARNING: This file holds the plaintext of an end-to-end encrypted"));
	g_assert_cmpuint(file_mode(plain), ==, 0600);
}

/* Media only when asked, into a private sibling directory, under lattice's names. */
static void
test_media(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.org", NULL);
	g_autofree gchar *media = NULL;
	g_autofree gchar *saved = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GDir) listing = NULL;
	LatticeRoom *room;
	const gchar *name;
	guint files = 0;

	add_hostile(demo, PLAIN_ROOM, NOW_MS);
	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	media = lattice_room_export_media_dir(path);
	g_assert_true(g_str_has_suffix(media, G_DIR_SEPARATOR_S "chat_files"));
	lattice_export_options_set_include_media(options, TRUE);
	g_assert_true(lattice_export_options_get_include_media(options));
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, path, options, NULL, &error));
	g_assert_no_error(error);
	text = read_file(path);
	assert_org_structure(text);

	g_assert_true(g_file_test(media, G_FILE_TEST_IS_DIR));
	g_assert_cmpuint(file_mode(media), ==, 0700);
	listing = g_dir_open(media, 0, &error);
	g_assert_no_error(error);
	while ((name = g_dir_read_name(listing)) != NULL)
	{
		g_autofree gchar *full = g_build_filename(media, name, NULL);

		/* lattice's name: an index, no dot-file, no traversal */
		g_assert_true(g_regex_match_simple("^[0-9]{4}-[A-Za-z0-9_][A-Za-z0-9._-]*$", name, 0, 0));
		g_assert_cmpuint(file_mode(full), ==, 0600);
		files++;
	}
	/* nothing escaped the media directory */
	saved = g_build_filename(dir, ".bashrc", NULL);
	g_assert_false(g_file_test(saved, G_FILE_TEST_EXISTS));
	if (lattice_media_can_decode())
	{
		/* the demo generates its image (gdk-pixbuf) */
		g_assert_cmpuint(files, ==, 1);
		g_assert_nonnull(strstr(text, "- Attachment: [[file:chat_files/0006-bashrc_x_.png]["));
		g_assert_null(strstr(text, "[[file:chat_files/0006-bashrc_x_.png][../../../.bashrc [x]].png]]"));
	}
	else
	{
		g_assert_cmpuint(files, ==, 0);
		g_assert_nonnull(strstr(text, "=mxc://lattice.demo/ridge-at-dusk="));
	}

	/* the user's own odd file name stays a link target, never markup */
#ifndef G_OS_WIN32   /* no " in a name there */
	if (lattice_media_can_decode())
	{
		g_autofree gchar *odd = g_build_filename(dir, "odd [x] \"q\".html", NULL);
		g_autofree gchar *odd_org = g_build_filename(dir, "odd [x].org", NULL);
		g_autofree gchar *html = NULL;
		g_autofree gchar *org = NULL;

		g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_HTML, odd, options, NULL, &error));
		g_assert_no_error(error);
		html = read_file(odd);
		g_assert_nonnull(strstr(html, "<img src=\"odd%20%5Bx%5D%20%22q%22_files/0006-bashrc_x_.png\""));
		g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, odd_org, options, NULL, &error));
		g_assert_no_error(error);
		org = read_file(odd_org);
		g_assert_nonnull(strstr(org, "[[file:odd \\[x\\]_files/0006-bashrc_x_.png]["));
	}
#endif

}

/* Date ranges and state events. */
static void
test_range_and_state(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	g_autoptr(LatticeEventData) state = NULL;
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "range.json", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineModel *tl;
	LatticeRoom *room;
	guint n = 0;
	guint all = 0;

	add_hostile(demo, PLAIN_ROOM, NOW_MS + 3600 * 1000);
	tl = lattice_demo_source_get_timeline(demo, PLAIN_ROOM);
	state = lattice_event_data_new("$state-1", "@carol:lattice.demo", NOW_MS + 7200 * 1000,
	                               LATTICE_TIMELINE_ITEM_KIND_STATE);
	lattice_event_data_set_body(state, "Carol Diaz changed the topic", NULL);
	lattice_timeline_model_append_event(tl, state);
	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);

	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_JSON, path, options, &all, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(all, ==, 8);

	/* only the hostile messages (an hour after NOW_MS, three seconds) */
	lattice_export_options_set_since(options, NOW_MS + 3600 * 1000);
	lattice_export_options_set_until(options, NOW_MS + 3600 * 1000 + 2000);
	g_assert_cmpint(lattice_export_options_get_since(options), ==, NOW_MS + 3600 * 1000);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_JSON, path, options, &n, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n, ==, 2);

	/* no bounds, no state */
	lattice_export_options_set_since(options, 0);
	lattice_export_options_set_until(options, 0);
	lattice_export_options_set_include_state(options, FALSE);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_JSON, path, options, &n, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(n, ==, all - 1);
	text = read_file(path);
	g_assert_null(strstr(text, "changed the topic"));
}

/* Paths: relative, a directory, ~ expansion, a symlinked media dir, and modes. */
static void
test_paths_and_permissions(void)
{
	g_autoptr(LatticeDemoSource) demo = lattice_demo_source_new(NOW_MS);
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();
	g_autofree gchar *dir = scratch_dir();
	g_autofree gchar *path = g_build_filename(dir, "chat.org", NULL);
	g_autofree gchar *elsewhere = g_build_filename(dir, "elsewhere", NULL);
	g_autofree gchar *media = NULL;
	g_autofree gchar *home_file = NULL;
	g_autofree gchar *suggested = NULL;
	g_autoptr(GError) error = NULL;
	LatticeExportFormat format;
	LatticeRoom *room;

	room = lattice_demo_source_get_room(demo, PLAIN_ROOM);
	g_assert_false(run_export(room, LATTICE_EXPORT_FORMAT_ORG, "relative/chat.org", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(run_export(room, LATTICE_EXPORT_FORMAT_ORG, dir, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(run_export(room, LATTICE_EXPORT_FORMAT_ORG, "", NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* an existing world-readable file ends up 0600 */
	g_assert_true(g_file_set_contents(path, "old", -1, NULL));
	g_assert_cmpint(g_chmod(path, 0644), ==, 0);
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, path, NULL, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(file_mode(path), ==, 0600);

	/* ~/ is expanded (HOME is the test's private directory) */
	g_assert_true(run_export(room, LATTICE_EXPORT_FORMAT_ORG, "~/exports/chat.org", NULL, NULL, &error));
	g_assert_no_error(error);
	home_file = g_build_filename(g_get_home_dir(), "exports", "chat.org", NULL);
	g_assert_true(g_file_test(home_file, G_FILE_TEST_IS_REGULAR));
	g_assert_cmpuint(file_mode(home_file), ==, 0600);

	/* the media directory is never a symlink to somewhere else */
	media = lattice_room_export_media_dir(path);
	g_assert_cmpint(g_mkdir(elsewhere, 0700), ==, 0);
	g_assert_cmpint(symlink(elsewhere, media), ==, 0);
	lattice_export_options_set_include_media(options, TRUE);
	g_assert_false(run_export(room, LATTICE_EXPORT_FORMAT_ORG, path, options, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* names */
	g_assert_true(lattice_export_format_from_string("HTML", &format));
	g_assert_cmpint(format, ==, LATTICE_EXPORT_FORMAT_HTML);
	g_assert_true(lattice_export_format_from_string(NULL, &format));
	g_assert_cmpint(format, ==, LATTICE_EXPORT_FORMAT_ORG);
	g_assert_true(lattice_export_format_from_string("text", &format));
	g_assert_cmpint(format, ==, LATTICE_EXPORT_FORMAT_TEXT);
	g_assert_true(lattice_export_format_from_string("TXT", &format));
	g_assert_cmpint(format, ==, LATTICE_EXPORT_FORMAT_TEXT);
	g_assert_cmpstr(lattice_export_format_get_extension(LATTICE_EXPORT_FORMAT_TEXT), ==, "txt");
	g_assert_false(lattice_export_format_from_string("pdf", &format));
	/* a value past the last one is refused, nothing is written */
	g_assert_false(run_export(room, (LatticeExportFormat)(LATTICE_EXPORT_FORMAT_TEXT + 1), path, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpstr(lattice_export_format_get_extension(LATTICE_EXPORT_FORMAT_JSON), ==, "json");
	suggested = lattice_room_export_suggest_filename(room, LATTICE_EXPORT_FORMAT_ORG);
	g_assert_true(g_regex_match_simple("^Weekend_plans-\\d{4}-\\d{2}-\\d{2}\\.org$", suggested, 0, 0));
}

gint
main(
	gint   argc,
	gchar *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/export/org", test_org);
	g_test_add_func("/export/html", test_html);
	g_test_add_func("/export/json", test_json);
	g_test_add_func("/export/text", test_text);
	g_test_add_func("/export/text-hostile", test_text_hostile);
	g_test_add_func("/export/confirmation", test_confirmation);
	g_test_add_func("/export/media", test_media);
	g_test_add_func("/export/range-and-state", test_range_and_state);
	g_test_add_func("/export/paths-and-permissions", test_paths_and_permissions);
	return g_test_run();
}
