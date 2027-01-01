/* test-jellyseerr-plugin.c - the jellyseerr plugin against a mock Jellyseerr
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The shipped plugin (data/plugins/builtin/jellyseerr) is copied to a
 * scratch directory with its poster site pointed at a mock on 127.0.0.1,
 * which also plays the Jellyseerr server.  The app runs the offline demo.
 *
 *   - without a server or a key: said so, nothing opens, nothing is asked;
 *   - a search fills Movies and Shows: titles, years, what the server has,
 *     posters, and the actions that make sense; people are left out; the
 *     words are escaped and the API key is in its header;
 *   - no words: what is trending; "More" fills both tabs once;
 *   - a movie, all seasons, the first, the latest (also of a show whose
 *     record is longer than a plugin reads): what is POSTed, and the card;
 *   - refusals (409, 202, 403 with a reason) are on the card, which can be
 *     tried again; with the window closed they are shown;
 *   - a card is never sent to the room, and an action it does not have, a
 *     second one while it waits, and one on a closed picker are refused;
 *   - a server that fails, and one that is not Jellyseerr.
 */

#include "plugin-test-util.h"

#include <libsoup/soup.h>

#define WAIT_US (10 * G_USEC_PER_SEC)

typedef struct
{
	SoupServer           *server;
	gchar                *base;
	GPtrArray            *log;      /* "METHOD path?query body" */
	guint                 status;   /* of a POSTed request; 0: 201 */
	const gchar          *message;  /* and why */
	guint                 search_status;
	const gchar          *search_body;
	guint                 no_key;   /* API calls without the right key */
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	GPtrArray            *pickers;
	gchar                *root;
	gchar                *shown;    /* the last lattice.show() */
} Fixture;

/* a PNG of one pixel */
static const guint8 png[] = {
	0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0,
	0x1f, 0x15, 0xc4, 0x89, 0, 0, 0, 13, 'I', 'D', 'A', 'T', 0x78, 0x9c, 0x63, 0x60, 0x60, 0x60, 0x60, 0, 0, 0, 5, 0, 1,
	0xa5, 0xf6, 0x45, 0x40, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xae, 0x42, 0x60, 0x82
};

#define PAGE_ONE \
	"{\"page\":1,\"totalPages\":2,\"totalResults\":8,\"results\":[" \
	"{\"id\":438631,\"mediaType\":\"movie\",\"title\":\"Dune\",\"releaseDate\":\"2021-09-15\",\"overview\":\"Sand.\"," \
	"\"posterPath\":\"/dune.jpg\"}," \
	"{\"id\":841,\"mediaType\":\"movie\",\"title\":\"Dune\",\"releaseDate\":\"1984-12-14\",\"overview\":\"\"," \
	"\"posterPath\":null,\"mediaInfo\":{\"status\":5}}," \
	"{\"id\":7,\"mediaType\":\"movie\",\"title\":\"No date\",\"releaseDate\":\"\",\"posterPath\":\"/../x y.jpg\"," \
	"\"mediaInfo\":{\"status\":2}}," \
	"{\"id\":5,\"mediaType\":\"person\",\"name\":\"Frank\"}," \
	"{\"id\":90228,\"mediaType\":\"tv\",\"name\":\"Dune: Prophecy\",\"firstAirDate\":\"2024-11-17\"," \
	"\"overview\":\"Sisters.\",\"posterPath\":\"/p.jpg\",\"mediaInfo\":{\"status\":4}}," \
	"{\"id\":99,\"mediaType\":\"tv\",\"name\":\"All there\",\"firstAirDate\":\"2000-01-01\",\"mediaInfo\":{\"status\":5}}]}"

#define PAGE_TWO \
	"{\"page\":2,\"totalPages\":2,\"results\":[" \
	"{\"id\":11,\"mediaType\":\"movie\",\"title\":\"Second page\",\"releaseDate\":\"1999-01-01\"}]}"

static void
answer(
	SoupServerMessage *msg,
	guint              status,
	const gchar       *body
){
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, body, strlen(body));
}

