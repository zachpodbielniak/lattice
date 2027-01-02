/* test-emotes.c - custom emoji, image packs from the server, and upload limits
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Inbound `<img data-mx-emoticon>` through the allowlist sanitizer
 * (hostile sources, sizes and alt texts), outgoing `:shortcode:` turned
 * into inline images, completion of custom emoji, and, against the
 * in-process mock homeserver (lattice-test-homeserver.h): image packs
 * merged from the user's account data, the room's state and the rooms
 * enabled everywhere (stickers.show_room_packs honoured), publishing a
 * pack to the account and to a room (request shapes, the power check
 * that sends nothing), enabling a room pack, the server's upload limit
 * refusing a file before any request, and asynchronous uploads (MSC2246)
 * with the fallback to a one-shot upload.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#include <glib/gstdio.h>

#define EMO_ROOM   "!emo:mock.test"
#define OTHER_ROOM "!other:mock.test"
#define PLAIN_ROOM "!plain:mock.test"

/* ── helpers ─────────────────────────────────────────────────────────── */

static LatticeStickerPack *
emoticon_pack(void)
{
	LatticeStickerPack *pack;
	LatticeSticker *sticker;
	g_autoptr(GError) error = NULL;

	pack = lattice_sticker_pack_new("mine", "Mine", &error);
	g_assert_no_error(error);
	lattice_sticker_pack_set_usage(pack, LATTICE_STICKER_USAGE_EMOTICON);
	sticker = lattice_sticker_new("party", &error);
	g_assert_true(lattice_sticker_set_url(sticker, "mxc://mock.test/party", &error));
	lattice_sticker_set_body(sticker, "Party");
	g_assert_true(lattice_sticker_pack_add_sticker(pack, sticker, &error));
	g_object_unref(sticker);
	/* a local-only image: cannot be sent inline */
	sticker = lattice_sticker_new("local", &error);
	lattice_sticker_set_path(sticker, "/nonexistent/local.png");
	g_assert_true(lattice_sticker_pack_add_sticker(pack, sticker, &error));
	g_object_unref(sticker);
	/* a sticker-only image: not an emoji */
	sticker = lattice_sticker_new("bigcat", &error);
	g_assert_true(lattice_sticker_set_url(sticker, "mxc://mock.test/bigcat", &error));
	lattice_sticker_set_usage(sticker, LATTICE_STICKER_USAGE_STICKER);
	g_assert_true(lattice_sticker_pack_add_sticker(pack, sticker, &error));
	g_object_unref(sticker);
	return pack;
}

static GListModel *
packs_of(
	LatticeStickerPack *pack
){
	GListStore *store;

	store = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	g_list_store_append(store, pack);
	return G_LIST_MODEL(store);
}

/* The spans of @rich with the EMOTE style. */
static guint
count_emote_spans(
	LatticeRichText *rich,
	const gchar     *mxc
){
	GListModel *spans;
	guint n;
	guint i;
	guint found;

	spans = lattice_rich_text_get_spans(rich);
	n = g_list_model_get_n_items(spans);
	found = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);

		if ((lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_EMOTE) == 0)
			continue;
		if (mxc == NULL || g_strcmp0(lattice_text_span_get_link(span), mxc) == 0)
			found++;
	}
	return found;
}

/* The JSON object body of @request (parsed into @parser). */
static JsonObject *
body_object_of(
	const MockRequest *request,
	JsonParser        *parser
){
	g_assert_nonnull(request);
	g_assert_true(json_parser_load_from_data(parser, request->body, -1, NULL));
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return json_node_get_object(json_parser_get_root(parser));
}

/* ── inbound: the sanitizer ──────────────────────────────────────────── */

static void
test_sanitize(void)
{
	g_autoptr(LatticeRichText) ok = NULL;
	g_autoptr(LatticeRichText) http = NULL;
	g_autoptr(LatticeRichText) huge = NULL;
	g_autoptr(LatticeRichText) noalt = NULL;
	g_autoptr(LatticeRichText) twice = NULL;
	g_autoptr(LatticeRichText) linked = NULL;
	g_autoptr(LatticeRichText) script = NULL;
	g_autoptr(LatticeRichText) plain_img = NULL;

	/* a valid custom emoji: kept, and one EMOTE run carrying the mxc */
	ok = lattice_html_sanitize("hi <img data-mx-emoticon src=\"mxc://mock.test/blob\" alt=\":blob:\" "
	                           "title=\":blob:\" height=\"32\">!", -1, NULL);
	g_assert_cmpstr(lattice_rich_text_get_text(ok), ==, "hi :blob:!");
	g_assert_nonnull(strstr(lattice_rich_text_get_html(ok), "data-mx-emoticon"));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(ok), "src=\"mxc://mock.test/blob\""));
	g_assert_nonnull(strstr(lattice_rich_text_get_html(ok), "height=\"32\""));
	g_assert_cmpuint(count_emote_spans(ok, "mxc://mock.test/blob"), ==, 1);
	/* the mxc:// image is not a link in the markup */
	g_assert_null(strstr(lattice_rich_text_get_markup(ok), "href"));
	g_assert_null(strstr(lattice_rich_text_get_text(ok), "[image"));
	/* the object markup: one U+FFFC where the image goes */
	g_assert_nonnull(lattice_rich_text_get_object_markup(ok));
	g_assert_nonnull(strstr(lattice_rich_text_get_object_markup(ok), "hi " LATTICE_RICH_TEXT_OBJECT "!"));
	g_assert_null(strstr(lattice_rich_text_get_object_markup(ok), ":blob:"));

	/* a remote image is never fetched: the alt text only, no image, no run */
	http = lattice_html_sanitize("<img data-mx-emoticon src=\"https://evil.example/x.png\" alt=\":evil:\">", -1,
	                             NULL);
	g_assert_cmpstr(lattice_rich_text_get_text(http), ==, ":evil:");
	g_assert_null(strstr(lattice_rich_text_get_html(http), "<img"));
	g_assert_null(strstr(lattice_rich_text_get_html(http), "evil.example"));
	g_assert_cmpuint(count_emote_spans(http, NULL), ==, 0);

	/* a huge height and any width are dropped */
	huge = lattice_html_sanitize("<img data-mx-emoticon src=\"mxc://mock.test/b\" alt=\":b:\" height=\"99999\" "
	                             "width=\"5000\" onerror=\"alert(1)\">", -1, NULL);
	g_assert_null(strstr(lattice_rich_text_get_html(huge), "height"));
	g_assert_null(strstr(lattice_rich_text_get_html(huge), "width"));
	g_assert_null(strstr(lattice_rich_text_get_html(huge), "onerror"));
	g_assert_cmpuint(count_emote_spans(huge, "mxc://mock.test/b"), ==, 1);

	/* no alt: a neutral label, never an empty run */
	noalt = lattice_html_sanitize("<img data-mx-emoticon src=\"mxc://mock.test/b\">", -1, NULL);
	g_assert_cmpstr(lattice_rich_text_get_text(noalt), ==, ":emoji:");
	g_assert_cmpuint(count_emote_spans(noalt, NULL), ==, 1);

	/* two identical emoji side by side stay two runs (one image each) */
	twice = lattice_html_sanitize("<img data-mx-emoticon src=\"mxc://mock.test/b\" alt=\":b:\">"
	                              "<img data-mx-emoticon src=\"mxc://mock.test/b\" alt=\":b:\">", -1, NULL);
	g_assert_cmpuint(count_emote_spans(twice, "mxc://mock.test/b"), ==, 2);

	/* inside a link the emoji's run carries its image, not the link */
	linked = lattice_html_sanitize("<a href=\"https://example.org\"><img data-mx-emoticon "
	                               "src=\"mxc://mock.test/b\" alt=\":b:\"></a>", -1, NULL);
	g_assert_cmpuint(count_emote_spans(linked, "mxc://mock.test/b"), ==, 1);

	/* a hostile alt is text, escaped, never markup */
	script = lattice_html_sanitize("<img data-mx-emoticon src=\"mxc://mock.test/b\" alt=\"<b>x</b>&amp;\">", -1,
	                               NULL);
	g_assert_null(strstr(lattice_rich_text_get_html(script), "<b>"));
	g_assert_null(strstr(lattice_rich_text_get_markup(script), "<b>"));

	/* an ordinary image is unchanged: "[image: ...]", no EMOTE run */
	plain_img = lattice_html_sanitize("<img src=\"mxc://mock.test/b\" alt=\"pic\">", -1, NULL);
	g_assert_cmpuint(count_emote_spans(plain_img, NULL), ==, 0);
	g_assert_nonnull(strstr(lattice_rich_text_get_text(plain_img), "[image: pic]"));
	g_assert_null(lattice_rich_text_get_object_markup(plain_img));
}

/* ── outgoing: :shortcode: to <img> ──────────────────────────────────── */

static void
test_render_outgoing(void)
{
	g_autoptr(LatticeStickerPack) pack = emoticon_pack();
	g_autoptr(GListModel) packs = packs_of(pack);
	g_autofree gchar *plain = NULL;
	g_autofree gchar *md = NULL;
	g_autofree gchar *none = NULL;
	g_autofree gchar *code = NULL;
	g_autofree gchar *local = NULL;
	g_autofree gchar *sticker = NULL;
	g_autoptr(LatticeRichText) back = NULL;

	/* plain text becomes escaped HTML with the image */
	plain = lattice_sticker_packs_render_emoticons(packs, "a <b> :party:\nnext", NULL);
	g_assert_nonnull(plain);
	g_assert_cmpstr(plain, ==, "a &lt;b&gt; <img data-mx-emoticon src=\"mxc://mock.test/party\" alt=\":party:\" "
	                           "title=\":party:\" height=\"32\"><br>next");

	/* Markdown output keeps its tags; code is left alone */
	md = lattice_sticker_packs_render_emoticons(packs, "**hi** :party: `:party:`",
	                                            "<strong>hi</strong> :party: <code>:party:</code>");
	g_assert_nonnull(md);
	g_assert_nonnull(strstr(md, "<strong>hi</strong> <img data-mx-emoticon"));
	g_assert_nonnull(strstr(md, "<code>:party:</code>"));

	/* nothing to do: NULL */
	none = lattice_sticker_packs_render_emoticons(packs, "time: 10:30 :unknown:", NULL);
	g_assert_null(none);
	code = lattice_sticker_packs_render_emoticons(packs, ":party:", "<pre><code>:party:</code></pre>");
	g_assert_null(code);
	local = lattice_sticker_packs_render_emoticons(packs, ":local:", NULL);
	g_assert_null(local);
	sticker = lattice_sticker_packs_render_emoticons(packs, ":bigcat:", NULL);
	g_assert_null(sticker);

	/* and what we send reads back as a custom emoji */
	back = lattice_html_sanitize(plain, -1, NULL);
	g_assert_cmpuint(count_emote_spans(back, "mxc://mock.test/party"), ==, 1);
}

