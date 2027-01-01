/* test-axis-plugin.c - the axis plugin against a mock Axis
 *
 * Copyright (C) 2027 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The shipped plugin (data/plugins/builtin/axis) is copied to a scratch
 * directory with one poster site pointed at a mock on 127.0.0.1, which
 * also plays the Axis server.  The app runs the offline demo.
 *
 *   - without a server or a token: said so, nothing opens or is asked;
 *   - a tab for each kind that Axis searches, its titles with year, state,
 *     poster and the actions that make sense; the words are escaped, the
 *     token is in its header only and never goes to the posters' site;
 *   - a kind that cannot be added shows its titles without buttons, and why;
 *   - "More"; an album search that is asked again until it is complete;
 *   - what is POSTed for a movie, seasons, a book and an album, and for whom;
 *   - refusals on the card, a busy Axis asked once more, a closed window;
 *   - an Axis without this API, and a server that is not Axis.
 */

#include "plugin-test-util.h"

#include <libsoup/soup.h>

#define WAIT_US (10 * G_USEC_PER_SEC)

typedef struct
{
	SoupServer           *server;
	gchar                *base;
	GPtrArray            *log;      /* "METHOD path?query body" */
	const gchar          *kinds;    /* the answer to titles/kinds */
	guint                 kinds_status; /* 0: 200 */
	guint                 albums;   /* album searches so far */
	guint                 errors;   /* POSTs still to be refused... */
	guint                 status;   /* ...with this */
	const gchar          *error;    /* ...and this body */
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

#define KINDS(book_searchable, album_ready, album_reason) \
	"{\"kinds\":[" \
	"{\"kind\":\"movie\",\"ready\":true,\"reason\":null,\"searchable\":true,\"provider\":\"tmdb\",\"add\":\"add_movie\"}," \
	"{\"kind\":\"series\",\"ready\":true,\"reason\":null,\"searchable\":true,\"provider\":\"tmdb\",\"add\":\"add_series\"}," \
	"{\"kind\":\"book\",\"ready\":true,\"reason\":null,\"searchable\":" book_searchable ",\"provider\":null,\"add\":\"add_book\"}," \
	"{\"kind\":\"album\",\"ready\":" album_ready ",\"reason\":" album_reason ",\"searchable\":true,\"provider\":\"musicbrainz\"," \
	"\"add\":\"add_album\"}," \
	"{\"kind\":\"hologram\",\"ready\":true,\"reason\":null,\"searchable\":true,\"provider\":null,\"add\":\"add_hologram\"}]}"

#define TITLE(id, kind, tmdb, name, year, poster, state, by) \
	"{\"title_id\":" id ",\"kind\":\"" kind "\",\"provider\":\"x\",\"provider_id\":\"1\",\"tmdb_id\":" tmdb ",\"name\":\"" name "\"," \
	"\"year\":" year ",\"overview\":\"A door in the last tree.\",\"poster\":" poster ",\"state\":\"" state "\"," by ",\"page\":null}"

#define NOBODY "\"authors\":null,\"artist\":null"
#define PAGE(titles, more, stale) "{\"titles\":[" titles "],\"page\":1,\"more\":" more ",\"stale\":" stale "}"

/* %s: the mock's own address */
#define MOVIES PAGE( \
	TITLE("9001", "movie", "6001", "The Quiet Orchard", "2031", "\"%s/t/p/w185/quiet.jpg\"", "absent", NOBODY) "," \
	TITLE("9011", "movie", "6011", "Saltmere", "null", "\"https://elsewhere.example.org/a.jpg\"", "available", NOBODY) "," \
	TITLE("9012", "movie", "6012", "Shut", "2001", "null", "closed", NOBODY) "," \
	TITLE("9013", "movie", "6013", "Asked", "2002", "null", "requested", NOBODY) "," \
	TITLE("9014", "movie", "6014", "New word", "2003", "null", "being_polished", NOBODY), "true", "false")