static void
on_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *f = user_data;
	const gchar *q = g_uri_get_query(soup_server_message_get_uri(msg));
	SoupMessageBody *sent = soup_server_message_get_request_body(msg);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(sent);
	g_autofree gchar *body = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	const gchar *key = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "X-Api-Key");

	(void)server;
	g_ptr_array_add(f->log, g_strdup_printf("%s %s?%s %s", soup_server_message_get_method(msg), path, q != NULL ? q : "", body));
	if (g_str_has_prefix(path, "/t/p/"))
	{
		/* the posters' site never gets the key */
		g_assert_null(key);
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/png", SOUP_MEMORY_STATIC, (const char *)png, sizeof png);
		return;
	}
	if (g_strcmp0(key, "the-key") != 0)
	{
		f->no_key++;
		answer(msg, 403, "{\"message\":\"no key\"}");
	}
	else if (strcmp(path, "/api/v1/search") == 0 || strcmp(path, "/api/v1/discover/trending") == 0)
	{
		if (f->search_body != NULL)
			answer(msg, f->search_status, f->search_body);
		else
			answer(msg, 200, query != NULL && g_strcmp0(g_hash_table_lookup(query, "page"), "2") == 0 ? PAGE_TWO : PAGE_ONE);
	}
	else if (strcmp(path, "/api/v1/tv/90228") == 0)
	{
		/* longer than a plugin reads: it gets the start */
		g_autofree gchar *pad = g_strnfill(70 * 1024, 'x');
		g_autofree gchar *show = g_strdup_printf("{\"id\":90228,\"numberOfEpisodes\":12,\"numberOfSeasons\":3,\"credits\":\"%s\"}", pad);

		answer(msg, 200, show);
	}
	else if (strcmp(path, "/api/v1/request") == 0)
	{
		g_autofree gchar *why = g_strdup_printf("{\"message\":\"%s\"}", f->message != NULL ? f->message : "");

		answer(msg, f->status != 0 ? f->status : 201, why);
	}
	else
		answer(msg, 404, "{}");
}

/* how many requests start with @prefix */
static guint
asked(
	Fixture     *f,
	const gchar *prefix
){
	guint n = 0;
	guint i;

	for (i = 0; i < f->log->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(f->log, i), prefix))
			n++;
	return n;
}

static void
on_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	(void)app;
	g_ptr_array_add(((Fixture *)user_data)->pickers, g_object_ref(picker));
}

static void
on_show(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	Fixture *f = user_data;

	(void)app;
	(void)plugin_id;
	(void)title;
	g_free(f->shown);
	f->shown = g_strdup(text);
}

static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error));
	g_assert_no_error(error);
	*(gboolean *)user_data = TRUE;
}

#define SPIN_UNTIL(condition) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + WAIT_US; \
		while (!(condition) && g_get_monotonic_time() < until_) \
			g_main_context_iteration(NULL, FALSE); \
		g_assert_true(condition); \
	} G_STMT_END

/* the shipped plugin, its poster site rewritten to the mock */
static void
copy_plugin(
	Fixture *f
){
	static const gchar *const names[] = { "plugin.yaml", "main.tlw" };
	g_autofree gchar *dir = g_build_filename(f->root, "jellyseerr", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *path = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", "jellyseerr", names[i], NULL);
		g_autofree gchar *text = NULL;
		GString *s;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		s = g_string_new(text);
		g_assert_cmpuint(g_string_replace(s, "https://image.tmdb.org", f->base, 0), ==, 1);
		write_file(dir, names[i], s->str);
		g_string_free(s, TRUE);
	}
}

