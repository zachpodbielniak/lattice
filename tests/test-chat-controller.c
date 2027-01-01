/* test-chat-controller.c - LatticeChatController: what Send does
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Commands, the plugin before_send chain, Markdown, the local echo, the
 * bounds (empty, whitespace, too long, invalid UTF-8), reply and edit
 * modes, reactions, redactions and retries.  Every intent is captured
 * from ::outgoing; nothing is sent anywhere.
 */

#include <lattice.h>
#include <string.h>
#include <glib/gstdio.h>

#include "plugin-test-util.h"

#define ROOM "!room:test"
#define ME   "@me:test"

typedef struct
{
	LatticeTimelineModel  *timeline;
	LatticeChatController *controller;
	GPtrArray             *sent;   /* LatticeEventData copies */
	GPtrArray             *paths;  /* local paths (or "") */
} Fixture;

static void
on_outgoing(
	LatticeChatController  *controller,
	const LatticeEventData *data,
	const gchar            *path,
	gpointer                user_data
){
	Fixture *f = user_data;

	g_ptr_array_add(f->sent, lattice_event_data_copy(data));
	g_ptr_array_add(f->paths, g_strdup(path != NULL ? path : ""));
}

static void
fixture_init(
	Fixture              *f,
	LatticePluginManager *plugins
){
	f->timeline = lattice_timeline_model_new(ME);
	f->controller = lattice_chat_controller_new(ROOM, f->timeline, NULL, plugins);
	f->sent = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_event_data_free);
	f->paths = g_ptr_array_new_with_free_func(g_free);
	g_signal_connect(f->controller, "outgoing", G_CALLBACK(on_outgoing), f);
}

static void
fixture_clear(
	Fixture *f
){
	g_clear_object(&f->controller);
	g_clear_object(&f->timeline);
	g_ptr_array_unref(f->sent);
	g_ptr_array_unref(f->paths);
}

static LatticeEventData *
last_sent(
	Fixture *f
){
	g_assert_cmpuint(f->sent->len, >, 0);
	return g_ptr_array_index(f->sent, f->sent->len - 1);
}

/* The newest row of the timeline. */
static LatticeTimelineItem *
last_item(
	Fixture *f
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(f->timeline));
	LatticeTimelineItem *item;

	g_assert_cmpuint(n, >, 0);
	item = g_list_model_get_item(G_LIST_MODEL(f->timeline), n - 1);
	g_object_unref(item); /* the model keeps it alive */
	return item;
}

/* A remote message from someone else, for replies and reactions. */
static void
remote(
	Fixture     *f,
	const gchar *event_id,
	const gchar *sender,
	const gchar *body
){
	g_autoptr(LatticeEventData) data = lattice_event_data_new(event_id, sender, 1000, LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_event_data_set_body(data, body, NULL);
	lattice_timeline_model_append_event(f->timeline, data);
}

/* The server's echo of the last outgoing event. */
static void
echo(
	Fixture     *f,
	const gchar *event_id
){
	LatticeEventData *data = lattice_event_data_copy(last_sent(f));

	g_free(data->event_id);
	data->event_id = g_strdup(event_id);
	lattice_timeline_model_append_event(f->timeline, data);
	lattice_event_data_free(data);
}

/* ── plain sends ─────────────────────────────────────────────────────── */

static void
test_send_plain_echo(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	LatticeTimelineItem *item;
	LatticeEventData *data;

	fixture_init(&f, NULL);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "  hello world \n", &feedback, &error));
	g_assert_no_error(error);
	g_assert_null(feedback);

	/* one intent out, trimmed, with a transaction id and no event id */
	g_assert_cmpuint(f.sent->len, ==, 1);
	data = last_sent(&f);
	g_assert_cmpstr(data->body, ==, "hello world");
	g_assert_null(data->formatted_body);
	g_assert_null(data->event_id);
	g_assert_nonnull(data->txn_id);
	g_assert_cmpstr(data->sender, ==, ME);
	g_assert_cmpint(data->kind, ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);

	/* the local echo is in the timeline, SENDING, own */
	item = last_item(&f);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "hello world");
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_SENDING);
	g_assert_true(lattice_timeline_item_get_is_own(item));
	g_assert_cmpstr(lattice_timeline_item_get_txn_id(item), ==, data->txn_id);

	/* the server's echo takes it over in place */
	echo(&f, "$1");
	g_assert_true(last_item(&f) == item);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_SENT);
	g_assert_true(lattice_timeline_model_lookup_txn(f.timeline, data->txn_id) == item);
	fixture_clear(&f);
}

static void
test_send_markdown(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeEventData *data;

	fixture_init(&f, NULL);
	g_assert_true(lattice_chat_controller_get_markdown(f.controller));
	g_assert_true(lattice_chat_controller_send_text(f.controller, "some **bold** and `code`", NULL, &error));
	g_assert_no_error(error);
	data = last_sent(&f);
	g_assert_cmpstr(data->body, ==, "some **bold** and `code`");
	g_assert_nonnull(data->formatted_body);
	g_assert_nonnull(strstr(data->formatted_body, "<strong>bold</strong>"));
	g_assert_nonnull(strstr(data->formatted_body, "<code>code</code>"));

	/* the echo shows the sanitized rendering */
	g_assert_nonnull(strstr(lattice_timeline_item_get_markup(last_item(&f)), "bold"));

	/* /plain: as typed, no HTML */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/plain some **bold**", NULL, &error));
	data = last_sent(&f);
	g_assert_cmpstr(data->body, ==, "some **bold**");
	g_assert_null(data->formatted_body);

	/* /md-off for the room, then /md-on */
	{
		g_autofree gchar *feedback = NULL;

		g_assert_true(lattice_chat_controller_send_text(f.controller, "/md-off", &feedback, &error));
		g_assert_cmpstr(feedback, ==, "Formatting is off in this room");
		g_assert_false(lattice_chat_controller_get_markdown(f.controller));
		g_assert_cmpuint(f.sent->len, ==, 2);
	}
	g_assert_true(lattice_chat_controller_send_text(f.controller, "*not italic*", NULL, &error));
	g_assert_null(last_sent(&f)->formatted_body);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/md-on", NULL, &error));
	g_assert_true(lattice_chat_controller_get_markdown(f.controller));
	fixture_clear(&f);
}

static void
test_config_markdown_off(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new(ME);
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_config_set_boolean(config, "composer.markdown", FALSE, &error));
	controller = lattice_chat_controller_new(ROOM, timeline, config, NULL);
	g_assert_false(lattice_chat_controller_get_markdown(controller));
}