#define MOVIES_TWO PAGE(TITLE("9020", "movie", "6020", "Second page", "1999", "null", "wanted", NOBODY), "false", "false")
#define SHOWS PAGE( \
	TITLE("9002", "series", "7001", "Copperfen", "2029", "null", "partly_available", NOBODY) "," \
	TITLE("9005", "series", "7005", "Fen Lights", "2030", "null", "absent", NOBODY), "false", "true")
#define BOOKS PAGE(TITLE("9003", "book", "null", "Saltmere Tide", "2030", "null", "absent", \
	"\"authors\":\"Ann Example and Bo Sample\",\"artist\":null"), "false", "false")
#define ALBUMS PAGE(TITLE("9004", "album", "null", "Lanterns", "2028", "\"https://coverartarchive.org/x.jpg\"", "absent", \
	"\"authors\":null,\"artist\":\"Bo Sample\""), "false", "false")

/* a show with its specials and @states of two seasons */
#define SHOW(id, state, one, two) \
	"{\"title\":{\"title_id\":" id ",\"kind\":\"series\",\"state\":\"" state "\",\"seasons\":[" \
	"{\"number\":0,\"episodes\":2,\"state\":\"absent\"},{\"number\":1,\"episodes\":8,\"state\":\"" one "\"}," \
	"{\"number\":2,\"episodes\":null,\"state\":\"" two "\"}],\"latest_season\":2}}"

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
answer_search(
	Fixture           *f,
	SoupServerMessage *msg,
	GHashTable        *query
){
	const gchar *kind = g_hash_table_lookup(query, "kind");

	if (f->search_body != NULL)
		answer(msg, f->search_status, f->search_body);
	else if (g_strcmp0(kind, "movie") == 0 && g_strcmp0(g_hash_table_lookup(query, "page"), "2") == 0)
		answer(msg, 200, MOVIES_TWO);
	else if (g_strcmp0(kind, "movie") == 0)
	{
		g_autofree gchar *page = g_strdup_printf(MOVIES, f->base);

		answer(msg, 200, page);
	}
	else if (g_strcmp0(kind, "series") == 0)
		answer(msg, 200, SHOWS);
	else if (g_strcmp0(kind, "book") == 0)
		answer(msg, 200, BOOKS);
	else
	{
		/* MusicBrainz is asked in the background: nothing at first */
		answer(msg, 200, f->albums++ == 0 ? PAGE("", "false", "true") : ALBUMS);
	}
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
	SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
	g_autoptr(GBytes) bytes = soup_message_body_flatten(sent);
	g_autofree gchar *body = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
	const gchar *key = soup_message_headers_get_one(headers, "Authorization");
	gboolean post = strcmp(soup_server_message_get_method(msg), "POST") == 0;

	(void)server;
	g_ptr_array_add(f->log, g_strdup_printf("%s %s?%s %s", soup_server_message_get_method(msg), path, q != NULL ? q : "", body));
	if (g_str_has_prefix(path, "/t/p/"))
	{
		/* the posters' site never gets the token */
		g_assert_null(key);
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/png", SOUP_MEMORY_STATIC, (const char *)png, sizeof png);
		return;
	}
	/* Axis refuses what a browser sends, and revokes a token in an address */
	g_assert_null(soup_message_headers_get_one(headers, "Cookie"));
	g_assert_null(soup_message_headers_get_one(headers, "Origin"));
	g_assert_null(soup_message_headers_get_one(headers, "Sec-Fetch-Site"));
	g_assert_true(q == NULL || strstr(q, "the-key") == NULL);
	if (g_strcmp0(key, "Bearer the-key") != 0)
	{
		f->no_key++;
		answer(msg, 401, "{\"error\":\"unauthorized\",\"message\":\"No.\"}");
	}
	else if (strcmp(path, "/api/v1/titles/kinds") == 0)
		answer(msg, f->kinds_status != 0 ? f->kinds_status : 200, f->kinds);
	else if (strcmp(path, "/api/v1/titles") == 0)
		answer_search(f, msg, query);
	else if (strcmp(path, "/api/v1/titles/9002") == 0)
		answer(msg, 200, SHOW("9002", "partly_available", "available", "absent"));
	else if (strcmp(path, "/api/v1/titles/9005") == 0)
		answer(msg, 200, SHOW("9005", "absent", "absent", "absent"));
	else if (post)
	{
		g_assert_cmpstr(soup_message_headers_get_content_type(headers, NULL), ==, "application/json");
		if (f->error != NULL && f->errors > 0)
		{
			f->errors--;
			answer(msg, f->status, f->error);
		}
		else if (strcmp(path, "/api/v1/books") == 0)
			answer(msg, 200, "{\"book\":{\"kind\":\"book\",\"added\":true}}");
		else if (strcmp(path, "/api/v1/albums") == 0)
			answer(msg, 200, "{\"album\":{\"kind\":\"album\",\"added\":false}}");
		else if (strcmp(path, "/api/v1/series") == 0)
			answer(msg, 200, "{\"title\":{\"kind\":\"series\",\"added\":false,\"seasons\":[2]}}");
		else
			answer(msg, 200, "{\"title\":{\"kind\":\"movie\",\"added\":true,\"seasons\":[]}}");
	}
	else
		answer(msg, 404, "{\"error\":\"not-found\",\"message\":\"No such object.\"}");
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
	g_autofree gchar *dir = g_build_filename(f->root, "axis", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autofree gchar *path = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", "axis", names[i], NULL);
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
	g_assert_true(lattice_plugin_manager_set_setting(f->plugins, "axis", "server", local, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_set_secret_async(f->plugins, "axis", "token", "the-key", NULL, on_secret_set, &done);
	SPIN_UNTIL(done);
	plugin = lattice_plugin_manager_lookup(f->plugins, "axis");
	g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "axis", LATTICE_PLUGIN_STATE_LOADED);
}

static gboolean
fixture_setup(
	Fixture  *f,
	gboolean  configured
){
	g_autoptr(GError) error = NULL;
	const gchar *path[2];
	const gchar *enable[] = { "axis", NULL };
	GSList *uris;

	memset(f, 0, sizeof *f);
	f->kinds = KINDS("false", "true", "null");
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
	f->root = test_plugin_root("axis");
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
	g_assert_true(lattice_plugin_manager_approve(f->plugins, lattice_plugin_manager_lookup(f->plugins, "axis"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "axis", LATTICE_PLUGIN_STATE_LOADED);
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

/* whether no tab is still searching */
static gboolean
all_done(
	LatticeMediaPicker *picker
){
	g_auto(GStrv) groups = lattice_media_picker_dup_groups(picker);
	guint i;

	for (i = 0; groups[i] != NULL; i++)
		if (lattice_media_picker_get_group_loading(picker, groups[i]))
			return FALSE;
	return TRUE;
}

/* @line in the demo room, every tab done */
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
	SPIN_UNTIL(all_done(picker) ||
	           lattice_plugin_get_state(lattice_plugin_manager_lookup(f->plugins, "axis")) != LATTICE_PLUGIN_STATE_LOADED);
	/* says why when it failed */
	expect_state(f->plugins, "axis", LATTICE_PLUGIN_STATE_LOADED);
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

/* the picker's tabs as one line */
static void
expect_tabs(
	LatticeMediaPicker *picker,
	const gchar        *tabs
){
	g_auto(GStrv) groups = lattice_media_picker_dup_groups(picker);
	g_autofree gchar *line = g_strjoinv("|", groups);

	g_assert_cmpstr(line, ==, tabs);
}

static void
test_not_set_up(void)
{
	Fixture f;
	g_autofree gchar *said = NULL;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, FALSE))
	{
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/axis orchard", &said, &error));
		g_assert_nonnull(strstr(said, "Set your Axis server"));
		g_clear_pointer(&said, g_free);
		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "axis", "server", f.base, &error));
		g_assert_true(lattice_plugin_manager_approve(f.plugins, lattice_plugin_manager_lookup(f.plugins, "axis"), &error));
		lattice_plugin_manager_load_all(f.plugins);
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/axis orchard", &said, &error));
		g_assert_nonnull(strstr(said, "Set your Axis API token"));
		g_assert_cmpuint(f.pickers->len, ==, 0);
		g_assert_cmpuint(f.log->len, ==, 0);
	}
	fixture_teardown(&f);
}

static void
test_search(void)
{
	Fixture f;
	g_autofree gchar *said = NULL;
	g_autoptr(GError) error = NULL;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker;
		LatticeMediaPickerItem *item;
		gboolean done = FALSE;

		/* nothing to look for */
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/axis", &said, &error));
		g_assert_nonnull(strstr(said, "What should Axis look for?"));
		g_assert_cmpuint(f.log->len, ==, 0);

		/* books are off: no tab; albums come with the second answer */
		picker = search(&f, "/axis quiet & orchard");
		expect_tabs(picker, "Movies|Shows|Music");
		g_assert_cmpstr(lattice_media_picker_get_title(picker), ==, "Axis: quiet & orchard");
		g_assert_cmpuint(asked(&f, "GET /api/v1/titles?kind=movie&query=quiet%20%26%20orchard&page=1 "), ==, 1);
		g_assert_cmpuint(asked(&f, "GET /api/v1/titles?kind=book"), ==, 0);
		g_assert_cmpuint(asked(&f, "GET /api/v1/titles?kind=album"), ==, 2);
		g_assert_cmpuint(f.no_key, ==, 0);

		item = lattice_media_picker_lookup(picker, "Movies", 0);
		g_assert_cmpuint(count(picker, "Movies"), ==, 5);
		expect_card(item, "The Quiet Orchard", "2031", "Request");
		g_assert_cmpstr(lattice_media_picker_item_get_detail(item), ==, "A door in the last tree.");
		g_assert_true(lattice_media_picker_item_get_has_preview(item));
		/* a poster somewhere else is left out */
		expect_card(lattice_media_picker_lookup(picker, "Movies", 1), "Saltmere", "Available", "");
		g_assert_false(lattice_media_picker_item_get_has_preview(lattice_media_picker_lookup(picker, "Movies", 1)));
		expect_card(lattice_media_picker_lookup(picker, "Movies", 2), "Shut", "2001 \xc2\xb7 Not available to request", "");
		expect_card(lattice_media_picker_lookup(picker, "Movies", 3), "Asked", "2002 \xc2\xb7 Waits for approval", "Request");
		/* a state that is newer than the plugin */
		expect_card(lattice_media_picker_lookup(picker, "Movies", 4), "New word", "2003 \xc2\xb7 being polished", "");

		expect_card(lattice_media_picker_lookup(picker, "Shows", 0), "Copperfen", "2029 \xc2\xb7 Partly available",
		            "All seasons|First season|Latest season");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Shows"), ==, "The results may be incomplete.");
		g_assert_cmpuint(count(picker, "Music"), ==, 1);
		expect_card(lattice_media_picker_lookup(picker, "Music", 0), "Lanterns by Bo Sample", "2028", "Request");

		lattice_media_picker_load_preview_async(picker, item, NULL, on_preview, &done);
		SPIN_UNTIL(done);
		g_assert_cmpuint(asked(&f, "GET /t/p/w185/quiet.jpg"), ==, 1);

		/* a card is nothing to send */
		done = FALSE;
		lattice_media_picker_choose_async(picker, item, NULL, on_chosen, &done);
		SPIN_UNTIL(done);

		/* page two, of the one tab that has it */
		g_assert_false(lattice_media_picker_get_group_has_more(picker, "Shows"));
		g_assert_true(lattice_media_picker_load_more(picker, "Movies", &error));
		SPIN_UNTIL(all_done(picker));
		g_assert_cmpuint(count(picker, "Movies"), ==, 6);
		expect_card(lattice_media_picker_lookup(picker, "Movies", 5), "Second page", "1999 \xc2\xb7 Requested", "");
		g_assert_false(lattice_media_picker_get_group_has_more(picker, "Movies"));
	}
	fixture_teardown(&f);
}

