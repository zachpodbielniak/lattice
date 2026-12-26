/* test-gif-search-plugin.c - the gif-search plugin against recorded provider answers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The shipped plugin (data/plugins/builtin/gif-search) is copied to a
 * scratch directory with its provider sites pointed at a mock on
 * 127.0.0.1, which serves the answers in tests/fixtures/gif/ (see
 * PROVENANCE.org there) and small GIFs for every media URL.  The app
 * runs the offline demo, so pickers open in the demo room.
 *
 *   - each provider alone fills its group: titles, sizes, previews that
 *     fetch; urGIF's NSFW entries are dropped;
 *   - GifSnap's preview is the GIF itself (its preview_url is a still);
 *   - all five at once: the fifth waits for a free request slot, then
 *     arrives;
 *   - a second search while the first is being answered: its tabs fill as
 *     the old requests free their slots;
 *   - paging per provider: GifSnap's next_page, GifJif's cursor, GIPHY's
 *     offset, Klipy's page;
 *   - the results and rating settings reach the query string, and the
 *     words are escaped; there is no /gif (only /gif-search);
 *   - failures stay in their group: an HTTP 500, a 429, a non-JSON
 *     answer, an empty one; the others still fill;
 *   - no words: usage, no picker; every provider off: said so; GIPHY or
 *     Klipy without a key: their tab says so and no request is made.
 */

#include "plugin-test-util.h"

#include <libsoup/soup.h>

#define WAIT_US (10 * G_USEC_PER_SEC)

/* a 4x4 two-frame GIF (as test-media-picker.c builds one) */
static GBytes *
small_gif(void)
{
	GByteArray *out = g_byte_array_new();
	static const guint8 hdr[13] = { 'G', 'I', 'F', '8', '9', 'a', 4, 0, 4, 0, 0xF6, 0, 0 };
	guint i;
	guint k;

	g_byte_array_append(out, hdr, 13);
	for (i = 0; i < 128; i++)
	{
		guint8 rgb[3] = { (guint8)i, (guint8)(255 - i), (guint8)(i / 2) };

		g_byte_array_append(out, rgb, 3);
	}
	for (k = 0; k < 2; k++)
	{
		static const guint8 gce[8] = { 0x21, 0xF9, 0x04, 0x00, 10, 0, 0x00, 0x00 };
		static const guint8 desc[11] = { 0x2C, 0, 0, 0, 0, 4, 0, 4, 0, 0x00, 7 };
		guint8 data[20];
		guint n = 0;
		guint p;

		g_byte_array_append(out, gce, 8);
		g_byte_array_append(out, desc, 11);
		data[n++] = 128;
		for (p = 0; p < 16; p++)
			data[n++] = (guint8)k;
		data[n++] = 129;
		g_byte_array_append(out, (const guint8 *)&n, 1);
		g_byte_array_append(out, data, n);
		g_byte_array_append(out, (const guint8 *)"\x00", 1);
	}
	g_byte_array_append(out, (const guint8 *)"\x3b", 1);
	return g_byte_array_free_to_bytes(out);
}

/* ── the mock providers ──────────────────────────────────────────────── */

typedef struct
{
	SoupServer *server;
	gchar      *base;
	GBytes     *gif;
	GPtrArray  *log;        /* "path?query" per search, the path per picture */
	GHashTable *overrides;  /* path -> "STATUS\nbody" */
} Mock;

static gchar *
fixture(
	const gchar *name,
	const gchar *base
){
	g_autofree gchar *path = g_build_filename(LATTICE_TEST_FIXTURES, "gif", name, NULL);
	g_autofree gchar *text = NULL;
	GString *s;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	s = g_string_new(text);
	g_string_replace(s, "BASE", base, 0);
	return g_string_free(s, FALSE);
}

static void
answer(
	SoupServerMessage *msg,
	guint              status,
	const gchar       *body
){
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, body, strlen(body));
}

/* valid JSON, longer than the 64 KiB a plugin reads of an answer */
static gchar *
long_answer(void)
{
	g_autofree gchar *pad = g_strnfill(70 * 1024, 'x');

	return g_strdup_printf("{\"data\":[{\"title\":\"%s\"}],\"pagination\":{}}", pad);
}