/* Counts notify:: emissions on the controller. */
static void
on_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	guint *count = user_data;

	(*count)++;
}

static void
test_send_org(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeEventData *data;
	guint syntax_notes = 0;
	guint markdown_notes = 0;

	fixture_init(&f, NULL);
	g_signal_connect(f.controller, "notify::syntax", G_CALLBACK(on_notify), &syntax_notes);
	g_signal_connect(f.controller, "notify::markdown", G_CALLBACK(on_notify), &markdown_notes);
	g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);

	/* /org-on: org for this room, with feedback and one notify */
	{
		g_autofree gchar *feedback = NULL;

		g_assert_true(lattice_chat_controller_send_text(f.controller, "/org-on", &feedback, &error));
		g_assert_no_error(error);
		g_assert_cmpstr(feedback, ==, "Org is on in this room");
		g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_ORG);
		g_assert_true(lattice_chat_controller_get_markdown(f.controller));
		g_assert_cmpuint(syntax_notes, ==, 1);
		g_assert_cmpuint(markdown_notes, ==, 0);
		g_assert_cmpuint(f.sent->len, ==, 0);
	}

	/* org is what formats now; Markdown's markers are text */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "*bold* /it/ =code= [[https://example.org][docs]]",
	                                                NULL, &error));
	data = last_sent(&f);
	g_assert_cmpstr(data->body, ==, "*bold* /it/ =code= [[https://example.org][docs]]");
	g_assert_cmpstr(data->formatted_body, ==, "<strong>bold</strong> <em>it</em> <code>code</code> "
	                                          "<a href=\"https://example.org\">docs</a>");
	g_assert_true(lattice_chat_controller_send_text(f.controller, "`md` [md](https://x.org) # md", NULL, &error));
	g_assert_null(last_sent(&f)->formatted_body);

	/* mentions go out in m.mentions, as with Markdown */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "*hi* @bob:example.org", NULL, &error));
	data = last_sent(&f);
	g_assert_nonnull(data->mentions);
	g_assert_cmpstr(data->mentions[0], ==, "@bob:example.org");
	g_assert_nonnull(strstr(data->formatted_body, "<strong>hi</strong>"));

	/* /plain still sends as typed */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/plain *bold*", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->body, ==, "*bold*");
	g_assert_null(last_sent(&f)->formatted_body);

	/* /md-off turns formatting off and keeps org for when it comes back */
	{
		g_autofree gchar *feedback = NULL;

		g_assert_true(lattice_chat_controller_send_text(f.controller, "/md-off", &feedback, &error));
		g_assert_cmpstr(feedback, ==, "Formatting is off in this room");
		g_assert_false(lattice_chat_controller_get_markdown(f.controller));
		g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_ORG);
		g_assert_cmpuint(markdown_notes, ==, 1);
	}
	g_assert_true(lattice_chat_controller_send_text(f.controller, "*bold*", NULL, &error));
	g_assert_null(last_sent(&f)->formatted_body);

	/* /org-on again: formatting back on, still org, syntax unchanged so no notify */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/org-on", NULL, &error));
	g_assert_true(lattice_chat_controller_get_markdown(f.controller));
	g_assert_cmpuint(syntax_notes, ==, 1);
	g_assert_cmpuint(markdown_notes, ==, 2);

	/* /org-off: back to Markdown */
	{
		g_autofree gchar *feedback = NULL;

		g_assert_true(lattice_chat_controller_send_text(f.controller, "/ORG-OFF", &feedback, &error));
		g_assert_cmpstr(feedback, ==, "Markdown is on in this room");
		g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
		g_assert_cmpuint(syntax_notes, ==, 2);
	}
	g_assert_true(lattice_chat_controller_send_text(f.controller, "**bold**", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->formatted_body, ==, "<strong>bold</strong>");

	/* /md-on from org: Markdown and on */
	lattice_chat_controller_set_syntax(f.controller, LATTICE_COMPOSER_SYNTAX_ORG);
	lattice_chat_controller_set_markdown(f.controller, FALSE);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/md-on", NULL, &error));
	g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	g_assert_true(lattice_chat_controller_get_markdown(f.controller));

	/* the property, through GObject; an unknown value is Markdown */
	g_object_set(f.controller, "syntax", LATTICE_COMPOSER_SYNTAX_ORG, NULL);
	g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_ORG);
	lattice_chat_controller_set_syntax(f.controller, (LatticeComposerSyntax)42);
	g_assert_cmpint(lattice_chat_controller_get_syntax(f.controller), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	fixture_clear(&f);
}

static void
test_org_edit_and_caption(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "org-plan.txt", NULL);
	LatticeEventData *data;

	fixture_init(&f, NULL);
	lattice_chat_controller_set_syntax(f.controller, LATTICE_COMPOSER_SYNTAX_ORG);

	/* an edit is rendered as org */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "first", NULL, &error));
	echo(&f, "$mine");
	g_assert_true(lattice_chat_controller_start_edit_last(f.controller, &text));
	g_assert_true(lattice_chat_controller_send_text(f.controller, "first, /really/", NULL, &error));
	data = last_sent(&f);
	g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_REPLACE);
	g_assert_nonnull(data->formatted_body);
	g_assert_nonnull(strstr(data->formatted_body, "<em>really</em>"));

	/* so is a caption */
	g_assert_true(g_file_set_contents(path, "the plan", -1, NULL));
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(f.controller, path, "the *final* plan",
	                                                                  &error));
	g_assert_no_error(error);
	g_assert_nonnull(strstr(lattice_timeline_item_get_formatted_body(last_item(&f)), "<strong>final</strong>"));
	g_assert_cmpstr(last_sent(&f)->body, ==, "the *final* plan");
	g_unlink(path);
	fixture_clear(&f);
}