static void
configure(
	Fixture *f
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *local = g_strdup_printf("http://localhost:%s", strrchr(f->base, ':') + 1);
	LatticePlugin *plugin;
	gboolean done = FALSE;

	/* another origin than the posters' (localhost): the key must not go there */
	g_assert_true(lattice_plugin_manager_set_setting(f->plugins, "jellyseerr", "server", local, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_set_secret_async(f->plugins, "jellyseerr", "api_key", "the-key", NULL, on_secret_set, &done);
	SPIN_UNTIL(done);
	plugin = lattice_plugin_manager_lookup(f->plugins, "jellyseerr");
	g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "jellyseerr", LATTICE_PLUGIN_STATE_LOADED);
}

static gboolean
fixture_setup(
	Fixture  *f,
	gboolean  configured
){
	g_autoptr(GError) error = NULL;
	const gchar *path[2];
	const gchar *enable[] = { "jellyseerr", NULL };
	GSList *uris;

	memset(f, 0, sizeof *f);
	if (!lattice_plugin_runtime_is_supported("tallow"))
	{
		g_test_skip("no Tallow runtime (SUET=0)");
		return FALSE;
	}
	f->log = g_ptr_array_new_with_free_func(g_free);
	f->pickers = g_ptr_array_new_with_free_func(g_object_unref);
	f->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(f->server, NULL, on_request, f, NULL);
	g_assert_true(soup_server_listen_local(f->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	uris = soup_server_get_uris(f->server);
	f->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	f->root = test_plugin_root("jellyseerr");
	copy_plugin(f);
	f->config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(f->config, "plugins.enable", enable, &error));
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	lattice_app_activate_demo(f->app);
	g_signal_connect(f->app, "plugin-media-picker", G_CALLBACK(on_picker), f);
	g_signal_connect(f->app, "plugin-show", G_CALLBACK(on_show), f);
	f->plugins = lattice_app_get_plugins(f->app);
	path[0] = f->root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	g_assert_true(lattice_plugin_manager_approve(f->plugins, lattice_plugin_manager_lookup(f->plugins, "jellyseerr"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "jellyseerr", LATTICE_PLUGIN_STATE_LOADED);
	if (configured)
		configure(f);
	return TRUE;
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_pointer(&f->pickers, g_ptr_array_unref);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	if (f->server != NULL)
		soup_server_disconnect(f->server);
	g_clear_object(&f->server);
	g_clear_pointer(&f->log, g_ptr_array_unref);
	g_free(f->base);
	g_free(f->root);
	g_free(f->shown);
}

/* /@line in the demo room, both tabs done */
static LatticeMediaPicker *
search(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	LatticeMediaPicker *picker;

	if (!lattice_plugin_manager_run_command(f->plugins, LATTICE_DEMO_ROOM_ID, line, &said, &error))
		g_error("%s: %s", line, error->message);
	g_assert_cmpuint(f->pickers->len, >, 0);
	picker = g_ptr_array_index(f->pickers, f->pickers->len - 1);
	SPIN_UNTIL((!lattice_media_picker_get_group_loading(picker, "Movies") &&
	            !lattice_media_picker_get_group_loading(picker, "Shows")) ||
	           lattice_plugin_get_state(lattice_plugin_manager_lookup(f->plugins, "jellyseerr")) != LATTICE_PLUGIN_STATE_LOADED);
	/* says why when it failed */
	expect_state(f->plugins, "jellyseerr", LATTICE_PLUGIN_STATE_LOADED);
	return picker;
}

static guint
count(
	LatticeMediaPicker *picker,
	const gchar        *group
){
	return g_list_model_get_n_items(lattice_media_picker_get_items(picker, group));
}

/* a card's actions as one line ("" none) */
static gchar *
actions_of(
	LatticeMediaPickerItem *item
){
	const gchar * const *actions = lattice_media_picker_item_get_actions(item);

	return actions != NULL ? g_strjoinv("|", (gchar **)actions) : g_strdup("");
}

static void
expect_card(
	LatticeMediaPickerItem *item,
	const gchar            *title,
	const gchar            *note,
	const gchar            *actions
){
	g_autofree gchar *has = actions_of(item);

	g_assert_nonnull(item);
	g_assert_true(lattice_media_picker_item_get_is_card(item));
	g_assert_cmpstr(lattice_media_picker_item_get_title(item), ==, title);
	g_assert_cmpstr(lattice_media_picker_item_get_note(item), ==, note);
	g_assert_cmpstr(has, ==, actions);
}

/* action @i of @item, until the plugin has said how it went */
static void
act(
	LatticeMediaPicker     *picker,
	LatticeMediaPickerItem *item,
	guint                   i
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_media_picker_act(picker, item, i, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_media_picker_item_get_busy(item));
	SPIN_UNTIL(!lattice_media_picker_item_get_busy(item));
}

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	g_assert_false(lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	*(gboolean *)user_data = TRUE;
}

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mime = NULL;
	g_autoptr(GBytes) bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, &mime, &error);

	g_assert_no_error(error);
	g_assert_nonnull(bytes);
	g_assert_cmpstr(mime, ==, "image/png");
	*(gboolean *)user_data = TRUE;
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void
test_not_set_up(void)
{
	Fixture f;
	g_autofree gchar *said = NULL;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, FALSE))
	{
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/jellyseerr dune", &said, &error));
		g_assert_nonnull(strstr(said, "Set your Jellyseerr server"));
		g_clear_pointer(&said, g_free);
		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "jellyseerr", "server", f.base, &error));
		g_assert_true(lattice_plugin_manager_approve(f.plugins, lattice_plugin_manager_lookup(f.plugins, "jellyseerr"), &error));
		lattice_plugin_manager_load_all(f.plugins);
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/jellyseerr dune", &said, &error));
		g_assert_nonnull(strstr(said, "Set your Jellyseerr API key"));
		g_assert_cmpuint(f.pickers->len, ==, 0);
		g_assert_cmpuint(f.log->len, ==, 0);
	}
	fixture_teardown(&f);
}