static void
on_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Mock *m = user_data;
	GUri *uri = soup_server_message_get_uri(msg);
	const gchar *q = g_uri_get_query(uri);
	const gchar *override;
	const gchar *page;
	g_autofree gchar *body = NULL;

	(void)server;
	if (g_str_has_prefix(path, "/media/"))
	{
		g_ptr_array_add(m->log, g_strdup(path));
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/gif", SOUP_MEMORY_COPY, g_bytes_get_data(m->gif, NULL),
		                                 g_bytes_get_size(m->gif));
		return;
	}
	g_ptr_array_add(m->log, g_strdup_printf("%s?%s", path, q != NULL ? q : ""));
	override = g_hash_table_lookup(m->overrides, path);
	if (override != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(override, "\n", 2);

		if (strcmp(parts[1], "LONG") == 0)
			body = long_answer();
		answer(msg, (guint)g_ascii_strtoull(parts[0], NULL, 10), body != NULL ? body : parts[1]);
		return;
	}
	page = query != NULL ? g_hash_table_lookup(query, "page") : NULL;
	if (g_strcmp0(path, "/api/v1/gifs/search") == 0)
	{
		if (g_strcmp0(page, "2") == 0)
			body = g_strdup_printf("{\"data\":[{\"title\":\"Page two\",\"url\":\"%s/media/p2.gif\","
			                       "\"preview_url\":\"%s/media/p2t.gif\",\"width\":10,\"height\":10}],"
			                       "\"pagination\":{\"has_next\":false}}", m->base, m->base);
		else
			body = fixture("gifsnap-search.json", m->base);
	}
	else if (g_strcmp0(path, "/api/search") == 0)
	{
		if (query != NULL && g_hash_table_contains(query, "cursor"))
			body = g_strdup_printf("{\"items\":[{\"title\":\"Cursor page\",\"media\":{\"gif\":\"%s/media/c.gif\"},"
			                       "\"width\":5,\"height\":5}],\"hasMore\":false}", m->base);
		else
			body = fixture("gifjif-search.json", m->base);
	}
	else if (g_strcmp0(path, "/v1/search") == 0)
		body = fixture("urgif-search.json", m->base);
	else if (g_strcmp0(path, "/v1/gifs/search") == 0)
	{
		if (query == NULL || g_strcmp0(g_hash_table_lookup(query, "api_key"), "giphy-k") != 0)
		{
			answer(msg, 401, "{\"message\":\"No API key found in request.\"}");
			return;
		}
		/* as GIPHY does: whole records (far over the 64 KiB a plugin
		 * reads) unless the request names the fields it wants */
		if (g_strcmp0(g_hash_table_lookup(query, "fields"), "title,images.fixed_width_small,images.downsized") != 0)
		{
			body = long_answer();
			answer(msg, 200, body);
			return;
		}
		body = fixture("giphy-search.json", m->base);
	}
	else if (g_strcmp0(path, "/api/v1/klipy-k/gifs/search") == 0)
		body = fixture("klipy-search.json", m->base);
	else
	{
		answer(msg, 404, "{}");
		return;
	}
	answer(msg, 200, body);
}

static Mock *
mock_new(void)
{
	Mock *m = g_new0(Mock, 1);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	m->gif = small_gif();
	m->log = g_ptr_array_new_with_free_func(g_free);
	m->overrides = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	m->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(m->server, NULL, on_request, m, NULL);
	g_assert_true(soup_server_listen_local(m->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(m->server);
	m->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return m;
}

static void
mock_free(
	Mock *m
){
	soup_server_disconnect(m->server);
	g_object_unref(m->server);
	g_bytes_unref(m->gif);
	g_ptr_array_unref(m->log);
	g_hash_table_unref(m->overrides);
	g_free(m->base);
	g_free(m);
}

/* how many searches went to @path (a prefix of "path?query") */
static guint
searches(
	Mock        *m,
	const gchar *path
){
	guint n = 0;
	guint i;

	for (i = 0; i < m->log->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(m->log, i), path))
			n++;
	return n;
}

/* the last search to @path */
static const gchar *
last_search(
	Mock        *m,
	const gchar *path
){
	guint i;

	for (i = m->log->len; i > 0; i--)
		if (g_str_has_prefix(g_ptr_array_index(m->log, i - 1), path))
			return g_ptr_array_index(m->log, i - 1);
	return NULL;
}

/* ── the plugin, pointed at the mock ─────────────────────────────────── */

typedef struct
{
	Mock                 *mock;
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	GPtrArray            *pickers;
	gchar                *root;
} Fixture;

static void
on_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	Fixture *f = user_data;

	(void)app;
	g_ptr_array_add(f->pickers, g_object_ref(picker));
}