static void
test_config_syntax(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new(ME);
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeChatController) plain = NULL;
	g_autoptr(GError) error = NULL;

	/* the default is Markdown */
	controller = lattice_chat_controller_new(ROOM, timeline, config, NULL);
	g_assert_cmpint(lattice_chat_controller_get_syntax(controller), ==, LATTICE_COMPOSER_SYNTAX_MARKDOWN);
	{
		g_autofree gchar *syntax = lattice_config_get_string(config, "composer.syntax");

		g_assert_cmpstr(syntax, ==, "markdown");
	}

	/* the schema refuses what is not a syntax */
	g_assert_false(lattice_config_set_string(config, "composer.syntax", "rst", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* a change in Settings reaches a room already open, over its /md-off */
	lattice_chat_controller_set_markdown(controller, FALSE);
	g_assert_true(lattice_config_set_string(config, "composer.syntax", "org", &error));
	g_assert_no_error(error);
	g_assert_cmpint(lattice_chat_controller_get_syntax(controller), ==, LATTICE_COMPOSER_SYNTAX_ORG);
	g_assert_true(lattice_config_set_boolean(config, "composer.markdown", TRUE, &error));
	g_assert_true(lattice_config_set_boolean(config, "composer.markdown", FALSE, &error));
	g_assert_false(lattice_chat_controller_get_markdown(controller));
	g_assert_true(lattice_config_set_boolean(config, "composer.markdown", TRUE, &error));
	g_assert_true(lattice_chat_controller_get_markdown(controller));
	g_clear_object(&controller);

	/* a new room starts in org */
	controller = lattice_chat_controller_new(ROOM, timeline, config, NULL);
	g_assert_cmpint(lattice_chat_controller_get_syntax(controller), ==, LATTICE_COMPOSER_SYNTAX_ORG);

	/* org chosen, formatting off: sent as typed */
	g_assert_true(lattice_config_set_boolean(config, "composer.markdown", FALSE, &error));
	plain = lattice_chat_controller_new(ROOM, timeline, config, NULL);
	g_assert_false(lattice_chat_controller_get_markdown(plain));
	g_assert_cmpint(lattice_chat_controller_get_syntax(plain), ==, LATTICE_COMPOSER_SYNTAX_ORG);

	/* the controller is gone: a later change must not reach it */
	g_clear_object(&plain);
	g_clear_object(&controller);
	g_assert_true(lattice_config_set_string(config, "composer.syntax", "markdown", &error));
	g_assert_no_error(error);
}

/* ── commands ────────────────────────────────────────────────────────── */

static void
test_builtin_commands(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeEventData *data;

	fixture_init(&f, NULL);

	/* /me sends an emote */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/me waves", NULL, &error));
	g_assert_no_error(error);
	data = last_sent(&f);
	g_assert_cmpint(data->kind, ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);
	g_assert_cmpstr(data->body, ==, "waves");
	g_assert_cmpint(lattice_timeline_item_get_kind(last_item(&f)), ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);

	/* /me alone is refused, nothing sent */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/me   ", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, 1);

	/* /shrug puts the shrug first, in body and HTML; alone it is just the shrug */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/shrug who **knows**", NULL, &error));
	data = last_sent(&f);
	g_assert_cmpstr(data->body, ==, LATTICE_CHAT_SHRUG " who **knows**");
	g_assert_true(g_str_has_prefix(data->formatted_body, LATTICE_CHAT_SHRUG " "));
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/shrug", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->body, ==, LATTICE_CHAT_SHRUG);
	g_assert_null(last_sent(&f)->formatted_body);

	/* commands are case-insensitive */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/ME dances", NULL, &error));
	g_assert_cmpint(last_sent(&f)->kind, ==, LATTICE_TIMELINE_ITEM_KIND_EMOTE);

	/* unknown commands are refused, not sent */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/frobnicate now", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, 4);

	/* "//" escapes; a path is not a command */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "//frobnicate now", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->body, ==, "/frobnicate now");
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/usr/bin is a path", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->body, ==, "/usr/bin is a path");
	fixture_clear(&f);
}

static void
test_completion_commands(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	g_autoptr(GListModel) items = NULL;
	gboolean saw_me = FALSE;
	gboolean saw_join = FALSE;
	gboolean saw_org_on = FALSE;
	gboolean saw_org_off = FALSE;
	guint i;

	fixture_init(&f, NULL);
	lattice_chat_controller_update_completion(f.controller, completion);
	items = lattice_composer_completion_complete(completion, "/", -1, 0);
	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(items, i);

		if (g_strcmp0(lattice_completion_item_get_label(item), "/me") == 0)
			saw_me = TRUE;
		if (g_strcmp0(lattice_completion_item_get_label(item), "/join") == 0)
			saw_join = TRUE;
		if (g_strcmp0(lattice_completion_item_get_label(item), "/org-on") == 0)
			saw_org_on = TRUE;
		if (g_strcmp0(lattice_completion_item_get_label(item), "/org-off") == 0)
			saw_org_off = TRUE;
	}
	g_assert_true(saw_org_on);
	g_assert_true(saw_org_off);
	/* the room commands are offered too (the sync bridge runs them) */
	g_assert_true(saw_me);
	g_assert_true(saw_join);
	fixture_clear(&f);
}

static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	GPtrArray *seen;

	(void)controller;
	seen = user_data;
	g_ptr_array_add(seen, g_strdup_printf("%s|%s", command, argument));
	return g_strcmp0(command, "directory") != 0;
}

static void
test_room_commands(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *feedback = NULL;

	fixture_init(&f, NULL);

	/* without a handler (no account): refused, nothing sent */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/join #a:example.org", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	g_signal_connect(f.controller, "room-command", G_CALLBACK(on_room_command), seen);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/kick @eve:example.org  spam  ", &feedback, &error));
	g_assert_no_error(error);
	g_assert_nonnull(feedback);
	g_assert_cmpuint(seen->len, ==, 1);
	g_assert_cmpstr(seen->pdata[0], ==, "kick|@eve:example.org  spam");

	/* a required argument is checked first */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/invite", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(seen->len, ==, 1);

	/* /leave takes none; a handler that declines leaves it unsupported */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/leave", NULL, &error));
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/directory", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	g_assert_cmpuint(seen->len, ==, 3);

	/* the threads are the frontend's to show: no "working on it" */
	g_clear_pointer(&feedback, g_free);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/threads", &feedback, &error));
	g_assert_no_error(error);
	g_assert_null(feedback);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/thread", &feedback, &error));
	g_assert_no_error(error);
	g_assert_null(feedback);
	g_assert_cmpuint(seen->len, ==, 5);
	g_assert_cmpstr(seen->pdata[3], ==, "threads|");
	g_assert_cmpstr(seen->pdata[4], ==, "thread|");

	/* so is a text file: the frontend opens it, or says that there is none */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/read", &feedback, &error));
	g_assert_no_error(error);
	g_assert_null(feedback);
	g_assert_cmpuint(seen->len, ==, 6);
	g_assert_cmpstr(seen->pdata[5], ==, "read|");
	g_assert_cmpuint(f.sent->len, ==, 0);
	fixture_clear(&f);
}

/* ── bounds ──────────────────────────────────────────────────────────── */