/* What a composer shows as pictures is what goes out as pictures. */
static void
test_next_emoticon(void)
{
	static const struct
	{
		const gchar *text;
		guint        n;
		gsize        start;  /* of the last one */
	} cases[] = {
		{ "", 0, 0 },
		{ ":party:", 1, 0 },
		{ "\xc3\xa9 :party: and:party:", 2, 14 },
		{ ":party::party:", 2, 7 },
		{ "a:party:party:", 1, 1 },
		{ "10:30:party:", 1, 5 },
		{ ":party", 0, 0 },
		{ ": party:", 0, 0 },
		{ "::", 0, 0 },
		{ ":unknown: :local: :bigcat:", 0, 0 },
		{ "`:party:` ``a ` :party:`` :party:", 1, 26 },
		{ "```\n:party:\n```", 0, 0 },
		{ "it`s :party:", 1, 5 },
		{ "`` ` :party:", 1, 5 },
	};
	g_autoptr(LatticeStickerPack) pack = emoticon_pack();
	g_autoptr(GListModel) packs = packs_of(pack);
	g_autoptr(GListStore) nothing = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	g_autofree gchar *colons = g_strnfill(100000, ':');
	g_autofree gchar *ticks = g_strnfill(100000, '`');
	gsize s = 0;
	gsize e = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		gsize from = 0;
		guint n = 0;

		for (;;)
		{
			g_autoptr(LatticeSticker) emoji = lattice_sticker_packs_next_emoticon(packs, cases[i].text, from, &s, &e);

			if (emoji == NULL)
				break;
			g_assert_cmpstr(lattice_sticker_get_shortcode(emoji), ==, "party");
			g_assert_cmpuint(e - s, ==, strlen(":party:"));
			g_assert_cmpuint(s, >=, from);
			from = e;
			n++;
		}
		g_assert_cmpuint(n, ==, cases[i].n);
		if (n > 0)
			g_assert_cmpuint(s, ==, cases[i].start);
	}
	g_assert_null(lattice_sticker_packs_next_emoticon(packs, NULL, 0, &s, &e));
	g_assert_null(lattice_sticker_packs_next_emoticon(packs, ":party:", 7, &s, &e));
	g_assert_null(lattice_sticker_packs_next_emoticon(G_LIST_MODEL(nothing), ":party:", 0, &s, &e));
	g_assert_null(lattice_sticker_packs_next_emoticon(packs, colons, 0, &s, &e));
	g_assert_null(lattice_sticker_packs_next_emoticon(packs, ticks, 0, &s, &e));
}

/* ── completion ──────────────────────────────────────────────────────── */

static void
test_completion(void)
{
	g_autoptr(LatticeStickerPack) pack = emoticon_pack();
	g_autoptr(GListModel) packs = packs_of(pack);
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	g_autoptr(GListModel) results = NULL;
	g_autoptr(GListModel) without = NULL;
	g_autoptr(LatticeCompletionItem) first = NULL;
	guint i;

	lattice_composer_completion_set_custom_emoji(completion, packs);
	results = lattice_composer_completion_complete(completion, "so :par", 7, 10);
	g_assert_cmpuint(g_list_model_get_n_items(results), >=, 1);
	first = g_list_model_get_item(results, 0);
	g_assert_cmpint(lattice_completion_item_get_kind(first), ==, LATTICE_COMPLETION_KIND_CUSTOM_EMOJI);
	g_assert_cmpstr(lattice_completion_item_get_replacement(first), ==, ":party:");
	g_assert_cmpstr(lattice_completion_item_get_image(first), ==, "mxc://mock.test/party");
	/* Unicode emoji still follow (":partying_face:" and friends) */
	for (i = 1; i < g_list_model_get_n_items(results); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(results, i);

		g_assert_cmpint(lattice_completion_item_get_kind(item), ==, LATTICE_COMPLETION_KIND_EMOJI);
	}
	/* local-only and sticker-only images are never offered */
	g_clear_object(&results);
	results = lattice_composer_completion_complete(completion, ":loc", 4, 10);
	for (i = 0; i < g_list_model_get_n_items(results); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(results, i);

		g_assert_cmpint(lattice_completion_item_get_kind(item), !=, LATTICE_COMPLETION_KIND_CUSTOM_EMOJI);
	}
	g_clear_object(&results);
	results = lattice_composer_completion_complete(completion, ":bigc", 5, 10);
	for (i = 0; i < g_list_model_get_n_items(results); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(results, i);

		g_assert_cmpint(lattice_completion_item_get_kind(item), !=, LATTICE_COMPLETION_KIND_CUSTOM_EMOJI);
	}
	/* without packs: Unicode only */
	lattice_composer_completion_set_custom_emoji(completion, NULL);
	without = lattice_composer_completion_complete(completion, ":par", 4, 10);
	for (i = 0; i < g_list_model_get_n_items(without); i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(without, i);

		g_assert_null(lattice_completion_item_get_image(item));
	}
}

/* ── the controller: sending emoji, the upload limit ─────────────────── */

static void
on_outgoing(
	LatticeChatController *controller,
	LatticeEventData      *data,
	const gchar           *local_path,
	gpointer               user_data
){
	GPtrArray *sent;

	(void)controller;
	(void)local_path;
	sent = user_data;
	g_ptr_array_add(sent, lattice_event_data_copy(data));
}

static gchar *
write_bytes(
	const gchar *name,
	gsize        size
){
	g_autofree gchar *data = g_malloc0(size);
	gchar *path;

	path = g_build_filename(g_get_tmp_dir(), name, NULL);
	g_assert_true(g_file_set_contents(path, data, (gssize)size, NULL));
	return path;
}