/* the shipped plugin, its sites rewritten to the mock */
static void
copy_plugin(
	Fixture *f
){
	g_autofree gchar *src = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", "gif-search", NULL);
	g_autofree gchar *dir = g_build_filename(f->root, "gif-search", NULL);
	g_autofree gchar *manifest_path = g_build_filename(src, "plugin.yaml", NULL);
	g_autofree gchar *main_path = g_build_filename(src, "main.tlw", NULL);
	g_autofree gchar *manifest = NULL;
	g_autofree gchar *main_text = NULL;
	g_autofree gchar *network = g_strdup_printf("network:\n  - \"%s\"\nsettings:", f->mock->base);
	g_autofree gchar *local = g_strdup_printf("http://localhost:%s", strrchr(f->mock->base, ':') + 1);
	GString *m;
	GString *t;
	gchar *start;
	gchar *end;

	g_assert_true(g_file_get_contents(manifest_path, &manifest, NULL, NULL));
	g_assert_true(g_file_get_contents(main_path, &main_text, NULL, NULL));

	/* the manifest: one network origin (the mock) instead of the list */
	start = strstr(manifest, "network:\n");
	end = strstr(manifest, "settings:");
	g_assert_nonnull(start);
	g_assert_nonnull(end);
	m = g_string_new_len(manifest, start - manifest);
	g_string_append(m, network);
	g_string_append(m, end + strlen("settings:"));
	g_string_replace(m, "default: \"https://api.giphy.com\"", "default: \"BASE\"", 0);
	/* Klipy on the same mock under another origin (localhost): a secret
	 * belongs to one site, so the two keys must not share one */
	g_string_replace(m, "default: \"https://api.klipy.com\"", "default: \"LOCALBASE\"", 0);
	g_string_replace(m, "LOCALBASE", local, 0);
	g_string_replace(m, "BASE", f->mock->base, 0);
	write_file(dir, "plugin.yaml", m->str);
	g_string_free(m, TRUE);

	t = g_string_new(main_text);
	g_string_replace(t, "https://gifsnap.com", f->mock->base, 0);
	g_string_replace(t, "https://gifjif.com", f->mock->base, 0);
	g_string_replace(t, "https://api.urgif.com", f->mock->base, 0);
	write_file(dir, "main.tlw", t->str);
	g_string_free(t, TRUE);
}

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	gboolean *done = user_data;
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error));
	g_assert_no_error(error);
	*done = TRUE;
}

static void
spin_until(
	gboolean *flag
){
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (!*flag && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(*flag);
}

/* @providers on ("gifsnap gifjif"), the rest off; keys saved when @keys */
static void
set_providers(
	Fixture     *f,
	const gchar *providers,
	gboolean     keys
){
	static const gchar *const all[] = { "gifsnap", "gifjif", "urgif", "giphy", "klipy" };
	g_auto(GStrv) on = g_strsplit(providers, " ", -1);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(all); i++)
	{
		g_assert_true(lattice_plugin_manager_set_setting(f->plugins, "gif-search", all[i],
		                                                 g_strv_contains((const gchar * const *)on, all[i])
		                                                 ? "true" : "false", &error));
		g_assert_no_error(error);
	}
	if (keys)
	{
		gboolean a = FALSE;
		gboolean b = FALSE;

		lattice_plugin_manager_set_secret_async(f->plugins, "gif-search", "giphy_key", "giphy-k", NULL, on_secret_set,
		                                        &a);
		spin_until(&a);
		lattice_plugin_manager_set_secret_async(f->plugins, "gif-search", "klipy_key", "klipy-k", NULL, on_secret_set,
		                                        &b);
		spin_until(&b);
	}
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "gif-search", LATTICE_PLUGIN_STATE_LOADED);
}