static void
test_refusals(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *huge = NULL;
	g_autofree gchar *fits = NULL;
	guint rows;

	fixture_init(&f, NULL);
	rows = g_list_model_get_n_items(G_LIST_MODEL(f.timeline));

	g_assert_false(lattice_chat_controller_send_text(f.controller, "", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(f.controller, " \t\n\xe2\x80\x83 \n", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(f.controller, "bad \xff\xfe utf8", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* one byte over the cap is refused; at the cap it goes */
	huge = g_strnfill(LATTICE_CHAT_MAX_MESSAGE_BYTES + 1, 'a');
	g_assert_false(lattice_chat_controller_send_text(f.controller, huge, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(f.controller, huge, NULL, NULL));
	g_assert_cmpuint(f.sent->len, ==, 0);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.timeline)), ==, rows);

	fits = g_strnfill(LATTICE_CHAT_MAX_MESSAGE_BYTES, 'b');
	g_assert_true(lattice_chat_controller_send_text(f.controller, fits, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(strlen(last_sent(&f)->body), ==, LATTICE_CHAT_MAX_MESSAGE_BYTES);
	fixture_clear(&f);
}

/* ── plugins ─────────────────────────────────────────────────────────── */

static void
test_plugin_chain(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	g_autoptr(GListModel) items = NULL;
	const gchar *grants[] = { "tag:read_messages", "tag:send_messages", "guard:read_messages", "echo:commands", NULL };
	Fixture f = { 0 };

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("built with LUA=0");
		return;
	}
	root = test_plugin_root("controller");
	a = write_plugin(root, "tag", "lua", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
	                 "function on_before_send(ev) return ev.body .. ' #lattice' end\n");
	b = write_plugin(root, "guard", "lua", "[\"read_messages\"]", "[\"before_send\"]",
	                 "function on_before_send(ev)\n"
	                 "  if string.find(ev.body, 'password', 1, true) then lattice.veto('looks like a secret') end\n"
	                 "end\n");
	c = write_plugin(root, "echo", "lua", "[\"commands\"]", "[\"command\"]",
	                 "lattice.register_command('echo', 'Say it back')\n"
	                 "function on_command(ev) return 'you said ' .. ev.args end\n");
	manager = test_manager(root, grants, 0, 0);
	fixture_init(&f, manager);

	/* the rewrite applies before Markdown and the echo */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "hello *there*", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(last_sent(&f)->body, ==, "hello *there* #lattice");
	g_assert_nonnull(strstr(last_sent(&f)->formatted_body, "<em>there</em>"));
	g_assert_cmpstr(lattice_timeline_item_get_body(last_item(&f)), ==, "hello *there* #lattice");

	/* /me goes through the chain too */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/me waves", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->body, ==, "waves #lattice");

	/* a veto keeps the text in the composer: FALSE, DENIED, nothing queued */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "my password is hunter2", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_nonnull(strstr(error->message, "guard"));
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, 2);

	/* plugin commands run, their output is feedback, nothing is sent */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/echo hi", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "you said hi");
	g_assert_cmpuint(f.sent->len, ==, 2);

	/* and completion offers them beside the built-ins */
	lattice_chat_controller_update_completion(f.controller, completion);
	items = lattice_composer_completion_complete(completion, "/ec", -1, 0);
	g_assert_cmpuint(g_list_model_get_n_items(items), >=, 1);
	/* the command it starts comes first; fuzzy matches follow */
	{
		g_autoptr(LatticeCompletionItem) first = g_list_model_get_item(items, 0);

		g_assert_cmpstr(lattice_completion_item_get_label(first), ==, "/echo");
	}
	fixture_clear(&f);
}

/* Whether typing @text offers @label. */
static gboolean
offers(
	Fixture                   *f,
	LatticeComposerCompletion *completion,
	const gchar               *text,
	const gchar               *label
){
	g_autoptr(GListModel) items = lattice_chat_controller_complete(f->controller, completion, text, -1, 0);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(items, i);

		if (g_strcmp0(lattice_completion_item_get_label(item), label) == 0)
			return TRUE;
	}
	return FALSE;
}

/* A plugin that loads, or is turned off, while the room is open: its
 * command is offered, and no longer, with the composer's completion set up
 * once, when the room was opened. */
static void
test_completion_late_plugin(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *late = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	const gchar *grants[] = { "echo:commands", "late:commands", NULL };
	Fixture f = { 0 };

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("built with LUA=0");
		return;
	}
	root = test_plugin_root("late");
	first = write_plugin(root, "echo", "lua", "[\"commands\"]", "[\"command\"]",
	                     "lattice.register_command('echo', 'Say it back')\n"
	                     "function on_command(ev) return ev.args end\n");
	manager = test_manager(root, grants, 0, 0);
	fixture_init(&f, manager);
	lattice_chat_controller_update_completion(f.controller, completion);
	g_assert_true(offers(&f, completion, "/ec", "/echo"));
	g_assert_false(offers(&f, completion, "/late", "/latecomer"));

	late = write_plugin(root, "late", "lua", "[\"commands\"]", "[\"command\"]",
	                    "lattice.register_command('latecomer', 'Was not there before')\n"
	                    "function on_command(ev) return ev.args end\n");
	lattice_plugin_manager_load_all(manager);
	test_turn_on_all(manager);
	g_assert_true(offers(&f, completion, "/late", "/latecomer"));
	g_assert_true(offers(&f, completion, "/ec", "/echo"));
	/* only at the start of the text is it a command */
	g_assert_false(offers(&f, completion, "see /late", "/latecomer"));

	lattice_plugin_manager_unload_all(manager);
	g_assert_false(offers(&f, completion, "/late", "/latecomer"));
	g_assert_true(offers(&f, completion, "/jo", "/join"));
	fixture_clear(&f);
}

/* ── modes and relations ─────────────────────────────────────────────── */