static void
test_controller(void)
{
	g_autoptr(LatticeStickerPack) pack = emoticon_pack();
	g_autoptr(GListModel) packs = packs_of(pack);
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_event_data_free);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	g_autoptr(GListModel) results = NULL;
	g_autoptr(LatticeSticker) big = NULL;
	g_autofree gchar *path = NULL;
	LatticeEventData *data;
	guint before;

	controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);
	g_signal_connect(controller, "outgoing", G_CALLBACK(on_outgoing), sent);
	lattice_chat_controller_set_custom_emoji(controller, packs);
	g_assert_true(lattice_chat_controller_get_custom_emoji(controller) == packs);

	/* completion gets the controller's packs */
	lattice_chat_controller_update_completion(controller, completion);
	results = lattice_composer_completion_complete(completion, ":part", 5, 5);
	g_assert_cmpuint(g_list_model_get_n_items(results), >=, 1);

	/* plain text with an emoji: body keeps the shortcode, HTML the image */
	g_assert_true(lattice_chat_controller_send_text(controller, "yay :party:", NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(sent->len, ==, 1);
	data = g_ptr_array_index(sent, 0);
	g_assert_cmpstr(data->body, ==, "yay :party:");
	g_assert_nonnull(data->formatted_body);
	g_assert_nonnull(strstr(data->formatted_body, "<img data-mx-emoticon src=\"mxc://mock.test/party\""));

	/* Markdown and an emoji together */
	g_assert_true(lattice_chat_controller_send_text(controller, "**big** :party:", NULL, &error));
	data = g_ptr_array_index(sent, 1);
	g_assert_nonnull(strstr(data->formatted_body, "<strong>big</strong>"));
	g_assert_nonnull(strstr(data->formatted_body, "data-mx-emoticon"));

	/* no emoji: no formatted body made up */
	g_assert_true(lattice_chat_controller_send_text(controller, "nothing :here:", NULL, &error));
	data = g_ptr_array_index(sent, 2);
	g_assert_null(data->formatted_body);

	/* a reaction with one: its picture is the key, its name what is said */
	{
		g_autoptr(LatticeEventData) theirs = lattice_event_data_new("$theirs", "@bob:mock.test", 1000,
		                                                            LATTICE_TIMELINE_ITEM_KIND_TEXT);
		g_autofree gchar *feedback = NULL;
		g_autofree gchar *key = lattice_chat_controller_find_reaction_key(controller, ":party:");
		g_autofree gchar *unicode = lattice_chat_controller_find_reaction_key(controller, ":rocket:");
		g_autofree gchar *none = lattice_chat_controller_find_reaction_key(controller, ":no_such_emoji:");
		g_autofree gchar *colon = lattice_chat_controller_find_reaction_key(controller, ":");
		g_autofree gchar *name = lattice_chat_controller_describe_reaction(controller, "mxc://mock.test/party");
		g_autofree gchar *unknown = lattice_chat_controller_describe_reaction(controller, "mxc://else.test/other");

		g_assert_cmpstr(key, ==, "mxc://mock.test/party");
		g_assert_cmpstr(unicode, ==, "\xf0\x9f\x9a\x80");
		g_assert_null(none);
		g_assert_null(colon);
		g_assert_cmpstr(name, ==, ":party:");
		g_assert_cmpstr(unknown, ==, "custom emoji");

		lattice_event_data_set_body(theirs, "hello", NULL);
		lattice_timeline_model_append_event(timeline, theirs);
		g_assert_true(lattice_chat_controller_send_text(controller, "/react :party:", &feedback, &error));
		g_assert_no_error(error);
		data = g_ptr_array_index(sent, sent->len - 1);
		g_assert_cmpint(data->relation, ==, LATTICE_EVENT_RELATION_ANNOTATION);
		g_assert_cmpstr(data->relates_to, ==, "$theirs");
		g_assert_cmpstr(data->reaction_key, ==, "mxc://mock.test/party");
		g_assert_cmpstr(feedback, ==, "Reacted with :party:");
		/* its name goes along; an emoji needs none */
		g_assert_cmpstr(data->reaction_shortcode, ==, "party");
		g_assert_true(lattice_chat_controller_toggle_reaction(controller, "$theirs", unicode, &error));
		g_assert_null(((LatticeEventData *)g_ptr_array_index(sent, sent->len - 1))->reaction_shortcode);
		before = sent->len;
		g_assert_false(lattice_chat_controller_toggle_reaction(controller, "$theirs", "mxc://mock.test/a?b", &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		g_assert_cmpuint(sent->len, ==, before);
	}

	/* the upload limit refuses before anything is queued */
	lattice_chat_controller_set_upload_limit(controller, 1000);
	g_assert_cmpuint(lattice_chat_controller_get_upload_limit(controller), ==, 1000);
	path = write_bytes("big.bin", 5000);
	before = sent->len;
	g_assert_false(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_assert_nonnull(strstr(error->message, "1.0"));
	g_clear_error(&error);
	g_assert_cmpuint(sent->len, ==, before);
	g_assert_null(lattice_chat_controller_get_last_failed(controller));
	/* a local sticker image over the limit too */
	big = lattice_sticker_new("huge", &error);
	lattice_sticker_set_path(big, path);
	lattice_sticker_set_info(big, "image/png", 10, 10, 5000);
	g_assert_false(lattice_chat_controller_send_sticker(controller, big, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_assert_cmpuint(sent->len, ==, before);
	/* under the limit it goes */
	lattice_chat_controller_set_upload_limit(controller, 0);
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_cmpuint(sent->len, ==, before + 1);
	g_unlink(path);

	/* the size check itself */
	g_assert_true(lattice_media_check_upload_size(10, 0, NULL));
	g_assert_true(lattice_media_check_upload_size(10, 10, NULL));
	g_assert_false(lattice_media_check_upload_size(11, 10, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
}

/* ── the account: packs from the server ──────────────────────────────── */

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

static void
fixture_init(
	Fixture  *f,
	gboolean  async_uploads,
	guint64   limit
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, "emotes-sync.json", NULL);
	g_autofree gchar *body = NULL;
	LatticeAccountManager *manager;

	f->th = th_server_new(FALSE);
	if (limit > 0)
	{
		g_autofree gchar *config = g_strdup_printf("{\"m.upload.size\":%" G_GUINT64_FORMAT "}", limit);

		mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/client/v1/media/config", 200, config, NULL,
		                             NULL);
		mock_homeserver_add_response(f->th->mock, "GET", "/_matrix/media/v3/config", 200, config, NULL, NULL);
	}
	if (async_uploads)
	{
		mock_homeserver_add_response(f->th->mock, "POST", "/_matrix/media/v1/create", 200,
		                             "{\"content_uri\":\"mxc://mock.test/reserved1\"}", NULL, NULL);
		mock_homeserver_add_response(f->th->mock, "PUT", "/_matrix/media/v3/upload/*", 200, "{}", NULL, NULL);
	}
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	g_assert_true(g_file_get_contents(path, &body, NULL, NULL));
	th_push_sync(f->th, TH_ALICE_TOKEN, body);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(30);
	th_settle(f->account);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* A reaction of @who to "$t" with @key, called @shortcode. */
static void
react_as(
	LatticeTimelineModel *timeline,
	const gchar          *who,
	const gchar          *key,
	const gchar          *shortcode
){
	g_autofree gchar *id = g_strconcat("$", who, key, NULL);
	g_autoptr(LatticeEventData) data = lattice_event_data_new(id, who, 2000, LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_ANNOTATION, "$t", key);
	lattice_event_data_set_reaction_shortcode(data, shortcode);
	lattice_timeline_model_append_event(timeline, data);
}

/* What hovering says of the reaction with @key, and which part is names. */
static void
assert_reactors(
	LatticeChatController *controller,
	const gchar           *key,
	const gchar           *names,
	const gchar           *what
){
	LatticeTimelineItem *item = lattice_timeline_model_lookup(lattice_chat_controller_get_timeline(controller), "$t", NULL);
	GListModel *reactions = lattice_timeline_item_get_reactions(item);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(reactions); i++)
	{
		g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);
		g_autofree gchar *text = NULL;
		g_autofree gchar *expected = g_strconcat(names, " reacted with ", what, NULL);
		gsize len = 0;

		if (g_strcmp0(lattice_reaction_get_key(r), key) != 0)
			continue;
		text = lattice_chat_controller_describe_reactors(controller, r, &len);
		g_assert_cmpstr(text, ==, expected);
		g_assert_cmpuint(len, ==, strlen(names));
		return;
	}
	g_assert_not_reached();
}

/* who reacted, and with what */
static void
test_reactors(void)
{
	static const gchar thumbs[] = "\xf0\x9f\x91\x8d";
	g_autoptr(LatticeStickerPack) pack = emoticon_pack();
	g_autoptr(GListModel) packs = packs_of(pack);
	g_autoptr(GListStore) members = g_list_store_new(LATTICE_TYPE_MEMBER);
	g_autoptr(LatticeTimelineModel) timeline = lattice_timeline_model_new("@me:mock.test");
	g_autoptr(LatticeChatController) controller = lattice_chat_controller_new("!r:mock.test", timeline, NULL, NULL);
	g_autoptr(LatticeEventData) message = lattice_event_data_new("$t", "@bob:mock.test", 1000,
	                                                            LATTICE_TIMELINE_ITEM_KIND_TEXT);
	guint i;

	lattice_event_data_set_body(message, "hello", NULL);
	lattice_timeline_model_append_event(timeline, message);

	/* a name comes with the member list, a pack's when it is there: both
	 * after the reaction */
	react_as(timeline, "@zoe:mock.test", "mxc://mock.test/party", NULL);
	assert_reactors(controller, "mxc://mock.test/party", "@zoe:mock.test", "a custom emoji");
	{
		static const gchar *const who[][2] = {
			{ "@zoe:mock.test", "Zoe" }, { "@bob:mock.test", "<b>Bob</b> & co" }, { "@me:mock.test", "Myself" },
			{ "@amy:mock.test", "Amy" },
		};

		for (i = 0; i < G_N_ELEMENTS(who); i++)
		{
			g_autoptr(LatticeMember) member = lattice_member_new(who[i][0], who[i][1], NULL);

			g_list_store_append(members, member);
		}
	}
	lattice_chat_controller_set_members(controller, G_LIST_MODEL(members));
	lattice_chat_controller_set_custom_emoji(controller, packs);
	assert_reactors(controller, "mxc://mock.test/party", "Zoe", ":party:");

	/* the user first, the others by name; text stays text */
	react_as(timeline, "@bob:mock.test", "mxc://mock.test/party", "bobs_name_for_it");
	assert_reactors(controller, "mxc://mock.test/party", "<b>Bob</b> & co and Zoe", ":party:");
	react_as(timeline, "@me:mock.test", "mxc://mock.test/party", NULL);
	react_as(timeline, "@amy:mock.test", "mxc://mock.test/party", NULL);
	assert_reactors(controller, "mxc://mock.test/party", "You, <b>Bob</b> & co, Amy and Zoe", ":party:");

	/* a picture no pack has: what the first who named it calls it, when
	 * that is a name at all */
	react_as(timeline, "@bob:mock.test", "mxc://else.test/x", "<img src=x>");
	assert_reactors(controller, "mxc://else.test/x", "<b>Bob</b> & co", "a custom emoji");
	react_as(timeline, "@zoe:mock.test", "mxc://else.test/x", ":ack:");
	react_as(timeline, "@amy:mock.test", "mxc://else.test/x", "other");
	assert_reactors(controller, "mxc://else.test/x", "<b>Bob</b> & co, Amy and Zoe", ":ack:");

	/* an emoji by its name, any other text as it is; a name sent with one
	 * is not believed */
	react_as(timeline, "@me:mock.test", thumbs, "thumbs_down");
	assert_reactors(controller, thumbs, "You", ":thumbs_up:");
	react_as(timeline, "@amy:mock.test", "<i>lol</i>", NULL);
	assert_reactors(controller, "<i>lol</i>", "Amy", "<i>lol</i>");

	/* many: eleven are named, of more only ten */
	for (i = 0; i < 12; i++)
	{
		g_autofree gchar *id = g_strdup_printf("@u%02u:mock.test", i);

		react_as(timeline, id, "many", NULL);
		if (i == 10)
			assert_reactors(controller, "many", "@u00:mock.test, @u01:mock.test, @u02:mock.test, @u03:mock.test, "
			                "@u04:mock.test, @u05:mock.test, @u06:mock.test, @u07:mock.test, @u08:mock.test, "
			                "@u09:mock.test and @u10:mock.test", "many");
	}
	assert_reactors(controller, "many", "@u00:mock.test, @u01:mock.test, @u02:mock.test, @u03:mock.test, "
	                "@u04:mock.test, @u05:mock.test, @u06:mock.test, @u07:mock.test, @u08:mock.test, "
	                "@u09:mock.test and 2 others", "many");
}

static LatticeStickerPack *
pack_at(
	GListModel *packs,
	guint       i
){
	LatticeStickerPack *pack;

	pack = g_list_model_get_item(packs, i);
	g_object_unref(pack); /* the model keeps it */
	return pack;
}

/* The packs an account has besides its own and its rooms': lattice's, once
 * its pictures are on a server. */
static guint
n_builtin(void)
{
	return lattice_sticker_pack_get_builtin() != NULL ? 1 : 0;
}

/*
 * The emoji that come with lattice: in every room, after everyone's own,
 * sent by their address, and shown without asking a server for them.
 */
static void
test_builtin(void)
{
	Fixture f = { 0 };
	LatticeStickerPack *pack = lattice_sticker_pack_get_builtin();
	LatticeChatController *controller;
	GListModel *stickers;
	GListModel *packs;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	const gchar *last = NULL;
	guint i;

	if (pack == NULL)
	{
		g_test_skip("the built-in emoji are on no server yet");
		return;
	}
	g_assert_true(lattice_sticker_pack_get_builtin() == pack);
	g_assert_cmpint(lattice_sticker_pack_get_source(pack), ==, LATTICE_STICKER_PACK_SOURCE_BUILTIN);
	stickers = lattice_sticker_pack_get_stickers(pack);

	fixture_init(&f, FALSE, 0);
	packs = lattice_account_get_emote_packs(f.account, PLAIN_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(packs) == 3);
	g_assert_cmpint(lattice_sticker_pack_get_source(pack_at(packs, 0)), ==, LATTICE_STICKER_PACK_SOURCE_USER);
	g_assert_true(pack_at(packs, 2) == pack);
	{
		/* they are for text and reactions, and nobody's to change */
		g_autoptr(GListModel) picker = lattice_app_get_sticker_packs(f.app, PLAIN_ROOM, LATTICE_STICKER_USAGE_STICKER);
		g_autoptr(GListModel) own = lattice_account_list_own_emoji(f.account, PLAIN_ROOM);

		for (i = 0; i < g_list_model_get_n_items(picker); i++)
			g_assert_true(pack_at(picker, i) != pack);
		for (i = 0; i < g_list_model_get_n_items(own); i++)
			g_assert_true(pack_at(own, i) != pack);
	}

	/* every picture is here, is one, and no server was asked */
	for (i = 0; i < g_list_model_get_n_items(stickers); i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);
		g_autoptr(GBytes) bytes = NULL;
		g_autofree gchar *mimetype = NULL;
		GAsyncResult *result = NULL;

		last = lattice_sticker_get_url(sticker);
		lattice_account_download_media_async(f.account, last, 64, 64, NULL, mock_store_result, &result);
		mock_await(&result);
		bytes = lattice_account_download_media_finish(f.account, result, &mimetype, &error);
		g_object_unref(result);
		g_assert_no_error(error);
		g_assert_cmpint((gint64)g_bytes_get_size(bytes), ==, lattice_sticker_get_size(sticker));
		g_assert_cmpstr(mimetype, ==, lattice_sticker_get_mimetype(sticker));
		if (text == NULL)
			text = g_strdup_printf("look :%s:", lattice_sticker_get_shortcode(sticker));
		if (i == 0)
			g_object_set_data_full(G_OBJECT(f.account), "test-first", g_strdup(last), g_free);
	}
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v1/media/download/"), ==, 0);
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v1/media/thumbnail/"), ==, 0);

	/* a message carries the address, for the clients that have no such emoji */
	controller = lattice_app_get_chat_controller(f.app, PLAIN_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, text, NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" PLAIN_ROOM "/send/m.room.message/") == 1);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" PLAIN_ROOM "/send/")->body,
	                        g_object_get_data(G_OBJECT(f.account), "test-first")));
	fixture_clear(&f);
}

static void
test_account_sources(void)
{
	Fixture f = { 0 };
	GListModel *packs;
	GListModel *plain;
	g_autoptr(GListModel) stickers = NULL;
	g_autoptr(GListModel) emoji = NULL;
	g_autoptr(GError) error = NULL;
	LatticeStickerPack *pack;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeChatController *controller;

	fixture_init(&f, FALSE, 0);
	packs = lattice_account_get_emote_packs(f.account, EMO_ROOM);
	/* the user's pack, the room's two, the enabled room's: four */
	TH_WAIT_UNTIL(g_list_model_get_n_items(packs) == 4 + n_builtin());
	pack = pack_at(packs, 0);
	g_assert_cmpint(lattice_sticker_pack_get_source(pack), ==, LATTICE_STICKER_PACK_SOURCE_USER);
	g_assert_cmpstr(lattice_sticker_pack_get_display_name(pack), ==, "Mine");
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "wave"));
	/* the http image was refused */
	g_assert_null(lattice_sticker_pack_lookup(pack, "evil"));
	pack = pack_at(packs, 1);
	g_assert_cmpint(lattice_sticker_pack_get_source(pack), ==, LATTICE_STICKER_PACK_SOURCE_ROOM);
	g_assert_cmpstr(lattice_sticker_pack_get_room_id(pack), ==, EMO_ROOM);
	g_assert_cmpstr(lattice_sticker_pack_get_state_key(pack), ==, "");
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "blob"));
	pack = pack_at(packs, 2);
	g_assert_cmpstr(lattice_sticker_pack_get_state_key(pack), ==, "cats");
	pack = pack_at(packs, 3);
	g_assert_cmpstr(lattice_sticker_pack_get_room_id(pack), ==, OTHER_ROOM);
	g_assert_nonnull(lattice_sticker_pack_lookup(pack, "far"));
	/* the same model each time */
	g_assert_true(lattice_account_get_emote_packs(f.account, EMO_ROOM) == packs);

	/* another room: the user's and the enabled pack only */
	plain = lattice_account_get_emote_packs(f.account, PLAIN_ROOM);
	g_assert_cmpuint(g_list_model_get_n_items(plain), ==, 2 + n_builtin());
	g_assert_true(lattice_account_get_emote_room_enabled(f.account, OTHER_ROOM, ""));
	g_assert_false(lattice_account_get_emote_room_enabled(f.account, EMO_ROOM, ""));
	g_assert_true(lattice_account_can_publish_room_pack(f.account, EMO_ROOM));
	g_assert_false(lattice_account_can_publish_room_pack(f.account, OTHER_ROOM));
	g_assert_false(lattice_account_can_publish_room_pack(f.account, "!nowhere:mock.test"));

	/* the picker: stickers vs emoji */
	stickers = lattice_app_get_sticker_packs(f.app, EMO_ROOM, LATTICE_STICKER_USAGE_STICKER);
	emoji = lattice_app_get_sticker_packs(f.app, EMO_ROOM, LATTICE_STICKER_USAGE_EMOTICON);
	g_assert_cmpuint(g_list_model_get_n_items(stickers), >=, 1);
	g_assert_cmpuint(g_list_model_get_n_items(emoji), >=, 3);
	{
		g_autoptr(GListModel) found = lattice_sticker_packs_search(stickers, "cat", LATTICE_STICKER_USAGE_STICKER, 5);
		g_autoptr(GListModel) none = lattice_sticker_packs_search(emoji, "cat", LATTICE_STICKER_USAGE_EMOTICON, 5);

		g_assert_cmpuint(g_list_model_get_n_items(found), ==, 1);
		g_assert_cmpuint(g_list_model_get_n_items(none), ==, 0);
	}

	/* the room's controller sends the room's emoji inline */
	controller = lattice_app_get_chat_controller(f.app, EMO_ROOM);
	g_assert_true(lattice_chat_controller_get_custom_emoji(controller) == packs);
	g_assert_true(lattice_chat_controller_send_text(controller, "look :blob:", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/") == 1);
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/")->body,
	                        "data-mx-emoticon"));
	g_assert_nonnull(strstr(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/")->body,
	                        "mxc://mock.test/blob"));

	/* the inbound emoji in the timeline: an EMOTE run, the hostile size gone */
	timeline = lattice_account_get_timeline(f.account, EMO_ROOM);
	item = lattice_timeline_model_lookup(timeline, "$m1", NULL);
	g_assert_nonnull(item);
	g_assert_cmpuint(count_emote_spans(lattice_timeline_item_get_rich_text(item), "mxc://mock.test/blob"), ==, 1);
	g_assert_null(strstr(lattice_rich_text_get_html(lattice_timeline_item_get_rich_text(item)), "9999"));

	/* stickers.show_room_packs off: only the user's pack, updated in place */
	g_assert_true(lattice_config_set_boolean(f.config, "stickers.show_room_packs", FALSE, &error));
	{
		/* a change of the account data refreshes; push an unrelated one */
		th_push_sync(f.th, TH_ALICE_TOKEN,
		             "{\"next_batch\":\"e2\",\"account_data\":{\"events\":[{\"type\":\"im.ponies.emote_rooms\","
		             "\"content\":{\"rooms\":{}}}]}}");
		TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
		th_spin(30);
	}
	g_assert_cmpuint(g_list_model_get_n_items(packs), ==, 1 + n_builtin());
	g_assert_cmpint(lattice_sticker_pack_get_source(pack_at(packs, 0)), ==, LATTICE_STICKER_PACK_SOURCE_USER);
	g_assert_false(lattice_account_get_emote_room_enabled(f.account, OTHER_ROOM, ""));
	fixture_clear(&f);
}