static gboolean
fixture_setup(
	Fixture *f
){
	g_autoptr(GError) error = NULL;
	const gchar *path[2];
	const gchar *enable[] = { "gif-search", NULL };
	LatticePlugin *plugin;

	if (!lattice_plugin_runtime_is_supported("tallow"))
	{
		g_test_skip("no Tallow runtime (SUET=0)");
		return FALSE;
	}
	f->mock = mock_new();
	f->pickers = g_ptr_array_new_with_free_func(g_object_unref);
	f->root = test_plugin_root("gif-search");
	copy_plugin(f);
	f->config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(f->config, "plugins.enable", enable, &error));
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	lattice_app_activate_demo(f->app);
	g_signal_connect(f->app, "plugin-media-picker", G_CALLBACK(on_picker), f);
	f->plugins = lattice_app_get_plugins(f->app);
	path[0] = f->root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	plugin = lattice_plugin_manager_lookup(f->plugins, "gif-search");
	g_assert_nonnull(plugin);
	g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "gif-search", LATTICE_PLUGIN_STATE_LOADED);
	return TRUE;
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_pointer(&f->pickers, g_ptr_array_unref);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	if (f->mock != NULL)
		mock_free(f->mock);
	g_free(f->root);
}

/* /@line in the demo room: the picker it opened, every group done */
static LatticeMediaPicker *
search(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	LatticeMediaPicker *picker;
	gint64 until;
	gboolean loading;
	guint before = f->pickers->len;

	if (!lattice_plugin_manager_run_command(f->plugins, LATTICE_DEMO_ROOM_ID, line, &said, &error))
		g_error("%s: %s", line, error->message);
	g_assert_cmpuint(f->pickers->len, ==, before + 1);
	picker = g_ptr_array_index(f->pickers, f->pickers->len - 1);
	until = g_get_monotonic_time() + WAIT_US;
	do
	{
		g_auto(GStrv) groups = lattice_media_picker_dup_groups(picker);
		guint i;

		loading = FALSE;
		for (i = 0; groups[i] != NULL; i++)
			loading = loading || lattice_media_picker_get_group_loading(picker, groups[i]);
		if (loading)
			g_main_context_iteration(NULL, FALSE);
	} while (loading && g_get_monotonic_time() < until);
	g_assert_false(loading);
	return picker;
}

static guint
count(
	LatticeMediaPicker *picker,
	const gchar        *group
){
	GListModel *items = lattice_media_picker_get_items(picker, group);

	return items != NULL ? g_list_model_get_n_items(items) : 0;
}

static const gchar *
title(
	LatticeMediaPicker *picker,
	const gchar        *group,
	guint               i
){
	return lattice_media_picker_item_get_title(lattice_media_picker_lookup(picker, group, i));
}

typedef struct
{
	gboolean  done;
	GBytes   *bytes;
} Preview;

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Preview *p = user_data;

	p->bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, NULL, NULL);
	p->done = TRUE;
}

/* the item's preview fetches (its URL came through) */
static void
assert_preview(
	LatticeMediaPicker *picker,
	const gchar        *group,
	guint               i
){
	Preview p = { 0 };

	lattice_media_picker_load_preview_async(picker, lattice_media_picker_lookup(picker, group, i), NULL, on_preview, &p);
	spin_until(&p.done);
	g_assert_nonnull(p.bytes);
	g_bytes_unref(p.bytes);
}

/* group @group: done, then more, until not loading */
static void
more(
	LatticeMediaPicker *picker,
	const gchar        *group
){
	g_autoptr(GError) error = NULL;
	gint64 until = g_get_monotonic_time() + WAIT_US;

	g_assert_true(lattice_media_picker_get_group_has_more(picker, group));
	g_assert_true(lattice_media_picker_load_more(picker, group, &error));
	g_assert_no_error(error);
	while (lattice_media_picker_get_group_loading(picker, group) && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(lattice_media_picker_get_group_loading(picker, group));
}

/* ── tests ───────────────────────────────────────────────────────────── */

/* each provider alone fills its own group */
static void
test_each_provider(void)
{
	static const struct
	{
		const gchar *provider;
		const gchar *group;
		guint        items;
		const gchar *first;
		guint        width;
	} cases[] = {
		{ "gifsnap", "GifSnap", 2, "Funny Cat Scared by Ducklings", 220 },
		{ "gifjif", "GifJif", 2, "Fight Anime Fighting Couple GIF", 498 },
		{ "urgif", "urGIF", 2, "all roads lead rome", 498 },
		{ "giphy", "GIPHY", 2, "Happy Cat GIF", 480 },
		{ "klipy", "Klipy", 2, "Cat Dance", 320 },
	};
	Fixture f = { 0 };
	guint i;

	if (!fixture_setup(&f))
		return;
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		LatticeMediaPicker *picker;
		g_auto(GStrv) groups = NULL;

		set_providers(&f, cases[i].provider, TRUE);
		picker = search(&f, "/gif-search cats");
		groups = lattice_media_picker_dup_groups(picker);
		g_assert_cmpuint(g_strv_length(groups), ==, 1);
		g_assert_cmpstr(groups[0], ==, cases[i].group);
		g_assert_cmpuint(count(picker, cases[i].group), ==, cases[i].items);
		g_assert_cmpstr(title(picker, cases[i].group, 0), ==, cases[i].first);
		g_assert_cmpuint(lattice_media_picker_item_get_width(lattice_media_picker_lookup(picker, cases[i].group, 0)), ==,
		                 cases[i].width);
		g_assert_null(lattice_media_picker_get_group_status(picker, cases[i].group));
		assert_preview(picker, cases[i].group, 0);
	}
	fixture_teardown(&f);
}