static void
test_reply_and_edit(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *banner = NULL;
	LatticeEventData *data;

	fixture_init(&f, NULL);
	remote(&f, "$alice", "@alice:test", "first line\nsecond line");

	/* reply mode: the next message replies, then the mode ends */
	g_assert_false(lattice_chat_controller_set_reply_to(f.controller, "$missing"));
	g_assert_true(lattice_chat_controller_set_reply_to(f.controller, "$alice"));
	banner = lattice_chat_controller_describe_mode(f.controller);
	g_assert_cmpstr(banner, ==, "Replying to @alice:test: first line");
	g_assert_true(lattice_chat_controller_send_text(f.controller, "agreed", NULL, &error));
	g_assert_cmpstr(last_sent(&f)->reply_to, ==, "$alice");
	g_assert_null(lattice_chat_controller_get_reply_to(f.controller));

	/* a pending echo cannot be edited; once on the server it can */
	g_assert_null(lattice_chat_controller_get_last_editable(f.controller));
	g_assert_false(lattice_chat_controller_start_edit_last(f.controller, &text));
	echo(&f, "$mine");
	g_assert_true(lattice_chat_controller_start_edit_last(f.controller, &text));
	g_assert_cmpstr(text, ==, "agreed");
	g_assert_cmpstr(lattice_chat_controller_get_editing(f.controller), ==, "$mine");

	/* someone else's message is never editable */
	g_assert_false(lattice_chat_controller_start_edit(f.controller, "$alice", NULL));
	g_assert_false(lattice_chat_controller_can_redact(f.controller,
	                                                  lattice_timeline_model_lookup(f.timeline, "$alice", NULL)));

	/* sending in edit mode emits m.replace and leaves edit mode */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "agreed, **strongly**", NULL, &error));
	data = last_sent(&f);
	g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_REPLACE);
	g_assert_cmpstr(data->relates_to, ==, "$mine");
	g_assert_nonnull(data->formatted_body);
	g_assert_null(lattice_chat_controller_get_editing(f.controller));
	echo(&f, "$edit");
	g_assert_true(lattice_timeline_item_get_edited(lattice_timeline_model_lookup(f.timeline, "$mine", NULL)));

	/* Escape leaves either mode */
	g_assert_true(lattice_chat_controller_set_reply_to(f.controller, "$alice"));
	lattice_chat_controller_cancel(f.controller);
	g_assert_null(lattice_chat_controller_get_reply_to(f.controller));
	g_assert_null(lattice_chat_controller_describe_mode(f.controller));
	fixture_clear(&f);
}

/*
 * /react: the frontends without a picker (the terminal) react with it.
 * It goes to the reply target if there is one, else to the newest
 * message of someone else (never our own, never a state row); an emoji
 * or a known :shortcode:, one word.
 */
static void
test_react_command(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	LatticeEventData *data;
	guint before;

	fixture_init(&f, NULL);

	/* nothing to react to yet */
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/react :thumbs_up:", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	remote(&f, "$alice", "@alice:test", "hi");
	remote(&f, "$bob", "@bob:test", "hello");
	g_assert_true(lattice_chat_controller_send_text(f.controller, "mine, not a target", NULL, &error));
	g_assert_no_error(error);
	echo(&f, "$mine");

	/* a shortcode, to the newest message of someone else (bob's, not ours) */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/react :thumbs_up:", &feedback, &error));
	g_assert_no_error(error);
	data = last_sent(&f);
	g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_ANNOTATION);
	g_assert_cmpstr(data->relates_to, ==, "$bob");
	g_assert_cmpstr(data->reaction_key, ==, "\xf0\x9f\x91\x8d");
	g_assert_nonnull(strstr(feedback, "Reacted"));
	echo(&f, "$r1");

	/* a raw emoji, to the reply target, which is consumed */
	lattice_chat_controller_set_reply_to(f.controller, "$alice");
	g_assert_true(lattice_chat_controller_send_text(f.controller, "/react \xf0\x9f\x8e\x89", NULL, &error));
	g_assert_no_error(error);
	data = last_sent(&f);
	g_assert_cmpstr(data->relates_to, ==, "$alice");
	g_assert_cmpstr(data->reaction_key, ==, "\xf0\x9f\x8e\x89");
	g_assert_null(lattice_chat_controller_get_reply_to(f.controller));

	/* refused, nothing sent: no argument, two words, an unknown shortcode */
	before = f.sent->len;
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/react", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/react a b", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(f.controller, "/react :no_such_emoji_here:", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, before);
	fixture_clear(&f);
}

static void
test_reactions_and_redaction(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *target;
	LatticeEventData *data;
	g_autoptr(LatticeReaction) reaction = NULL;

	fixture_init(&f, NULL);
	remote(&f, "$alice", "@alice:test", "hi");
	target = lattice_timeline_model_lookup(f.timeline, "$alice", NULL);

	/* first click: an annotation */
	g_assert_true(lattice_chat_controller_toggle_reaction(f.controller, "$alice", "\xf0\x9f\x91\x8d", &error));
	data = last_sent(&f);
	g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_ANNOTATION);
	g_assert_cmpstr(data->relates_to, ==, "$alice");
	g_assert_cmpstr(data->reaction_key, ==, "\xf0\x9f\x91\x8d");
	echo(&f, "$react");
	reaction = g_list_model_get_item(lattice_timeline_item_get_reactions(target), 0);
	g_assert_true(lattice_reaction_get_mine(reaction));
	g_assert_cmpstr(lattice_timeline_model_find_reaction(f.timeline, "$alice", "\xf0\x9f\x91\x8d", NULL), ==,
	                "$react");

	/* second click: the reaction event is redacted */
	g_assert_true(lattice_chat_controller_toggle_reaction(f.controller, "$alice", "\xf0\x9f\x91\x8d", &error));
	data = last_sent(&f);
	g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_REDACTION);
	g_assert_cmpstr(data->relates_to, ==, "$react");
	echo(&f, "$unreact");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(target)), ==, 0);

	/* bad keys and unknown targets are refused */
	g_assert_false(lattice_chat_controller_toggle_reaction(f.controller, "$alice", "", &error));
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_toggle_reaction(f.controller, "$nope", "x", &error));
	g_clear_error(&error);

	/* redaction: own messages only */
	g_assert_false(lattice_chat_controller_redact(f.controller, "$alice", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "oops", NULL, &error));
	echo(&f, "$oops");
	g_assert_true(lattice_chat_controller_redact(f.controller, "$oops", "typo", &error));
	g_assert_cmpint(last_sent(&f)->relation, ==, LATTICE_EVENT_RELATION_REDACTION);
	echo(&f, "$redaction");
	g_assert_cmpint(lattice_timeline_item_get_kind(lattice_timeline_model_lookup(f.timeline, "$oops", NULL)), ==,
	                LATTICE_TIMELINE_ITEM_KIND_REDACTED);
	fixture_clear(&f);
}