static void
test_not_ready(void)
{
	Fixture f;

	if (fixture_setup(&f, TRUE))
	{
		LatticeMediaPicker *picker;

		f.albums = 1;
		f.kinds = KINDS("true", "false", "\"needs-placement\"");
		picker = search(&f, "/axis lanterns");
		expect_tabs(picker, "Movies|Shows|Books|Music");
		expect_card(lattice_media_picker_lookup(picker, "Books", 0), "Saltmere Tide by Ann Example and Bo Sample", "2030", "Request");
		/* found, but nothing to press, and why */
		expect_card(lattice_media_picker_lookup(picker, "Music", 0), "Lanterns by Bo Sample", "2028", "");
		g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "Music"), "no default folder and profile"));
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
		LatticeMediaPicker *picker;
		LatticeMediaPickerItem *item;

		f.albums = 1;
		f.kinds = KINDS("true", "true", "null");
		picker = search(&f, "/axis orchard");

		/* twice at once is one request; no name set, no "for" */
		item = lattice_media_picker_lookup(picker, "Movies", 0);
		g_assert_true(lattice_media_picker_act(picker, item, 0, &error));
		g_assert_false(lattice_media_picker_act(picker, item, 0, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		SPIN_UNTIL(!lattice_media_picker_item_get_busy(item));
		g_assert_cmpuint(asked(&f, "POST /api/v1/movies? {\"tmdb_id\":6001}"), ==, 1);
		expect_card(item, "The Quiet Orchard", "2031 \xc2\xb7 Requested", "");
		g_assert_false(lattice_media_picker_get_closed(picker));

		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "axis", "asked_by", "@sam \"s\\\":example.org", &error));
		g_assert_no_error(error);
		act(picker, lattice_media_picker_lookup(picker, "Books", 0), 0);
		g_assert_cmpuint(asked(&f, "POST /api/v1/books? {\"title_id\":9003,\"for\":\"@sam \\\"s\\\\\\\":example.org\"}"), ==, 1);
		g_assert_true(lattice_plugin_manager_set_setting(f.plugins, "axis", "asked_by", "", &error));

		item = lattice_media_picker_lookup(picker, "Music", 0);
		act(picker, item, 0);
		g_assert_cmpuint(asked(&f, "POST /api/v1/albums? {\"title_id\":9004}"), ==, 1);
		expect_card(item, "Lanterns by Bo Sample", "2028 \xc2\xb7 Axis has it already", "");

		/* a show Axis has: its first season is there, all means what is missing */
		item = lattice_media_picker_lookup(picker, "Shows", 0);
		act(picker, item, 1);
		expect_card(item, "Copperfen", "2029 \xc2\xb7 Season 1 is there already.", "All seasons|First season|Latest season");
		g_assert_cmpuint(asked(&f, "POST /api/v1/series"), ==, 0);
		act(picker, item, 0);
		g_assert_cmpuint(asked(&f, "POST /api/v1/series? {\"tmdb_id\":7001,\"seasons\":[2]}"), ==, 1);
		expect_card(item, "Copperfen", "2029 \xc2\xb7 Requested", "");

		/* one that it does not have: all is no list, the others a number */
		act(picker, lattice_media_picker_lookup(picker, "Shows", 1), 0);
		g_assert_cmpuint(asked(&f, "POST /api/v1/series? {\"tmdb_id\":7005}"), ==, 1);
		picker = search(&f, "/axis fen");
		act(picker, lattice_media_picker_lookup(picker, "Shows", 1), 1);
		g_assert_cmpuint(asked(&f, "POST /api/v1/series? {\"tmdb_id\":7005,\"seasons\":[1]}"), ==, 1);
		picker = search(&f, "/axis fen");
		act(picker, lattice_media_picker_lookup(picker, "Shows", 1), 2);
		g_assert_cmpuint(asked(&f, "POST /api/v1/series? {\"tmdb_id\":7005,\"seasons\":[2]}"), ==, 1);
		g_assert_cmpuint(asked(&f, "POST "), ==, 7);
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
		LatticeMediaPicker *picker;
		LatticeMediaPickerItem *movie;

		f.albums = 1;
		picker = search(&f, "/axis orchard");
		movie = lattice_media_picker_lookup(picker, "Movies", 0);

		f.errors = 1;
		f.status = 409;
		f.error = "{\"error\":\"needs-placement\",\"message\":\"No folder.\",\"wait\":null}";
		act(picker, movie, 0);
		expect_card(movie, "The Quiet Orchard",
		            "2031 \xc2\xb7 Axis is not set up for this yet: it has no default folder and profile.", "Request");
		f.errors = 1;
		f.error = "{\"error\":\"brand-new\",\"message\":\"Something new.\",\"wait\":null}";
		act(picker, movie, 0);
		expect_card(movie, "The Quiet Orchard", "2031 \xc2\xb7 Axis says: Something new.", "Request");
		g_assert_cmpuint(asked(&f, "POST "), ==, 2);

		/* busy: asked once more by itself, and not a third time */
		f.status = 503;
		f.error = "{\"error\":\"busy\",\"message\":\"No answer.\",\"wait\":1}";
		f.errors = 2;
		act(picker, movie, 0);
		g_assert_cmpuint(asked(&f, "POST "), ==, 4);
		expect_card(movie, "The Quiet Orchard", "2031 \xc2\xb7 Axis says: No answer.", "Request");
		f.errors = 1;
		act(picker, movie, 0);
		g_assert_cmpuint(asked(&f, "POST "), ==, 6);
		expect_card(movie, "The Quiet Orchard", "2031 \xc2\xb7 Requested", "");

		/* closed right after the click: the failure is still said */
		picker = search(&f, "/axis orchard");
		f.errors = 1;
		f.status = 500;
		f.error = "{\"error\":\"internal\",\"message\":\"Broken.\",\"wait\":null}";
		g_assert_true(lattice_media_picker_act(picker, lattice_media_picker_lookup(picker, "Movies", 0), 0, &error));
		lattice_media_picker_close(picker);
		SPIN_UNTIL(f.shown != NULL);
		g_assert_nonnull(strstr(f.shown, "The request was not made. Axis says: Broken."));
		expect_state(f.plugins, "axis", LATTICE_PLUGIN_STATE_LOADED);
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

		f.albums = 1;
		f.search_status = 503;
		f.search_body = "{\"error\":\"busy\",\"message\":\"The provider did not answer.\",\"wait\":5}";
		picker = search(&f, "/axis orchard");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Movies"), ==, "Axis says: The provider did not answer.");
		/* and again with More, which works now */
		f.search_body = NULL;
		g_assert_true(lattice_media_picker_load_more(picker, "Movies", &error));
		SPIN_UNTIL(count(picker, "Movies") == 5);

		f.search_status = 200;
		f.search_body = PAGE("", "false", "false");
		picker = search(&f, "/axis nothing");
		g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Movies"), ==, "Nothing found.");

		f.kinds_status = 404;
		f.kinds = "{\"error\":\"not-found\",\"message\":\"No such operation.\"}";
		picker = search(&f, "/axis orchard");
		g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "Movies"), "too old"));

		f.kinds_status = 200;
		f.kinds = "<html>a router's page</html>";
		picker = search(&f, "/axis orchard");
		g_assert_nonnull(strstr(lattice_media_picker_get_group_status(picker, "Shows"), "Is this an Axis server?"));
		expect_state(f.plugins, "axis", LATTICE_PLUGIN_STATE_LOADED);
	}
	fixture_teardown(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/axis/not-set-up", test_not_set_up);
	g_test_add_func("/axis/search", test_search);
	g_test_add_func("/axis/not-ready", test_not_ready);
	g_test_add_func("/axis/request", test_request);
	g_test_add_func("/axis/refused", test_refused);
	g_test_add_func("/axis/bad-server", test_bad_server);
	return g_test_run();
}