/* GifSnap's preview_url is a one-frame still: the wall shows the GIF itself */
static void
test_gifsnap_preview_plays(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap", TRUE);
	picker = search(&f, "/gif-search cats");
	assert_preview(picker, "GifSnap", 0);
	g_assert_cmpuint(searches(f.mock, "/media/gifsnap-1.gif"), ==, 1);
	g_assert_cmpuint(searches(f.mock, "/media/gifsnap-1-thumb"), ==, 0);
	fixture_teardown(&f);
}

/* all five at once: the fifth waits for a slot and still arrives */
static void
test_all_at_once(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_auto(GStrv) groups = NULL;
	guint i;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap gifjif urgif giphy klipy", TRUE);
	picker = search(&f, "/gif-search cats");
	groups = lattice_media_picker_dup_groups(picker);
	g_assert_cmpuint(g_strv_length(groups), ==, 5);
	for (i = 0; groups[i] != NULL; i++)
		g_assert_cmpuint(count(picker, groups[i]), ==, 2);
	g_assert_cmpuint(f.mock->log->len, ==, 5);
	fixture_teardown(&f);
}

/* paging: each provider's own token */
static void
test_search_again(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_auto(GStrv) groups = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	guint i;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap gifjif urgif giphy klipy", TRUE);
	/* four requests are out when the second search starts */
	g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/gif-search cats", &said, &error));
	g_assert_no_error(error);
	picker = search(&f, "/gif-search dogs");
	groups = lattice_media_picker_dup_groups(picker);
	g_assert_cmpuint(g_strv_length(groups), ==, 5);
	for (i = 0; groups[i] != NULL; i++)
		g_assert_cmpuint(count(picker, groups[i]), ==, 2);
	/* the first search's fifth provider was never asked */
	g_assert_cmpuint(f.mock->log->len, ==, 9);
	/* and the count came back down: all four slots are there again */
	picker = search(&f, "/gif-search birds");
	g_assert_cmpuint(count(picker, "Klipy"), ==, 2);
	expect_state(f.plugins, "gif-search", LATTICE_PLUGIN_STATE_LOADED);
	fixture_teardown(&f);
}

static void
test_paging(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap gifjif giphy klipy", TRUE);
	picker = search(&f, "/gif-search cats");

	more(picker, "GifSnap");
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/gifs/search"), "page=2"));
	g_assert_cmpuint(count(picker, "GifSnap"), ==, 3);
	g_assert_cmpstr(title(picker, "GifSnap", 2), ==, "Page two");
	g_assert_false(lattice_media_picker_get_group_has_more(picker, "GifSnap"));

	more(picker, "GifJif");
	g_assert_nonnull(strstr(last_search(f.mock, "/api/search"), "cursor=mix.d3c299aca94418d43fc0adaf01cbfd3b.2"));
	g_assert_cmpstr(title(picker, "GifJif", 2), ==, "Cursor page");

	more(picker, "GIPHY");
	g_assert_nonnull(strstr(last_search(f.mock, "/v1/gifs/search"), "offset=2"));

	more(picker, "Klipy");
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/klipy-k/gifs/search"), "page=2"));
	fixture_teardown(&f);
}