static void
test_retry(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *txn = NULL;
	LatticeTimelineItem *item;

	fixture_init(&f, NULL);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "flaky network", NULL, &error));
	txn = g_strdup(last_sent(&f)->txn_id);
	item = last_item(&f);

	/* not failed yet: nothing to retry */
	g_assert_false(lattice_chat_controller_retry(f.controller, txn, &error));
	g_clear_error(&error);
	g_assert_null(lattice_chat_controller_get_last_failed(f.controller));

	lattice_timeline_model_set_send_state(f.timeline, txn, LATTICE_SEND_STATE_FAILED);
	g_assert_true(lattice_chat_controller_get_last_failed(f.controller) == item);
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_no_error(error);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_SENDING);
	g_assert_cmpuint(f.sent->len, ==, 2);
	g_assert_cmpstr(last_sent(&f)->txn_id, ==, txn);
	g_assert_cmpstr(last_sent(&f)->body, ==, "flaky network");

	/* a session came since: asked about, then once more */
	lattice_timeline_model_set_send_state(f.timeline, txn, LATTICE_SEND_STATE_FAILED);
	lattice_chat_controller_set_unverified(f.controller, "@bob|PHONE", "1 session is not verified");
	g_assert_false(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_FAILED);
	g_assert_cmpuint(f.sent->len, ==, 2);
	lattice_chat_controller_accept_unverified(f.controller);
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.sent->len, ==, 3);
	fixture_clear(&f);
}

/* another session joined just before the answer: the bridge says so when it
 * is asked */
static void
on_check_joined(
	LatticeChatController *controller,
	gpointer               user_data
){
	(void)user_data;
	/* the same words: one of bob's sessions went, and another came */
	lattice_chat_controller_set_unverified(controller, "@bob|OTHER", "1 session is not verified");
}

/* "Send anyway" is for the sessions the question named, and no others. */
static void
test_accept_seen(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *asked = NULL;
	gulong id;

	fixture_init(&f, NULL);
	g_assert_null(lattice_chat_controller_get_unverified_key(f.controller));
	/* nothing asks: nothing to accept */
	g_assert_true(lattice_chat_controller_accept_unverified_seen(f.controller, NULL));

	lattice_chat_controller_set_unverified(f.controller, "@bob|PHONE", "1 session is not verified");
	g_assert_false(lattice_chat_controller_send_text(f.controller, "hello", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	asked = g_strdup(lattice_chat_controller_get_unverified_key(f.controller));
	g_assert_cmpstr(asked, ==, "@bob|PHONE");

	id = g_signal_connect(f.controller, "check-trust", G_CALLBACK(on_check_joined), NULL);
	g_assert_false(lattice_chat_controller_accept_unverified_seen(f.controller, asked));
	g_assert_false(lattice_chat_controller_send_text(f.controller, "hello", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	/* nor without knowing what was asked */
	g_assert_false(lattice_chat_controller_accept_unverified_seen(f.controller, NULL));

	/* asked anew, about the one that is there */
	g_assert_true(lattice_chat_controller_accept_unverified_seen(f.controller, "@bob|OTHER"));
	g_assert_null(lattice_chat_controller_get_unverified_key(f.controller));
	g_assert_true(lattice_chat_controller_send_text(f.controller, "hello", NULL, &error));
	g_assert_no_error(error);
	g_signal_handler_disconnect(f.controller, id);
	fixture_clear(&f);
}

/*
 * What the row does not know goes out again all the same: the file and its
 * name, a voice message's length, whom a text mentions, what is forwarded.
 * A discarded message is not kept.
 */
static void
test_retry_whole(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "trip.ogg", NULL);
	g_autofree gchar *txn = NULL;
	const guint16 waveform[] = { 1, 2, 3 };

	fixture_init(&f, NULL);
	g_assert_true(g_file_set_contents(path, "OggS\0\2pages", 11, NULL));
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(f.controller, path, "listen", &error));
	g_assert_no_error(error);
	txn = g_strdup(last_sent(&f)->txn_id);
	lattice_timeline_model_set_send_failed(f.timeline, txn, "no network");
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_cmpstr(last_sent(&f)->txn_id, ==, txn);
	g_assert_cmpstr(last_sent(&f)->media_filename, ==, "trip.ogg");
	g_assert_cmpstr(g_ptr_array_index(f.paths, f.paths->len - 1), ==, path);

	/* a voice message, failing twice */
	g_assert_true(lattice_chat_controller_send_voice(f.controller, path, 4000, waveform, 3, &error));
	g_assert_no_error(error);
	g_free(txn);
	txn = g_strdup(last_sent(&f)->txn_id);
	lattice_timeline_model_set_send_failed(f.timeline, txn, "no network");
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	lattice_timeline_model_set_send_failed(f.timeline, txn, "still none");
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_true(last_sent(&f)->voice);
	g_assert_cmpint(last_sent(&f)->audio_duration_ms, ==, 4000);
	g_assert_cmpuint(last_sent(&f)->n_waveform, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(f.paths, f.paths->len - 1), ==, path);

	/* mentions */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "hey @bob:test", NULL, &error));
	g_free(txn);
	txn = g_strdup(last_sent(&f)->txn_id);
	lattice_timeline_model_set_send_failed(f.timeline, txn, "no network");
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_nonnull(last_sent(&f)->mentions);
	g_assert_cmpstr(last_sent(&f)->mentions[0], ==, "@bob:test");

	/* a forward */
	remote(&f, "$orig", "@bob:test", "pass this on");
	g_assert_true(lattice_chat_controller_forward(f.controller, last_item(&f), ROOM, FALSE, &error));
	g_assert_no_error(error);
	g_free(txn);
	txn = g_strdup(last_sent(&f)->txn_id);
	lattice_timeline_model_set_send_failed(f.timeline, txn, "no network");
	g_assert_true(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_cmpstr(last_sent(&f)->forward_event_id, ==, "$orig");
	g_assert_cmpstr(last_sent(&f)->forward_room_id, ==, ROOM);

	/* discarded: there is nothing to try again */
	lattice_timeline_model_set_send_failed(f.timeline, txn, "no network");
	g_assert_true(lattice_chat_controller_discard(f.controller, txn, &error));
	g_assert_false(lattice_chat_controller_retry(f.controller, txn, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_unlink(path);
	fixture_clear(&f);
}

/* An edit mentions people as a message does. */
static void
test_edit_mentions(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;

	fixture_init(&f, NULL);
	g_assert_true(lattice_chat_controller_send_text(f.controller, "@alice:test lok at this", NULL, &error));
	echo(&f, "$mine");
	g_assert_true(lattice_chat_controller_edit(f.controller, "$mine", "@alice:test look at this, @bob:test", &error));
	g_assert_no_error(error);
	g_assert_cmpint(last_sent(&f)->relation, ==, LATTICE_EVENT_RELATION_REPLACE);
	g_assert_nonnull(last_sent(&f)->formatted_body);
	g_assert_nonnull(strstr(last_sent(&f)->formatted_body, "https://matrix.to/#/@alice:test"));
	g_assert_nonnull(last_sent(&f)->mentions);
	g_assert_cmpuint(g_strv_length(last_sent(&f)->mentions), ==, 2);
	g_assert_cmpstr(last_sent(&f)->mentions[0], ==, "@alice:test");
	g_assert_cmpstr(last_sent(&f)->mentions[1], ==, "@bob:test");
	fixture_clear(&f);
}

static void
test_attachment(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "notes.txt", NULL);
	LatticeTimelineItem *item;

	fixture_init(&f, NULL);
	g_assert_true(g_file_set_contents(path, "twelve bytes", -1, NULL));
	g_assert_true(lattice_chat_controller_send_attachment(f.controller, path, &error));
	g_assert_no_error(error);
	item = last_item(&f);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_FILE);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "notes.txt");
	g_assert_cmpuint(lattice_timeline_item_get_media_size(item), ==, 12);
	g_assert_cmpstr(g_ptr_array_index(f.paths, 0), ==, path);

	/* a directory or a missing file is refused */
	g_assert_false(lattice_chat_controller_send_attachment(f.controller, g_get_tmp_dir(), &error));
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_attachment(f.controller, "/nonexistent/x", &error));
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, 1);
	g_assert_null(lattice_timeline_item_get_caption(item));
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(item), ==, "notes.txt");
	fixture_clear(&f);
}