/* ── publishing and enabling ─────────────────────────────────────────── */

static void
publish(
	Fixture             *f,
	LatticeStickerPack  *pack,
	const gchar         *room_id,
	const gchar         *state_key,
	GError             **error,
	gboolean            *ok
){
	GAsyncResult *result = NULL;

	lattice_account_publish_sticker_pack_async(f->account, pack, room_id, state_key, NULL, mock_store_result,
	                                           &result);
	mock_await(&result);
	*ok = lattice_account_publish_sticker_pack_finish(f->account, result, error);
	g_object_unref(result);
}

/* The reaction of "$m" with @key, or NULL. */
static LatticeReaction *
reaction_of(
	LatticeTimelineModel *timeline,
	const gchar          *key
){
	LatticeTimelineItem *item = lattice_timeline_model_lookup(timeline, "$m", NULL);
	GListModel *reactions = item != NULL ? lattice_timeline_item_get_reactions(item) : NULL;
	guint i;

	for (i = 0; reactions != NULL && i < g_list_model_get_n_items(reactions); i++)
	{
		LatticeReaction *r = g_list_model_get_item(reactions, i);

		g_object_unref(r); /* the item keeps it */
		if (g_strcmp0(lattice_reaction_get_key(r), key) == 0)
			return r;
	}
	return NULL;
}