/* settings and words in the query string; /gif is not a command */
static void
test_query(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap giphy klipy", TRUE);
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "gif-search", "results", "12", &error));
	g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "gif-search", "rating", "g", &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f.plugins);
	(void)search(&f, "/gif-search penguins & \"ice\"");
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/gifs/search"), "q=penguins%20%26%20%22ice%22"));
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/gifs/search"), "limit=12"));
	g_assert_nonnull(strstr(last_search(f.mock, "/v1/gifs/search"), "rating=g"));
	g_assert_nonnull(strstr(last_search(f.mock, "/v1/gifs/search"), "api_key=giphy-k"));
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/klipy-k/gifs/search"), "content_filter=high"));
	g_assert_nonnull(strstr(last_search(f.mock, "/api/v1/klipy-k/gifs/search"), "per_page=12"));
	/* only /gif-search: /gif is left for other plugins (or nobody) */
	{
		g_autoptr(GError) unknown = NULL;
		g_autofree gchar *said = NULL;

		g_assert_false(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/gif penguins", &said,
		                                                  &unknown));
		g_assert_error(unknown, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	}
	fixture_teardown(&f);
}

/* a provider failing says so in its own group; the others fill */
static void
test_failures(void)
{
	static const struct
	{
		const gchar *answer;
		const gchar *status;
	} cases[] = {
		{ "500\n{}", "The provider answered HTTP 500." },
		{ "429\n{}", "The provider says: too many searches for now (HTTP 429)." },
		{ "200\n<html>not json</html>", "The provider's answer could not be read." },
		{ "200\nLONG", "The provider's answer was too long to read (64 KiB). Show fewer results in the plugin's settings." },
		{ "200\n{}", "No GIFs found." },
	};
	Fixture f = { 0 };
	guint i;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap gifjif", FALSE);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		LatticeMediaPicker *picker;

		g_hash_table_replace(f.mock->overrides, g_strdup("/api/v1/gifs/search"), g_strdup(cases[i].answer));
		picker = search(&f, "/gif-search cats");
		g_assert_cmpuint(count(picker, "GifSnap"), ==, 0);
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "GifSnap"), ==, cases[i].status);
		g_assert_false(lattice_media_picker_get_group_has_more(picker, "GifSnap"));
		g_assert_cmpuint(count(picker, "GifJif"), ==, 2);
	}
	fixture_teardown(&f);
}

/* urGIF's NSFW entries never reach the picker */
static void
test_urgif_nsfw(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	guint i;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "urgif", FALSE);
	picker = search(&f, "/gif-search cats");
	g_assert_cmpuint(count(picker, "urGIF"), ==, 2);
	for (i = 0; i < 2; i++)
		g_assert_null(strstr(title(picker, "urGIF", i), "work"));
	fixture_teardown(&f);
}

/* no words, nothing on, no keys */
static void
test_nothing_to_do(void)
{
	Fixture f = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	LatticeMediaPicker *picker;

	if (!fixture_setup(&f))
		return;
	set_providers(&f, "gifsnap", FALSE);
	g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/gif-search   ", &said, &error));
	g_assert_nonnull(strstr(said, "Usage"));
	g_assert_cmpuint(f.pickers->len, ==, 0);
	g_clear_pointer(&said, g_free);

	set_providers(&f, "", FALSE);
	g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/gif-search cats", &said, &error));
	g_assert_nonnull(strstr(said, "Every GIF provider is off"));
	g_assert_cmpuint(f.pickers->len, ==, 0);

	/* GIPHY and Klipy on, no keys saved: they say so, nothing is asked */
	set_providers(&f, "giphy klipy", FALSE);
	picker = search(&f, "/gif-search cats");
	g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "GIPHY"), "GIPHY API key"));
	g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "Klipy"), "Klipy app key"));
	g_assert_cmpuint(searches(f.mock, "/"), ==, 0);
	fixture_teardown(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gif-search/each-provider", test_each_provider);
	g_test_add_func("/gif-search/gifsnap-preview-plays", test_gifsnap_preview_plays);
	g_test_add_func("/gif-search/all-at-once", test_all_at_once);
	g_test_add_func("/gif-search/search-again", test_search_again);
	g_test_add_func("/gif-search/paging", test_paging);
	g_test_add_func("/gif-search/query", test_query);
	g_test_add_func("/gif-search/failures", test_failures);
	g_test_add_func("/gif-search/urgif-nsfw", test_urgif_nsfw);
	g_test_add_func("/gif-search/nothing-to-do", test_nothing_to_do);
	return g_test_run();
}