typedef struct
{
	gboolean  done;
	gboolean  ok;
	GError   *error;
} SendWait;

static void
on_file_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SendWait *w = user_data;

	w->ok = lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &w->error);
	w->done = TRUE;
}

static void
send_wait(
	SendWait *w
){
	while (!w->done)
		g_main_context_iteration(NULL, TRUE);
}

/* the frontends' form: the file is looked at on a worker thread, the echo
 * appears with the answer; refusals come back as errors */
static void
test_attachment_async(void)
{
	Fixture f = { 0 };
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "async.txt", NULL);
	g_autofree gchar *voice = g_build_filename(g_get_tmp_dir(), "not-ogg.ogg", NULL);
	static const guint16 wave[] = { 10, 20, 30 };
	SendWait w = { 0 };
	LatticeTimelineItem *item;

	fixture_init(&f, NULL);
	g_assert_true(g_file_set_contents(path, "seven b", -1, NULL));
	lattice_chat_controller_send_attachment_async(f.controller, path, "  a *caption* ", NULL, on_file_sent, &w);
	/* nothing queued until the disk answered */
	g_assert_cmpuint(f.sent->len, ==, 0);
	send_wait(&w);
	g_assert_no_error(w.error);
	g_assert_true(w.ok);
	g_assert_cmpuint(f.sent->len, ==, 1);
	item = last_item(&f);
	g_assert_cmpuint(lattice_timeline_item_get_media_size(item), ==, 7);
	g_assert_cmpstr(lattice_timeline_item_get_caption(item), ==, "a *caption*");

	/* a folder: refused, nothing queued */
	memset(&w, 0, sizeof w);
	lattice_chat_controller_send_attachment_async(f.controller, g_get_tmp_dir(), NULL, NULL, on_file_sent, &w);
	send_wait(&w);
	g_assert_false(w.ok);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&w.error);

	/* a voice message that is not Ogg, and one out of range */
	g_assert_true(g_file_set_contents(voice, "RIFF....", -1, NULL));
	memset(&w, 0, sizeof w);
	lattice_chat_controller_send_voice_async(f.controller, voice, 1000, wave, G_N_ELEMENTS(wave), NULL, on_file_sent,
	                                         &w);
	send_wait(&w);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&w.error);
	memset(&w, 0, sizeof w);
	lattice_chat_controller_send_voice_async(f.controller, voice, 0, NULL, 0, NULL, on_file_sent, &w);
	send_wait(&w);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&w.error);
	g_assert_cmpuint(f.sent->len, ==, 1);
	fixture_clear(&f);
}

/*
 * A caption (spec v1.10): the echo's body is the caption, rendered as a
 * message (Markdown), its file name stays the name; blank or the name
 * itself is no caption; a caption over the message limit is refused.
 */
static void
test_attachment_caption(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), "plan.txt", NULL);
	g_autofree gchar *huge = NULL;
	LatticeTimelineItem *item;

	fixture_init(&f, NULL);
	g_assert_true(g_file_set_contents(path, "the plan", -1, NULL));
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(f.controller, path, "  the **final** plan ",
	                                                                  &error));
	g_assert_no_error(error);
	item = last_item(&f);
	g_assert_cmpstr(lattice_timeline_item_get_caption(item), ==, "the **final** plan");
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(item), ==, "plan.txt");
	g_assert_nonnull(strstr(lattice_timeline_item_get_formatted_body(item), "<strong>final</strong>"));
	g_assert_cmpstr(last_sent(&f)->media_filename, ==, "plan.txt");
	g_assert_cmpstr(last_sent(&f)->body, ==, "the **final** plan");

	/* blank, or the file's own name: no caption */
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(f.controller, path, " \n ", &error));
	g_assert_null(lattice_timeline_item_get_caption(last_item(&f)));
	g_assert_cmpstr(lattice_timeline_item_get_body(last_item(&f)), ==, "plan.txt");
	g_assert_true(lattice_chat_controller_send_attachment_with_caption(f.controller, path, "plan.txt", &error));
	g_assert_null(lattice_timeline_item_get_caption(last_item(&f)));

	/* too long: refused before anything is queued */
	huge = g_strnfill(LATTICE_CHAT_MAX_MESSAGE_BYTES + 1, 'a');
	g_assert_false(lattice_chat_controller_send_attachment_with_caption(f.controller, path, huge, &error));
	g_assert_nonnull(error);
	g_assert_cmpuint(f.sent->len, ==, 3);
	fixture_clear(&f);
}

/* ── small helpers the frontends share ───────────────────────────────── */