static void
test_search(void)
{
	Fixture f;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker = search(&f, "/jellyseerr dune & sand");
		LatticeMediaPickerItem *item = lattice_media_picker_lookup(picker, "Movies", 0);
		gboolean done = FALSE;

		g_assert_cmpuint(asked(&f, "GET /api/v1/search?query=dune%20%26%20sand&page=1 "), ==, 1);
		g_assert_cmpuint(f.no_key, ==, 0);
		g_assert_cmpstr(lattice_media_picker_get_title(picker), ==, "Jellyseerr: dune & sand");
		g_assert_cmpuint(count(picker, "Movies"), ==, 3);
		g_assert_cmpuint(count(picker, "Shows"), ==, 2);
		expect_card(item, "Dune", "2021", "Request");
		g_assert_cmpstr(lattice_media_picker_item_get_detail(item), ==, "Sand.");
		g_assert_true(lattice_media_picker_item_get_has_preview(item));
		expect_card(lattice_media_picker_lookup(picker, "Movies", 1), "Dune", "1984 \xc2\xb7 Available", "");
		g_assert_false(lattice_media_picker_item_get_has_preview(lattice_media_picker_lookup(picker, "Movies", 1)));
		/* a poster that is no plain file name is left out */
		expect_card(lattice_media_picker_lookup(picker, "Movies", 2), "No date", "Requested", "");
		g_assert_false(lattice_media_picker_item_get_has_preview(lattice_media_picker_lookup(picker, "Movies", 2)));
		expect_card(lattice_media_picker_lookup(picker, "Shows", 0), "Dune: Prophecy", "2024 \xc2\xb7 Partly available",
		            "All seasons|First season|Latest season");
		expect_card(lattice_media_picker_lookup(picker, "Shows", 1), "All there", "2000 \xc2\xb7 Available", "");

		lattice_media_picker_load_preview_async(picker, item, NULL, on_preview, &done);
		SPIN_UNTIL(done);
		g_assert_cmpuint(asked(&f, "GET /t/p/w342/dune.jpg"), ==, 1);

		/* a card is nothing to send */
		done = FALSE;
		lattice_media_picker_choose_async(picker, item, NULL, on_chosen, &done);
		SPIN_UNTIL(done);
		g_assert_false(lattice_media_picker_get_closed(picker));
	}
	fixture_teardown(&f);
}

static void
test_trending_and_more(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker = search(&f, "/jellyseerr");

		g_assert_cmpuint(asked(&f, "GET /api/v1/discover/trending?page=1 "), ==, 1);
		g_assert_true(lattice_media_picker_get_group_has_more(picker, "Movies"));
		g_assert_true(lattice_media_picker_get_group_has_more(picker, "Shows"));
		/* both pressed: one page, once, for both */
		g_assert_true(lattice_media_picker_load_more(picker, "Movies", &error));
		g_assert_true(lattice_media_picker_load_more(picker, "Shows", &error));
		SPIN_UNTIL(!lattice_media_picker_get_group_loading(picker, "Movies") &&
		           !lattice_media_picker_get_group_loading(picker, "Shows"));
		g_assert_cmpuint(asked(&f, "GET /api/v1/discover/trending?page=2 "), ==, 1);
		g_assert_cmpuint(count(picker, "Movies"), ==, 4);
		g_assert_cmpuint(count(picker, "Shows"), ==, 2);
		g_assert_false(lattice_media_picker_get_group_has_more(picker, "Movies"));
		g_assert_false(lattice_media_picker_get_group_has_more(picker, "Shows"));
	}
	fixture_teardown(&f);
}