/* the name of a custom emoji in a reaction, from the server and to it */
static void
test_reaction_names(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	JsonObject *body;

	fixture_init(&f, FALSE, 0);
	timeline = lattice_account_get_timeline(f.account, EMO_ROOM);
	controller = lattice_app_get_chat_controller(f.app, EMO_ROOM);
	g_assert_nonnull(controller);
#define REACTS(id, key, more) \
	"{\"type\":\"m.reaction\",\"sender\":\"@bob:mock.test\",\"event_id\":\"" id "\",\"origin_server_ts\":901,\"content\":{" \
	more "\"m.relates_to\":{\"rel_type\":\"m.annotation\",\"event_id\":\"$m\",\"key\":\"" key "\"}}}"
	th_push_sync(f.th, TH_ALICE_TOKEN, "{\"next_batch\":\"r1\",\"rooms\":{\"join\":{\"" EMO_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"m.room.message\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$m\",\"origin_server_ts\":900,"
		"\"content\":{\"msgtype\":\"m.text\",\"body\":\"hi\"}},"
		REACTS("$r1", "mxc://else.test/a", "\"shortcode\":\":ack:\",") ","
		REACTS("$r2", "mxc://else.test/b", "\"com.beeper.reaction.shortcode\":\"nack\",") ","
		REACTS("$r3", "mxc://else.test/c", "\"shortcode\":{\"a\":[1]},\"com.beeper.reaction.shortcode\":7,") ","
		REACTS("$r4", "mxc://else.test/d", "\"shortcode\":\"two words\",") ","
		REACTS("$r5", "ok", "\"shortcode\":\"not_ok\",")
		"]}}}}}");
#undef REACTS
	TH_WAIT_UNTIL(reaction_of(timeline, "ok") != NULL && reaction_of(timeline, "mxc://else.test/d") != NULL);
	g_assert_cmpstr(lattice_reaction_get_shortcode(reaction_of(timeline, "mxc://else.test/a")), ==, "ack");
	g_assert_cmpstr(lattice_reaction_get_shortcode(reaction_of(timeline, "mxc://else.test/b")), ==, "nack");
	g_assert_null(lattice_reaction_get_shortcode(reaction_of(timeline, "mxc://else.test/c")));
	g_assert_null(lattice_reaction_get_shortcode(reaction_of(timeline, "mxc://else.test/d")));
	g_assert_null(lattice_reaction_get_shortcode(reaction_of(timeline, "ok")));

	/* sent: the picture as the key, the name beside it */
	{
		g_autofree gchar *key = lattice_chat_controller_find_reaction_key(controller, ":blob:");

		g_assert_nonnull(key);
		g_assert_true(lattice_chat_controller_toggle_reaction(controller, "$m", key, &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.reaction/") != NULL);
		body = body_object_of(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.reaction/"), parser);
		g_assert_cmpstr(json_object_get_string_member(body, "shortcode"), ==, ":blob:");
		g_assert_cmpstr(json_object_get_string_member(body, "com.beeper.reaction.shortcode"), ==, ":blob:");
		body = json_object_get_object_member(body, "m.relates_to");
		g_assert_cmpstr(json_object_get_string_member(body, "key"), ==, key);
		g_assert_cmpstr(json_object_get_string_member(body, "event_id"), ==, "$m");
		g_assert_cmpstr(json_object_get_string_member(body, "rel_type"), ==, "m.annotation");
		TH_WAIT_UNTIL(reaction_of(timeline, key) != NULL && lattice_reaction_get_mine(reaction_of(timeline, key)));
		g_assert_cmpstr(lattice_reaction_get_shortcode(reaction_of(timeline, key)), ==, "blob");
	}
	fixture_clear(&f);
}

static void
test_publish(void)
{
	Fixture f = { 0 };
	g_autoptr(LatticeStickerPack) pack = NULL;
	g_autoptr(LatticeSticker) local = NULL;
	g_autoptr(LatticeSticker) remote = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *path = NULL;
	static const guint8 png[] = {
		0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
		0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 2, 0, 0, 0, 2, 8, 2, 0, 0, 0, 0, 0, 0, 0,
		0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82
	};
	const MockRequest *put;
	JsonObject *body;
	JsonObject *images;
	GAsyncResult *result = NULL;
	guint requests;
	gboolean ok;

	fixture_init(&f, FALSE, 0);
	path = g_build_filename(g_get_tmp_dir(), "frog.png", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)png, sizeof png, NULL));
	pack = lattice_sticker_pack_new("frogs", "Frogs", &error);
	lattice_sticker_pack_set_usage(pack, LATTICE_STICKER_USAGE_EMOTICON);
	local = lattice_sticker_new("frog", &error);
	lattice_sticker_set_path(local, path);
	lattice_sticker_set_body(local, "A frog");
	g_assert_true(lattice_sticker_pack_add_sticker(pack, local, &error));
	remote = lattice_sticker_new("toad", &error);
	g_assert_true(lattice_sticker_set_url(remote, "mxc://mock.test/toad", &error));
	g_assert_true(lattice_sticker_pack_add_sticker(pack, remote, &error));

	/* to the account: one upload, then the account data */
	publish(&f, pack, NULL, NULL, &error, &ok);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/user/");
	g_assert_nonnull(put);
	g_assert_true(g_str_has_suffix(put->path, "/account_data/im.ponies.user_emotes"));
	body = body_object_of(put, parser);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(body, "pack"), "display_name"), ==,
	                "Frogs");
	images = json_object_get_object_member(body, "images");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "frog"), "url"), ==,
	                "mxc://mock.test/up1");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "frog"), "body"), ==,
	                "A frog");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "toad"), "url"), ==,
	                "mxc://mock.test/toad");

	/* to a room: the image is not uploaded again; a state event */
	publish(&f, pack, EMO_ROOM, "frogs", &error, &ok);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/state/im.ponies.room_emotes/frogs");
	g_assert_nonnull(put);
	body = body_object_of(put, parser);
	images = json_object_get_object_member(body, "images");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "frog"), "url"), ==,
	                "mxc://mock.test/up1");

	/* a room where we may not: refused, nothing sent, nothing uploaded */
	requests = mock_homeserver_count(f.th->mock, NULL);
	publish(&f, pack, OTHER_ROOM, "", &error, &ok);
	g_assert_false(ok);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" OTHER_ROOM "/state/"));
	(void)requests;

	/* deleting a room pack: an empty state content; refused where we may not */
	lattice_account_delete_room_pack_async(f.account, EMO_ROOM, "frogs", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_publish_sticker_pack_finish(f.account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/state/im.ponies.room_emotes/frogs");
	g_assert_cmpstr(put->body, ==, "{}");
	lattice_account_delete_room_pack_async(f.account, OTHER_ROOM, "", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_publish_sticker_pack_finish(f.account, result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_null(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" OTHER_ROOM "/state/"));

	/* enabling a room pack everywhere */
	lattice_account_set_emote_room_enabled_async(f.account, EMO_ROOM, "frogs", TRUE, NULL, mock_store_result,
	                                             &result);
	mock_await(&result);
	g_assert_true(lattice_account_set_emote_room_enabled_finish(f.account, result, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	put = th_last_prefix(f.th, "PUT", "/_matrix/client/v3/user/");
	g_assert_true(g_str_has_suffix(put->path, "/account_data/im.ponies.emote_rooms"));
	body = body_object_of(put, parser);
	g_assert_true(json_object_has_member(json_object_get_object_member(
		json_object_get_object_member(body, "rooms"), EMO_ROOM), "frogs"));
	/* the existing entry is kept */
	g_assert_true(json_object_has_member(json_object_get_object_member(body, "rooms"), OTHER_ROOM));
	g_unlink(path);
	fixture_clear(&f);
}

/* ── one emoji at a time ─────────────────────────────────────────────── */

static gboolean
change_done(
	Fixture       *f,
	GAsyncResult **result,
	GError       **error
){
	gboolean ok;

	mock_await(result);
	ok = lattice_account_change_emoji_finish(f->account, *result, error);
	g_clear_object(result);
	return ok;
}

static gboolean
add_emoji(
	Fixture      *f,
	const gchar  *room_id,
	const gchar  *shortcode,
	const gchar  *path,
	GError      **error
){
	GAsyncResult *result = NULL;

	lattice_account_add_emoji_async(f->account, room_id, shortcode, path, NULL, mock_store_result, &result);
	return change_done(f, &result, error);
}

static gboolean
remove_emoji(
	Fixture      *f,
	const gchar  *room_id,
	const gchar  *state_key,
	const gchar  *shortcode,
	GError      **error
){
	GAsyncResult *result = NULL;

	lattice_account_remove_emoji_async(f->account, room_id, state_key, shortcode, NULL, mock_store_result, &result);
	return change_done(f, &result, error);
}

/* The images of the last pack written to @path. */
static JsonObject *
images_put(
	Fixture     *f,
	JsonParser  *parser,
	const gchar *path
){
	const MockRequest *put = th_last_prefix(f->th, "PUT", path);

	g_assert_nonnull(put);
	return json_object_get_object_member(body_object_of(put, parser), "images");
}

#define USER_PACK_PUT "/_matrix/client/v3/user/@alice:mock.test/account_data/im.ponies.user_emotes"
#define EVERYWHERE_PUT "/_matrix/client/v3/user/@alice:mock.test/account_data/im.ponies.emote_rooms"
#define ROOM_PACK_PUT "/_matrix/client/v3/rooms/" EMO_ROOM "/state/im.ponies.room_emotes/"

/* Whether the last list of packs that are on everywhere has the one. */
static gboolean
enabled_put(
	Fixture     *f,
	JsonParser  *parser,
	const gchar *room_id,
	const gchar *state_key
){
	const MockRequest *put = th_last_prefix(f->th, "PUT", EVERYWHERE_PUT);
	JsonObject *rooms;

	if (put == NULL)
		return FALSE;
	rooms = json_object_get_object_member(body_object_of(put, parser), "rooms");
	return json_object_has_member(rooms, room_id) &&
	       json_object_has_member(json_object_get_object_member(rooms, room_id), state_key);
}

/* The user's emoji and the room's: "url" is one file, "twin" two that are
 * alike, "pet" one in another pack of the room; "wave" is another picture,
 * "odd" one of another size, "gone" one the server has lost; "solo" is
 * the user's only. */
static void
push_doubled(
	Fixture *f
){
	static const gchar *const pictures[][2] = {
		{ "mytwin", "the same bytes" }, { "roomtwin", "the same bytes" },
		{ "wave", "one wave" }, { "roomwave", "another" },
		{ "mygone", "still here" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(pictures); i++)
	{
		g_autofree gchar *now = g_strconcat("/_matrix/client/v1/media/download/mock.test/", pictures[i][0], NULL);
		g_autofree gchar *old = g_strconcat("/_matrix/media/v3/download/mock.test/", pictures[i][0], NULL);

		mock_homeserver_add_response(f->th->mock, "GET", now, 200, pictures[i][1], NULL, NULL);
		mock_homeserver_add_response(f->th->mock, "GET", old, 200, pictures[i][1], NULL, NULL);
	}
	th_push_sync(f->th, TH_ALICE_TOKEN,
		"{\"next_batch\":\"d1\",\"account_data\":{\"events\":[{\"type\":\"im.ponies.user_emotes\",\"content\":{"
		"\"pack\":{\"display_name\":\"Mine\",\"usage\":[\"emoticon\"]},\"images\":{"
		"\"url\":{\"url\":\"mxc://mock.test/blob\"},"
		"\"twin\":{\"url\":\"mxc://mock.test/mytwin\",\"info\":{\"size\":14}},"
		"\"pet\":{\"url\":\"mxc://mock.test/pet\"},"
		"\"wave\":{\"url\":\"mxc://mock.test/wave\"},"
		"\"odd\":{\"url\":\"mxc://mock.test/myodd\",\"info\":{\"size\":10}},"
		"\"gone\":{\"url\":\"mxc://mock.test/mygone\"},"
		"\"solo\":{\"url\":\"mxc://mock.test/solo\",\"body\":\"Solo\",\"info\":{\"w\":64,\"h\":64}}}}}]},"
		"\"rooms\":{\"join\":{\"" EMO_ROOM "\":{\"timeline\":{\"events\":["
		"{\"type\":\"im.ponies.room_emotes\",\"state_key\":\"\",\"sender\":\"@alice:mock.test\",\"event_id\":\"$d1\","
		"\"origin_server_ts\":300,\"content\":{\"pack\":{\"display_name\":\"Room emoji\"},\"images\":{"
		"\"blob\":{\"url\":\"mxc://mock.test/blob\"},"
		"\"url\":{\"url\":\"mxc://mock.test/blob\"},"
		"\"twin\":{\"url\":\"mxc://mock.test/roomtwin\",\"info\":{\"size\":14}},"
		"\"wave\":{\"url\":\"mxc://mock.test/roomwave\"},"
		"\"odd\":{\"url\":\"mxc://mock.test/roomodd\",\"info\":{\"size\":11}},"
		"\"gone\":{\"url\":\"mxc://mock.test/roomgone\"}}}},"
		"{\"type\":\"im.ponies.room_emotes\",\"state_key\":\"pets\",\"sender\":\"@alice:mock.test\","
		"\"event_id\":\"$d2\",\"origin_server_ts\":301,\"content\":{\"pack\":{\"display_name\":\"Pets\"},\"images\":{"
		"\"pet\":{\"url\":\"mxc://mock.test/pet\"}}}}],\"limited\":false}}}}}");
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	(void)lattice_account_get_emote_packs(f->account, EMO_ROOM);
	TH_WAIT_UNTIL(lattice_account_can_publish_room_pack(f->account, EMO_ROOM));
	th_spin(100);
}

static gint
by_name(
	gconstpointer a,
	gconstpointer b
){
	return strcmp(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* A pack keeps no order: @expected is sorted. */
static void
assert_names(
	gchar       **names,
	const gchar  *expected
){
	g_autofree gchar *text = NULL;

	g_assert_nonnull(names);
	qsort(names, g_strv_length(names), sizeof *names, by_name);
	text = g_strjoinv(" ", names);
	g_assert_cmpstr(text, ==, expected);
	g_strfreev(names);
}

static gboolean
share_emoji(
	Fixture             *f,
	const gchar         *room_id,
	const gchar * const *names,
	GError             **error
){
	GAsyncResult *result = NULL;

	lattice_account_share_emoji_async(f->account, room_id, names, NULL, mock_store_result, &result);
	return change_done(f, &result, error);
}

static gboolean
remove_doubled(
	Fixture             *f,
	const gchar         *room_id,
	const gchar * const *names,
	GError             **error
){
	GAsyncResult *result = NULL;

	lattice_account_remove_doubled_emoji_async(f->account, room_id, names, NULL, mock_store_result, &result);
	return change_done(f, &result, error);
}

/* the user's own emoji for everyone in a room */
static void
test_share_emoji(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *taken[] = { "wave", "pet", "nobody", NULL };
	g_autoptr(GString) many = g_string_new(NULL);
	JsonObject *images;
	JsonObject *image;
	guint puts;
	guint i;

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);
	push_doubled(&f);
	assert_names(lattice_account_list_emoji_to_share(f.account, EMO_ROOM), "solo");
	assert_names(lattice_account_list_emoji_to_share(f.account, OTHER_ROOM), "");
	assert_names(lattice_account_list_emoji_to_share(f.account, NULL), "");

	/* refused with nothing written: a room we may not change, only names
	 * that are taken (also in another pack of the room) or nobody's */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_false(share_emoji(&f, OTHER_ROOM, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(share_emoji(&f, EMO_ROOM, taken, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);

	/* out of the pickers, the room's packs are still there to change */
	{
		g_autoptr(GListModel) own = NULL;

		g_assert_true(lattice_config_set_boolean(f.config, "stickers.show_room_packs", FALSE, NULL));
		/* a change of the account data refreshes the lists */
		th_push_sync(f.th, TH_ALICE_TOKEN,
		             "{\"next_batch\":\"d1b\",\"account_data\":{\"events\":[{\"type\":\"im.ponies.emote_rooms\","
		             "\"content\":{\"rooms\":{}}}]}}");
		TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_account_get_emote_packs(f.account, EMO_ROOM)) ==
		              1 + n_builtin());
		own = lattice_account_list_own_emoji(f.account, EMO_ROOM);
		g_assert_cmpuint(g_list_model_get_n_items(own), ==, 4);
		g_assert_cmpstr(lattice_sticker_pack_get_room_id(pack_at(own, 1)), ==, EMO_ROOM);
	}

	/* the one it has not, beside what is there; nothing is uploaded, the
	 * user's pack is left alone, and the room's is on everywhere */
	g_assert_true(share_emoji(&f, EMO_ROOM, NULL, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.th->uploads, ==, 0);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts + 2);
	g_assert_null(th_last_prefix(f.th, "PUT", USER_PACK_PUT));
	g_assert_true(enabled_put(&f, parser, EMO_ROOM, ""));
	images = images_put(&f, parser, ROOM_PACK_PUT);
	g_assert_cmpuint(json_object_get_size(images), ==, 7);
	image = json_object_get_object_member(images, "solo");
	g_assert_cmpstr(json_object_get_string_member(image, "url"), ==, "mxc://mock.test/solo");
	g_assert_cmpstr(json_object_get_string_member(image, "body"), ==, "Solo");
	g_assert_cmpint(json_object_get_int_member(json_object_get_object_member(image, "info"), "w"), ==, 64);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "wave"), "url"), ==,
	                "mxc://mock.test/roomwave");
	/* at once again: the room has it, though no sync said so */
	g_assert_false(share_emoji(&f, EMO_ROOM, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* more than an event holds: refused here, nothing is written */
	g_string_append(many, "{\"next_batch\":\"d2\",\"account_data\":{\"events\":[{\"type\":\"im.ponies.user_emotes\","
	                      "\"content\":{\"images\":{");
	for (i = 0; i < 700; i++)
		g_string_append_printf(many, "%s\"many_%u\":{\"url\":\"mxc://mock.test/a_picture_with_a_rather_long_name_%u\"}",
		                       i > 0 ? "," : "", i, i);
	g_string_append(many, "}}}]}}");
	th_push_sync(f.th, TH_ALICE_TOKEN, many->str);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	th_spin(100);
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_false(share_emoji(&f, EMO_ROOM, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);
	fixture_clear(&f);
}

/* the user's copies of the room's emoji: only the same pictures go */
static void
test_doubled_emoji(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *others[] = { "wave", "odd", "gone", "solo", "nobody", NULL };
	const gchar *most[] = { "url", "twin", "pet", "wave", NULL };
	GAsyncResult *result = NULL;
	JsonObject *images;
	gchar **same = NULL;
	gchar **different = NULL;
	guint puts;

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);
	push_doubled(&f);
	assert_names(lattice_account_list_doubled_emoji(f.account, EMO_ROOM), "gone odd pet twin url wave");
	assert_names(lattice_account_list_doubled_emoji(f.account, OTHER_ROOM), "");

	/* comparing changes nothing */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	lattice_account_compare_emoji_async(f.account, EMO_ROOM, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_compare_emoji_finish(f.account, result, &same, &different, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	assert_names(same, "pet twin url");
	assert_names(different, "gone odd wave");
	/* two sizes are two pictures: not fetched */
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v1/media/download/mock.test/myodd") +
	                 th_count_prefix(f.th, "GET", "/_matrix/media/v3/download/mock.test/myodd"), ==, 0);
	lattice_account_compare_emoji_async(f.account, OTHER_ROOM, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_false(lattice_account_compare_emoji_finish(f.account, result, NULL, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_object(&result);

	/* what is not the same is not taken out, whoever asks */
	g_assert_false(remove_doubled(&f, EMO_ROOM, others, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_false(remove_doubled(&f, OTHER_ROOM, most, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);

	/* the packs that have them are switched on first, both of them, then
	 * the user's pack is written once, without the three */
	g_assert_true(remove_doubled(&f, EMO_ROOM, most, &error));
	g_assert_no_error(error);
	g_assert_true(enabled_put(&f, parser, EMO_ROOM, ""));
	g_assert_true(enabled_put(&f, parser, EMO_ROOM, "pets"));
	g_assert_true(enabled_put(&f, parser, OTHER_ROOM, ""));
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", EVERYWHERE_PUT), ==, 2);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", USER_PACK_PUT), ==, 1);
	g_assert_null(th_last_prefix(f.th, "PUT", ROOM_PACK_PUT));
	images = images_put(&f, parser, USER_PACK_PUT);
	g_assert_cmpuint(json_object_get_size(images), ==, 4);
	g_assert_true(json_object_has_member(images, "wave"));
	g_assert_true(json_object_has_member(images, "odd"));
	g_assert_true(json_object_has_member(images, "gone"));
	g_assert_true(json_object_has_member(images, "solo"));
	fixture_clear(&f);
}

/* when the room's emoji cannot be switched on everywhere, the user's stay */
static void
test_doubled_kept(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	const gchar *names[] = { "url", "twin", NULL };

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);
	push_doubled(&f);
	f.th->refuse_account_data = "/im.ponies.emote_rooms";
	g_assert_false(remove_doubled(&f, EMO_ROOM, names, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_null(th_last_prefix(f.th, "PUT", USER_PACK_PUT));
	/* and the account is not left busy */
	g_assert_true(remove_emoji(&f, NULL, NULL, "solo", &error));
	g_assert_no_error(error);
	fixture_clear(&f);
}

static void
test_add_emoji(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *logo = g_build_filename(g_getenv("LATTICE_TEST_SRCDIR"), "data", "logo.png", NULL);
	g_autofree gchar *text = g_build_filename(g_get_tmp_dir(), "not-a-picture.png", NULL);
	g_autofree gchar *large = g_build_filename(g_get_tmp_dir(), "large.gif", NULL);
	g_autofree guint8 *gif = g_malloc0(600 * 1024);
	GAsyncResult *first = NULL;
	GAsyncResult *second = NULL;
	JsonObject *images;
	JsonObject *image;
	guint puts;

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);

	/* beside what is there: the pack is written whole */
	g_assert_true(add_emoji(&f, NULL, "logo", logo, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	images = images_put(&f, parser, USER_PACK_PUT);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "wave"), "url"), ==,
	                "mxc://mock.test/wave");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "wave"), "body"), ==,
	                "Waving");
	image = json_object_get_object_member(images, "logo");
	g_assert_cmpstr(json_object_get_string_member(image, "url"), ==, "mxc://mock.test/up1");
	g_assert_cmpstr(json_array_get_string_element(json_object_get_array_member(image, "usage"), 0), ==, "emoticon");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(
		json_node_get_object(json_parser_get_root(parser)), "pack"), "display_name"), ==, "Mine");
#ifdef LATTICE_HAVE_PIXBUF
	/* 1024 pixels a side are 256 */
	image = json_object_get_object_member(image, "info");
	g_assert_cmpint(json_object_get_int_member(image, "w"), ==, 256);
	g_assert_cmpint(json_object_get_int_member(image, "h"), ==, 256);
#endif

	/* the next one keeps the last, whether or not a sync came between */
	g_assert_true(add_emoji(&f, NULL, "logo2", logo, &error));
	images = images_put(&f, parser, USER_PACK_PUT);
	g_assert_true(json_object_has_member(images, "wave"));
	g_assert_true(json_object_has_member(images, "logo"));
	g_assert_true(json_object_has_member(images, "logo2"));
	g_assert_true(add_emoji(&f, EMO_ROOM, "one", logo, &error));
	g_assert_true(add_emoji(&f, EMO_ROOM, "two", logo, &error));
	g_assert_no_error(error);
	images = images_put(&f, parser, ROOM_PACK_PUT);
	g_assert_true(json_object_has_member(images, "blob"));
	g_assert_true(json_object_has_member(images, "one"));
	g_assert_true(json_object_has_member(images, "two"));
	g_assert_cmpuint(f.th->uploads, ==, 4);

	/* refused with nothing uploaded or written: a name that is taken, one
	 * that is none, a room we may not change, what is not a picture, too
	 * large a one, none at all */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_false(add_emoji(&f, NULL, "wave", logo, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(add_emoji(&f, NULL, "a <b>", logo, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_false(add_emoji(&f, OTHER_ROOM, "mine", logo, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_true(g_file_set_contents(text, "<svg onload='x'/>", -1, NULL));
	g_assert_false(add_emoji(&f, NULL, "svg", text, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	memcpy(gif, "GIF89a\x40\x00\x40\x00", 10);
	g_assert_true(g_file_set_contents(large, (const gchar *)gif, 600 * 1024, NULL));
	g_assert_false(add_emoji(&f, NULL, "large", large, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	g_assert_false(add_emoji(&f, NULL, "gone", "/nonexistent/picture.png", &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_cmpuint(f.th->uploads, ==, 4);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);

	/* two at once: one is told to wait, none is lost */
	lattice_account_add_emoji_async(f.account, NULL, "early", logo, NULL, mock_store_result, &first);
	lattice_account_add_emoji_async(f.account, NULL, "late", logo, NULL, mock_store_result, &second);
	g_assert_false(change_done(&f, &second, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);
	g_assert_true(change_done(&f, &first, &error));
	g_assert_no_error(error);

	/* removing: that one alone, also from a pack with a name of its own */
	g_assert_true(remove_emoji(&f, NULL, NULL, "wave", &error));
	images = images_put(&f, parser, USER_PACK_PUT);
	g_assert_false(json_object_has_member(images, "wave"));
	g_assert_true(json_object_has_member(images, "logo"));
	g_assert_true(json_object_has_member(images, "early"));
	g_assert_true(remove_emoji(&f, EMO_ROOM, "cats", "cat", &error));
	g_assert_no_error(error);
	g_assert_nonnull(th_last_prefix(f.th, "PUT", ROOM_PACK_PUT "cats"));
	g_assert_false(remove_emoji(&f, NULL, NULL, "nobody", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_false(remove_emoji(&f, OTHER_ROOM, "", "far", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	g_unlink(text);
	g_unlink(large);
	fixture_clear(&f);
}

static gboolean
add_emojis(
	Fixture             *f,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	const gchar * const *paths,
	GError             **error
){
	GAsyncResult *result = NULL;

	lattice_account_add_emojis_async(f->account, room_id, shortcodes, paths, NULL, mock_store_result, &result);
	return change_done(f, &result, error);
}

/* "0/3 1/3 ": what emoji-progress told */
static void
on_emoji_progress(
	LatticeAccount *account,
	guint           done,
	guint           total,
	gpointer        user_data
){
	(void)account;
	g_string_append_printf(user_data, "%u/%u ", done, total);
}

/* several pictures are one change: all of them, or nothing */
static void
test_add_emojis(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) many = g_ptr_array_new();
	g_autofree gchar *logo = g_build_filename(g_getenv("LATTICE_TEST_SRCDIR"), "data", "logo-256x256.png", NULL);
	g_autofree gchar *text = g_build_filename(g_get_tmp_dir(), "no-picture.png", NULL);
	const gchar *three[] = { "a", "b", "c", NULL };
	const gchar *new_ones[] = { "d", "e", "f", NULL };
	const gchar *taken[] = { "d", "wave", "b", NULL };
	const gchar *twice[] = { "d", "e", "d", NULL };
	const gchar *invalid[] = { "d", "e f", "g", NULL };
	const gchar *none[] = { NULL };
	const gchar *paths[] = { logo, logo, logo, NULL };
	const gchar *two_paths[] = { logo, logo, NULL };
	const gchar *bad_paths[] = { logo, logo, text, NULL };
	g_autoptr(GString) progress = g_string_new(NULL);
	JsonObject *images;
	guint uploads;
	guint puts;
	guint i;

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);

	f.th->number_uploads = TRUE;
	g_signal_connect(f.account, "emoji-progress", G_CALLBACK(on_emoji_progress), progress);
	/* one write, with what was there */
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_true(add_emojis(&f, NULL, three, paths, &error));
	g_assert_no_error(error);
	/* told as they went, before the answer */
	g_assert_cmpstr(progress->str, ==, "0/3 1/3 2/3 3/3 ");
	g_assert_cmpuint(f.th->uploads, ==, 3);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts + 1);
	images = images_put(&f, parser, USER_PACK_PUT);
	g_assert_cmpuint(json_object_get_size(images), >=, 4);
	g_assert_true(json_object_has_member(images, "wave"));
	/* each name has its own picture, in the order given */
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "a"), "url"), ==,
	                "mxc://mock.test/up1");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(images, "c"), "url"), ==,
	                "mxc://mock.test/up3");
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_true(add_emojis(&f, EMO_ROOM, three, paths, &error));
	g_assert_no_error(error);
	/* the room's pack, and that it is on for the user in every room */
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts + 2);
	g_assert_true(enabled_put(&f, parser, EMO_ROOM, ""));
	g_assert_true(enabled_put(&f, parser, OTHER_ROOM, ""));
	TH_WAIT_UNTIL(lattice_account_get_emote_room_enabled(f.account, EMO_ROOM, ""));
	images = images_put(&f, parser, ROOM_PACK_PUT);
	g_assert_true(json_object_has_member(images, "blob"));
	g_assert_true(json_object_has_member(images, "b"));

	/* one that cannot be added: nothing is uploaded or written, and the
	 * reason names it */
	g_string_truncate(progress, 0);
	uploads = f.th->uploads;
	puts = th_count_prefix(f.th, "PUT", "/_matrix/client/v3/");
	g_assert_true(g_file_set_contents(text, "no picture", -1, NULL));
	g_assert_false(add_emojis(&f, NULL, new_ones, bad_paths, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_nonnull(strstr(error->message, ":f:"));
	g_clear_error(&error);
	g_assert_false(add_emojis(&f, NULL, taken, paths, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_assert_nonnull(strstr(error->message, ":wave:, :b:"));
	g_clear_error(&error);
	g_assert_false(add_emojis(&f, NULL, twice, paths, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(add_emojis(&f, NULL, invalid, paths, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_false(add_emojis(&f, OTHER_ROOM, new_ones, paths, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* a name without a picture, none at all, too many */
	g_assert_false(add_emojis(&f, NULL, new_ones, two_paths, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(add_emojis(&f, NULL, none, none, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	for (i = 0; i <= LATTICE_ACCOUNT_MAX_NEW_EMOJI; i++)
	{
		g_ptr_array_add(names, g_strdup_printf("many_%u", i));
		g_ptr_array_add(many, logo);
	}
	g_ptr_array_add(names, NULL);
	g_ptr_array_add(many, NULL);
	g_assert_false(add_emojis(&f, NULL, (const gchar * const *)names->pdata, (const gchar * const *)many->pdata,
	                          &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_cmpuint(f.th->uploads, ==, uploads);
	g_assert_cmpstr(progress->str, ==, "");
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);

	/* the server takes none of them: nothing is written */
	f.th->fail_uploads = 1;
	g_assert_false(add_emojis(&f, NULL, new_ones, paths, &error));
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, ":d:"));
	g_clear_error(&error);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/"), ==, puts);

	/* and the account is not left busy */
	g_assert_true(add_emojis(&f, NULL, new_ones, paths, &error));
	g_assert_no_error(error);

	g_unlink(text);
	fixture_clear(&f);
}

static LatticeStickerPack *
pack_of(
	const gchar         *id,
	LatticeStickerUsage  usage,
	const gchar         *name,
	const gchar         *url
){
	g_autoptr(GError) error = NULL;
	LatticeStickerPack *pack = lattice_sticker_pack_new(id, id, &error);
	g_autoptr(LatticeSticker) sticker = lattice_sticker_new(name, &error);

	g_assert_no_error(error);
	lattice_sticker_pack_set_usage(pack, usage);
	if (url != NULL)
		g_assert_true(lattice_sticker_set_url(sticker, url, &error));
	g_assert_true(lattice_sticker_pack_add_sticker(pack, sticker, &error));
	return pack;
}

/* a name in several packs is one emoji, the one a message gets */
static void
test_search_same_name(void)
{
	const LatticeStickerUsage both = LATTICE_STICKER_USAGE_STICKER | LATTICE_STICKER_USAGE_EMOTICON;
	g_autoptr(GListStore) packs = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	g_autoptr(LatticeStickerPack) local = pack_of("local", both, "trend", NULL);
	g_autoptr(LatticeStickerPack) stickers = pack_of("stickers", LATTICE_STICKER_USAGE_STICKER, "trend",
	                                                 "mxc://mock.test/sticker");
	g_autoptr(LatticeStickerPack) mine = pack_of("mine", both, "trend", "mxc://mock.test/mine");
	g_autoptr(LatticeStickerPack) room = pack_of("room", both, "trend", "mxc://mock.test/room");
	g_autoptr(LatticeStickerPack) other = pack_of("other", both, "trend2", NULL);
	g_autoptr(GListModel) emoji = NULL;
	g_autoptr(GListModel) all = NULL;
	g_autoptr(LatticeSticker) first = NULL;
	g_autoptr(LatticeSticker) second = NULL;
	g_autoptr(LatticeSticker) sent = NULL;

	g_list_store_append(packs, local);
	g_list_store_append(packs, stickers);
	g_list_store_append(packs, mine);
	g_list_store_append(packs, room);
	g_list_store_append(packs, room);
	g_list_store_append(packs, other);
	emoji = lattice_sticker_packs_search(G_LIST_MODEL(packs), "tre", LATTICE_STICKER_USAGE_EMOTICON, 0);
	g_assert_cmpuint(g_list_model_get_n_items(emoji), ==, 2);
	first = g_list_model_get_item(emoji, 0);
	g_assert_cmpstr(lattice_sticker_get_url(first), ==, "mxc://mock.test/mine");
	sent = lattice_sticker_packs_find_emoticon(G_LIST_MODEL(packs), "trend");
	g_assert_true(sent == first);
	/* one without a picture on the server is still found */
	second = g_list_model_get_item(emoji, 1);
	g_assert_cmpstr(lattice_sticker_get_shortcode(second), ==, "trend2");

	/* stickers of one name are different ones */
	all = lattice_sticker_packs_search(G_LIST_MODEL(packs), "trend", LATTICE_STICKER_USAGE_STICKER, 0);
	g_assert_cmpuint(g_list_model_get_n_items(all), ==, 6);
}

static void
test_suggest_shortcode(void)
{
	static const gchar *const names[][2] = {
		{ "/home/a/Party Parrot (1).gif", "party_parrot_1" },
		{ "blob-cat.png", "blob-cat" },
		{ "\xd0\xbf\xd1\x80\xd0\xb8.png", "emoji" },
		{ ".png", "png" },
#ifndef G_OS_WIN32
		/* there "a:" is a drive */
		{ "a:b<c>.webp", "a_b_c" },
#endif
		{ "", "emoji" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *name = lattice_sticker_suggest_shortcode(names[i][0]);

		g_assert_cmpstr(name, ==, names[i][1]);
		g_assert_true(lattice_sticker_validate_shortcode(name, NULL));
	}
}

/* what a prompt is given, then Enter; the work it started ends first */
static void
answer(
	LatticeMinibuffer *mb,
	const gchar       *prompt,
	const gchar       *text
){
	if (g_strcmp0(lattice_minibuffer_get_prompt(mb), prompt) != 0)
		g_test_message("instead of \"%s\": %s", prompt, lattice_minibuffer_get_message(mb));
	g_assert_cmpstr(lattice_minibuffer_get_prompt(mb), ==, prompt);
	if (text != NULL)
	{
		const gchar *p;

		g_assert_true(lattice_minibuffer_handle_key(mb, "C-u"));
		for (p = text; *p != '\0'; p++)
		{
			gchar one[2] = { *p, '\0' };

			g_assert_true(lattice_minibuffer_handle_key(mb, one));
		}
	}
	th_spin(100);
	g_assert_true(lattice_minibuffer_handle_key(mb, "RET"));
}

static void
test_emoji_commands(void)
{
	Fixture f = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(LatticeMinibuffer) mb = lattice_minibuffer_new();
	g_autoptr(LatticeKeymap) keymap = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
	g_autoptr(LatticeCommands) commands = NULL;
	g_autofree gchar *logo = g_build_filename(g_getenv("LATTICE_TEST_SRCDIR"), "data", "logo-256x256.png", NULL);

	fixture_init(&f, FALSE, 0);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(f.account) == LATTICE_SYNC_STATE_ONLINE);
	(void)lattice_account_get_emote_packs(f.account, EMO_ROOM);
	TH_WAIT_UNTIL(lattice_account_can_publish_room_pack(f.account, EMO_ROOM));
	commands = lattice_commands_new(f.app, mb, keymap);

	/* where the user may change the room's emoji it is for everyone there */
	lattice_commands_set_room_id(commands, EMO_ROOM);
	g_assert_true(lattice_commands_run(commands, "add-emoji"));
	answer(mb, "Picture for the emoji:", logo);
	g_assert_cmpstr(lattice_minibuffer_get_input(mb), ==, "logo-256x256");
	answer(mb, "Emoji name:", ":ours:");
	TH_WAIT_UNTIL(g_strcmp0(lattice_minibuffer_get_message(mb), "Added :ours: for everyone in this room") == 0);
	g_assert_true(json_object_has_member(images_put(&f, parser, ROOM_PACK_PUT), "ours"));

	/* elsewhere it is the user's */
	lattice_commands_set_room_id(commands, OTHER_ROOM);
	g_assert_true(lattice_commands_run(commands, "add-emoji"));
	answer(mb, "Picture for the emoji:", logo);
	answer(mb, "Emoji name:", "mine");
	TH_WAIT_UNTIL(g_strcmp0(lattice_minibuffer_get_message(mb), "Added :mine: for you alone") == 0);
	g_assert_true(json_object_has_member(images_put(&f, parser, USER_PACK_PUT), "mine"));

	/* and is removed by name; the room's own is not offered here */
	(void)lattice_account_get_emote_packs(f.account, OTHER_ROOM);
	th_spin(100);
	g_assert_true(lattice_commands_run(commands, "remove-emoji"));
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(mb), ==, 2);
	answer(mb, "Remove emoji:", ":mine:");
	TH_WAIT_UNTIL(g_strcmp0(lattice_minibuffer_get_message(mb), "Emoji removed") == 0);
	g_assert_false(json_object_has_member(images_put(&f, parser, USER_PACK_PUT), "mine"));

	/* the user's own for everyone in a room they may change, then their
	 * copies of what it has */
	g_assert_true(lattice_commands_run(commands, "share-emoji"));
	g_assert_cmpstr(lattice_minibuffer_get_message(mb), ==, "You are not allowed to change this room's emoji");
	lattice_commands_set_room_id(commands, EMO_ROOM);
	push_doubled(&f);
	g_assert_true(lattice_commands_run(commands, "share-emoji"));
	answer(mb, "Share 1 of your emoji with everyone in this room?", "yes");
	TH_WAIT_UNTIL(g_strcmp0(lattice_minibuffer_get_message(mb), "Everyone in the room can use your emoji now") == 0);
	g_assert_true(json_object_has_member(images_put(&f, parser, ROOM_PACK_PUT), "solo"));
	g_assert_true(lattice_commands_run(commands, "clean-up-emoji"));
	TH_WAIT_UNTIL(lattice_minibuffer_get_prompt(mb) != NULL);
	/* the room's pack is the one just sent, not the state pushed above:
	 * :solo: and :pet: are the same, :wave: is not */
	answer(mb, "Remove your copies of 2 emoji this room has, too (another picture, kept: 1)?", "yes");
	TH_WAIT_UNTIL(g_strcmp0(lattice_minibuffer_get_message(mb),
	                        "Your copies are removed; the room's emoji work in all your rooms") == 0);
	g_assert_false(json_object_has_member(images_put(&f, parser, USER_PACK_PUT), "solo"));
	g_assert_true(json_object_has_member(images_put(&f, parser, USER_PACK_PUT), "wave"));
	fixture_clear(&f);
}

/* ── the server's upload limit, asynchronous uploads ─────────────────── */

static void
test_upload_limit(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *big = NULL;

	fixture_init(&f, FALSE, 1000);
	TH_WAIT_UNTIL(lattice_account_get_upload_limit(f.account) == 1000);
	g_assert_cmpuint(lattice_app_get_upload_limit(f.app), ==, 1000);
	controller = lattice_app_get_chat_controller(f.app, EMO_ROOM);
	TH_WAIT_UNTIL(lattice_chat_controller_get_upload_limit(controller) == 1000);
	big = write_bytes("big.bin", 4000);
	g_assert_false(lattice_chat_controller_send_attachment(controller, big, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE);
	g_clear_error(&error);
	th_spin(50);
	g_assert_cmpuint(f.th->uploads, ==, 0);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/media/v1/create"), ==, 0);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/"), ==, 0);
	g_unlink(big);
	fixture_clear(&f);
}

static void
test_async_upload(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *file = NULL;
	JsonObject *body;

	/* MSC2246: reserve, upload to the reserved URI, then send */
	fixture_init(&f, TRUE, 0);
	controller = lattice_app_get_chat_controller(f.app, EMO_ROOM);
	file = write_bytes("notes.bin", 64);
	g_assert_true(lattice_chat_controller_send_attachment(controller, file, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/") == 1);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/media/v1/create"), ==, 1);
	g_assert_nonnull(th_last_prefix(f.th, "PUT", "/_matrix/media/v3/upload/mock.test/reserved1"));
	g_assert_cmpuint(f.th->uploads, ==, 0);
	body = body_object_of(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/"),
	                      parser);
	g_assert_cmpstr(json_object_get_string_member(body, "url"), ==, "mxc://mock.test/reserved1");
	fixture_clear(&f);

	/* without /create: one-shot upload, and no second /create attempt */
	fixture_init(&f, FALSE, 0);
	controller = lattice_app_get_chat_controller(f.app, EMO_ROOM);
	g_assert_true(lattice_chat_controller_send_attachment(controller, file, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/") == 1);
	g_assert_cmpuint(f.th->uploads, ==, 1);
	g_assert_true(lattice_chat_controller_send_attachment(controller, file, &error));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/") == 2);
	g_assert_cmpuint(f.th->uploads, ==, 2);
	g_assert_cmpuint(mock_homeserver_count(f.th->mock, "/_matrix/media/v1/create"), ==, 1);
	body = body_object_of(th_last_prefix(f.th, "PUT", "/_matrix/client/v3/rooms/" EMO_ROOM "/send/m.room.message/"),
	                      parser);
	g_assert_cmpstr(json_object_get_string_member(body, "url"), ==, "mxc://mock.test/up1");
	g_unlink(file);
	fixture_clear(&f);
}

/* ── the demo ────────────────────────────────────────────────────────── */

static void
test_demo(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	g_autoptr(GListModel) packs = NULL;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;

	lattice_app_activate_demo(app);
	packs = lattice_app_get_sticker_packs(app, LATTICE_DEMO_ROOM_ID, LATTICE_STICKER_USAGE_EMOTICON);
	g_assert_cmpuint(g_list_model_get_n_items(packs), >=, 1);
	g_assert_true(lattice_chat_controller_get_custom_emoji(lattice_app_get_chat_controller(app,
	                                                                                       LATTICE_DEMO_ROOM_ID))
	              != NULL);
	timeline = lattice_app_get_timeline(app, LATTICE_DEMO_ROOM_ID);
	item = lattice_timeline_model_lookup(timeline, "$dev-16", NULL);
	g_assert_nonnull(item);
	g_assert_cmpuint(count_emote_spans(lattice_timeline_item_get_rich_text(item), NULL), ==, 2);
	g_assert_cmpuint(lattice_app_get_upload_limit(app), ==, 0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/emotes/sanitize", test_sanitize);
	g_test_add_func("/emotes/render-outgoing", test_render_outgoing);
	g_test_add_func("/emotes/next-emoticon", test_next_emoticon);
	g_test_add_func("/emotes/completion", test_completion);
	g_test_add_func("/emotes/controller", test_controller);
	g_test_add_func("/emotes/account-sources", test_account_sources);
	g_test_add_func("/emotes/builtin", test_builtin);
	g_test_add_func("/emotes/reactors", test_reactors);
	g_test_add_func("/emotes/reaction-names", test_reaction_names);
	g_test_add_func("/emotes/publish", test_publish);
	g_test_add_func("/emotes/add-emoji", test_add_emoji);
	g_test_add_func("/emotes/add-emojis", test_add_emojis);
	g_test_add_func("/emotes/share-emoji", test_share_emoji);
	g_test_add_func("/emotes/doubled-emoji", test_doubled_emoji);
	g_test_add_func("/emotes/doubled-kept", test_doubled_kept);
	g_test_add_func("/emotes/search-same-name", test_search_same_name);
	g_test_add_func("/emotes/suggest-shortcode", test_suggest_shortcode);
	g_test_add_func("/emotes/emoji-commands", test_emoji_commands);
	g_test_add_func("/emotes/demo", test_demo);
	g_test_add_func("/media/upload-limit", test_upload_limit);
	g_test_add_func("/media/async-upload", test_async_upload);
	return g_test_run();
}