static void
test_text_helpers(void)
{
	gint64 now = 1765100000000;
	g_autofree gchar *today = lattice_text_activity_label(now - 60 * 1000, now, LATTICE_TIME_FORMAT_24H);
	g_autofree gchar *old = lattice_text_activity_label(now - (gint64)3 * 24 * 3600 * 1000, now,
	                                                    LATTICE_TIME_FORMAT_24H);
	g_autofree gchar *never = lattice_text_activity_label(0, now, LATTICE_TIME_FORMAT_24H);

	g_assert_nonnull(strchr(today, ':'));
	g_assert_null(strchr(old, ':'));
	g_assert_cmpstr(never, ==, "");

	/* stable, in range, and the same for the same id */
	g_assert_cmpuint(lattice_text_sender_hue("@alice:example.org"), <, LATTICE_TEXT_SENDER_HUES);
	g_assert_cmpuint(lattice_text_sender_hue("@alice:example.org"), ==, lattice_text_sender_hue("@alice:example.org"));
	g_assert_cmpuint(lattice_text_sender_hue(NULL), ==, 0);
}

/* forwarding: the outgoing event names the original (the backend sends
 * its content), the echo shows its text and media; an encrypted message
 * goes into a room that is not encrypted only once confirmed; what is
 * not a message (or not sent yet) is not forwarded; a thread is not a
 * destination */
static void
test_forward(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeTimelineModel) source = lattice_timeline_model_new(ME);
	g_autoptr(LatticeEventData) secret = lattice_event_data_new("$secret", "@alice:test", 1000,
	                                                            LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_autoptr(LatticeEventData) state = lattice_event_data_new("$state", "@alice:test", 1000,
	                                                           LATTICE_TIMELINE_ITEM_KIND_STATE);
	g_autoptr(LatticeEventData) plain = lattice_event_data_new("$plain", "@alice:test", 1000,
	                                                           LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;
	LatticeEventData *data;

	fixture_init(&f, NULL);
	lattice_event_data_set_body(secret, "cat.png", NULL);
	lattice_event_data_set_media(secret, "mxc://test/cat", "image/png", 1234, 64, 48, NULL);
	lattice_event_data_set_encryption(secret, TRUE, LATTICE_VERIFICATION_NONE);
	lattice_timeline_model_append_event(source, secret);
	lattice_event_data_set_body(plain, "hello *there*", "hello <em>there</em>");
	lattice_timeline_model_append_event(source, plain);
	lattice_event_data_set_body(state, "Alice changed the topic", NULL);
	lattice_timeline_model_append_event(source, state);

	/* plain text: the event names the original; the echo shows it */
	item = lattice_timeline_model_lookup(source, "$plain", NULL);
	g_assert_true(lattice_chat_controller_can_forward(f.controller, item));
	g_assert_true(lattice_chat_controller_forward(f.controller, item, "!src:test", FALSE, &error));
	g_assert_no_error(error);
	data = last_sent(&f);
	g_assert_cmpstr(data->forward_room_id, ==, "!src:test");
	g_assert_cmpstr(data->forward_event_id, ==, "$plain");
	g_assert_null(data->reply_to);
	g_assert_cmpstr(data->formatted_body, ==, "hello <em>there</em>");
	g_assert_cmpstr(lattice_timeline_item_get_body(last_item(&f)), ==, "hello *there*");
	g_assert_true(lattice_timeline_item_get_is_own(last_item(&f)));

	/* encrypted, into a room that is not: asked first */
	item = lattice_timeline_model_lookup(source, "$secret", NULL);
	g_assert_false(lattice_chat_controller_forward(f.controller, item, "!src:test", FALSE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_cmpuint(f.sent->len, ==, 1);
	g_assert_true(lattice_chat_controller_forward(f.controller, item, "!src:test", TRUE, &error));
	data = last_sent(&f);
	g_assert_cmpint(data->kind, ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_cmpstr(data->media_mxc, ==, "mxc://test/cat");
	/* into an encrypted room: no question */
	lattice_chat_controller_set_encrypted(f.controller, TRUE);
	g_assert_true(lattice_chat_controller_forward(f.controller, item, "!src:test", FALSE, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.sent->len, ==, 3);

	/* a state change is not a message */
	item = lattice_timeline_model_lookup(source, "$state", NULL);
	g_assert_false(lattice_chat_controller_can_forward(f.controller, item));
	g_assert_false(lattice_chat_controller_forward(f.controller, item, "!src:test", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);
	/* a message still being sent (a local echo) is not either */
	g_assert_true(lattice_chat_controller_send_text(f.controller, "pending", NULL, &error));
	g_assert_false(lattice_chat_controller_can_forward(f.controller, last_item(&f)));

	/* a thread is not a destination */
	lattice_chat_controller_set_thread_root(f.controller, "$root");
	item = lattice_timeline_model_lookup(source, "$plain", NULL);
	g_assert_false(lattice_chat_controller_forward(f.controller, item, "!src:test", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	fixture_clear(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/chat-controller/send-plain-echo", test_send_plain_echo);
	g_test_add_func("/chat-controller/markdown", test_send_markdown);
	g_test_add_func("/chat-controller/config-markdown-off", test_config_markdown_off);
	g_test_add_func("/chat-controller/org", test_send_org);
	g_test_add_func("/chat-controller/org-edit-caption", test_org_edit_and_caption);
	g_test_add_func("/chat-controller/config-syntax", test_config_syntax);
	g_test_add_func("/chat-controller/builtin-commands", test_builtin_commands);
	g_test_add_func("/chat-controller/completion-commands", test_completion_commands);
	g_test_add_func("/chat-controller/completion-commands-late-plugin", test_completion_late_plugin);
	g_test_add_func("/chat-controller/room-commands", test_room_commands);
	g_test_add_func("/chat-controller/refusals", test_refusals);
	g_test_add_func("/chat-controller/plugin-chain", test_plugin_chain);
	g_test_add_func("/chat-controller/reply-and-edit", test_reply_and_edit);
	g_test_add_func("/chat-controller/reactions-and-redaction", test_reactions_and_redaction);
	g_test_add_func("/chat-controller/react-command", test_react_command);
	g_test_add_func("/chat-controller/retry", test_retry);
	g_test_add_func("/chat-controller/accept-seen", test_accept_seen);
	g_test_add_func("/chat-controller/retry-whole", test_retry_whole);
	g_test_add_func("/chat-controller/edit-mentions", test_edit_mentions);
	g_test_add_func("/chat-controller/forward", test_forward);
	g_test_add_func("/chat-controller/attachment", test_attachment);
	g_test_add_func("/chat-controller/attachment-async", test_attachment_async);
	g_test_add_func("/chat-controller/attachment-caption", test_attachment_caption);
	g_test_add_func("/chat-controller/text-helpers", test_text_helpers);
	return g_test_run();
}