static void
test_request(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker = search(&f, "/jellyseerr dune");
		LatticeMediaPickerItem *movie = lattice_media_picker_lookup(picker, "Movies", 0);
		LatticeMediaPickerItem *show = lattice_media_picker_lookup(picker, "Shows", 0);

		/* not one of its actions */
		g_assert_false(lattice_media_picker_act(picker, movie, 1, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);

		/* twice at once is one request */
		g_assert_true(lattice_media_picker_act(picker, movie, 0, &error));
		g_assert_false(lattice_media_picker_act(picker, movie, 0, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		SPIN_UNTIL(!lattice_media_picker_item_get_busy(movie));
		g_assert_cmpuint(asked(&f, "POST /api/v1/request? {\"mediaType\":\"movie\",\"mediaId\":438631}"), ==, 1);
		expect_card(movie, "Dune", "2021 \xc2\xb7 Requested", "");
		g_assert_false(lattice_media_picker_get_closed(picker));

		act(picker, show, 0);
		g_assert_cmpuint(asked(&f, "POST /api/v1/request? {\"mediaType\":\"tv\",\"mediaId\":90228,\"seasons\":\"all\"}"), ==, 1);
		expect_card(show, "Dune: Prophecy", "2024 \xc2\xb7 Requested", "");

		picker = search(&f, "/jellyseerr dune");
		act(picker, lattice_media_picker_lookup(picker, "Shows", 0), 1);
		g_assert_cmpuint(asked(&f, "POST /api/v1/request? {\"mediaType\":\"tv\",\"mediaId\":90228,\"seasons\":[1]}"), ==, 1);

		picker = search(&f, "/jellyseerr dune");
		act(picker, lattice_media_picker_lookup(picker, "Shows", 0), 2);
		g_assert_cmpuint(asked(&f, "POST /api/v1/request? {\"mediaType\":\"tv\",\"mediaId\":90228,\"seasons\":[3]}"), ==, 1);
		g_assert_cmpuint(asked(&f, "POST "), ==, 4);
		g_assert_cmpuint(f.no_key, ==, 0);
	}
	fixture_teardown(&f);
}

static void
test_refused(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker = search(&f, "/jellyseerr dune");
		LatticeMediaPickerItem *movie = lattice_media_picker_lookup(picker, "Movies", 0);

		f.status = 403;
		f.message = "Movie Quota exceeded.";
		act(picker, movie, 0);
		expect_card(movie, "Dune", "2021 \xc2\xb7 Jellyseerr says: Movie Quota exceeded.", "Request");
		f.status = 409;
		act(picker, movie, 0);
		expect_card(movie, "Dune", "2021 \xc2\xb7 It was requested before.", "Request");
		f.status = 202;
		act(picker, movie, 0);
		expect_card(movie, "Dune", "2021 \xc2\xb7 Nothing to request: everything was requested before.", "Request");

		/* closed right after the click: the request is made, and its failure said */
		f.status = 500;
		f.message = "Broken.";
		g_assert_true(lattice_media_picker_act(picker, movie, 0, &error));
		lattice_media_picker_close(picker);
		SPIN_UNTIL(f.shown != NULL);
		g_assert_nonnull(strstr(f.shown, "The request was not made. Jellyseerr says: Broken."));
		g_assert_cmpuint(asked(&f, "POST "), ==, 4);
		g_assert_false(lattice_media_picker_act(picker, movie, 0, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
		expect_state(f.plugins, "jellyseerr", LATTICE_PLUGIN_STATE_LOADED);
	}
	fixture_teardown(&f);
}

static void
test_bad_server(void)
{
	Fixture f;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker;

		f.search_status = 500;
		f.search_body = "{\"message\":\"Unable to retrieve search results.\"}";
		picker = search(&f, "/jellyseerr dune");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Movies"), ==,
		                "Jellyseerr says: Unable to retrieve search results.");
		/* and again with More, which works now */
		f.search_body = NULL;
		g_assert_true(lattice_media_picker_load_more(picker, "Shows", &error));
		SPIN_UNTIL(count(picker, "Movies") == 3);

		f.search_status = 200;
		f.search_body = "<html>a router's page</html>";
		picker = search(&f, "/jellyseerr dune");
		g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "Shows"), "Is this a Jellyseerr server?"));

		f.search_body = "{\"page\":1,\"totalPages\":1,\"results\":[]}";
		picker = search(&f, "/jellyseerr nothing");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Movies"), ==, "No movies found.");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Shows"), ==, "No shows found.");
		expect_state(f.plugins, "jellyseerr", LATTICE_PLUGIN_STATE_LOADED);
	}
	fixture_teardown(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/jellyseerr/not-set-up", test_not_set_up);
	g_test_add_func("/jellyseerr/search", test_search);
	g_test_add_func("/jellyseerr/trending-and-more", test_trending_and_more);
	g_test_add_func("/jellyseerr/request", test_request);
	g_test_add_func("/jellyseerr/refused", test_refused);
	g_test_add_func("/jellyseerr/bad-server", test_bad_server);
	return g_test_run();
}
