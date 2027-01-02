/* test-media-picker.c - plugins' media pickers: open, fill, preview, choose, refuse
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A Tallow plugin (and a Lua one, for the bindings and the hostile text)
 * opens media pickers from its commands against a mock picture site on
 * 127.0.0.1 (plain http, which a plugin may use for this computer only).
 * The app runs the offline demo, so a chosen picture lands in the demo
 * room as a local echo, the way any attachment does.
 *
 *   - a picker opens in the command's room, its groups, pictures, status
 *     lines and next tokens come through; titles and group names are one
 *     clean line (controls, line breaks, bidi overrides gone);
 *   - "more" reaches on_media_more with the group and token;
 *   - previews and picks are fetched and checked: HTML, SVG, garbage
 *     behind a GIF signature, oversized answers, redirects and 404s are
 *     refused; a good GIF is sent to the demo room, under a name lattice
 *     chose, and the picker closes;
 *   - the plugin is refused (LATTICE_ERROR_DENIED or _INVALID, and stays
 *     loaded) for: no media grant, a URL outside its network scope, plain
 *     http to another host, credentials, an over-long URL, a {key}
 *     placeholder, an over-long or unprintable next
 *     token, a negative size, an unknown or another plugin's picker id,
 *     opening a picker outside on_command;
 *   - a second picker of the same plugin closes the first; closing one
 *     cancels it and later additions are dropped.
 */

#include "lattice-test-time.h"
#include "plugin-test-util.h"

#include <libsoup/soup.h>

#define WAIT_US (lattice_test_patience(8))

/* ── a GIF, built here (an uncompressed LZW stream) ──────────────────── */

static GBytes *
make_gif(
	guint frames,
	guint w,
	guint h
){
	GByteArray *out = g_byte_array_new();
	guint8 hdr[13] = { 'G', 'I', 'F', '8', '9', 'a', 0, 0, 0, 0, 0xF6, 0, 0 };
	guint i;
	guint k;

	hdr[6] = (guint8)w;
	hdr[8] = (guint8)h;
	g_byte_array_append(out, hdr, 13);
	for (i = 0; i < 128; i++)
	{
		guint8 rgb[3] = { (guint8)(i * 2), (guint8)(255 - i * 2), (guint8)i };

		g_byte_array_append(out, rgb, 3);
	}
	g_byte_array_append(out, (const guint8 *)"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19);
	for (k = 0; k < frames; k++)
	{
		guint8 gce[8] = { 0x21, 0xF9, 0x04, 0x00, 10, 0, 0x00, 0x00 };
		guint8 desc[10] = { 0x2C, 0, 0, 0, 0, 0, 0, 0, 0, 0x00 };
		GByteArray *lzw = g_byte_array_new();
		guint8 code;
		gsize p;

		desc[5] = (guint8)w;
		desc[7] = (guint8)h;
		g_byte_array_append(out, gce, 8);
		g_byte_array_append(out, desc, 10);
		code = 7;
		g_byte_array_append(out, &code, 1);
		for (p = 0; p < (gsize)w * h; p++)
		{
			if (p % 126 == 0)
			{
				code = 128;
				g_byte_array_append(lzw, &code, 1);
			}
			code = (guint8)(k % 128);
			g_byte_array_append(lzw, &code, 1);
		}
		code = 129;
		g_byte_array_append(lzw, &code, 1);
		for (p = 0; p < lzw->len; p += code)
		{
			code = (guint8)MIN((gsize)255, lzw->len - p);
			g_byte_array_append(out, &code, 1);
			g_byte_array_append(out, lzw->data + p, code);
		}
		code = 0;
		g_byte_array_append(out, &code, 1);
		g_byte_array_unref(lzw);
	}
	g_byte_array_append(out, (const guint8 *)"\x3b", 1);
	return g_byte_array_free_to_bytes(out);
}

/* ── the mock picture site ───────────────────────────────────────────── */

typedef struct
{
	SoupServer *server;
	gchar      *base;     /* http://127.0.0.1:PORT */
	GBytes     *gif;
	guint       hits;
} Site;

static void
on_site(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	Site *s = user_data;

	(void)server;
	(void)query;
	s->hits++;
	if (g_strcmp0(path, "/pick.gif") == 0 || g_strcmp0(path, "/preview.gif") == 0)
	{
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/gif", SOUP_MEMORY_COPY, g_bytes_get_data(s->gif, NULL),
		                                 g_bytes_get_size(s->gif));
	}
	else if (g_strcmp0(path, "/html") == 0)
	{
		static const gchar html[] = "<html><script>alert(1)</script></html>";

		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/gif", SOUP_MEMORY_STATIC, html, sizeof html - 1);
	}
	else if (g_strcmp0(path, "/svg") == 0)
	{
		static const gchar svg[] = "<svg xmlns='http://www.w3.org/2000/svg'><script>alert(1)</script></svg>";

		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/svg+xml", SOUP_MEMORY_STATIC, svg, sizeof svg - 1);
	}
	else if (g_strcmp0(path, "/garbage") == 0)
	{
		static const gchar junk[] = "GIF89a\xff\xff\xff\xff\x00\x01\x02 not really a gif at all";

		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/gif", SOUP_MEMORY_STATIC, junk, sizeof junk - 1);
	}
	else if (g_strcmp0(path, "/big") == 0)
	{
		/* a GIF signature, then 17 MiB: over every cap */
		gsize n = (gsize)17 * 1024 * 1024;
		guint8 *big = g_malloc0(n);

		memcpy(big, "GIF89a", 6);
		soup_server_message_set_status(msg, 200, NULL);
		soup_server_message_set_response(msg, "image/gif", SOUP_MEMORY_TAKE, (const gchar *)big, n);
	}
	else if (g_strcmp0(path, "/redirect") == 0)
	{
		g_autofree gchar *to = g_strdup_printf("%s/pick.gif", s->base);

		soup_server_message_set_redirect(msg, 302, to);
	}
	else
		soup_server_message_set_status(msg, 404, NULL);
}

static Site *
site_new(void)
{
	Site *s = g_new0(Site, 1);
	g_autoptr(GError) error = NULL;
	GSList *uris;

	s->gif = make_gif(2, 4, 4);
	s->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(s->server, NULL, on_site, s, NULL);
	g_assert_true(soup_server_listen_local(s->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(s->server);
	s->base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	return s;
}

static void
site_free(
	Site *s
){
	soup_server_disconnect(s->server);
	g_object_unref(s->server);
	g_bytes_unref(s->gif);
	g_free(s->base);
	g_free(s);
}

/* ── the plugins ─────────────────────────────────────────────────────── */

/*
 * The Tallow plugin: BASE is the mock site.  Every refusal is a command
 * of its own, so each one fails alone and the plugin stays loaded.
 */
static const gchar TALLOW_SOURCE[] =
	"import lattice;\n"
	"\n"
	"fn plugin_register() {\n"
	"\tregister_command(\"pick\", \"a picker\");\n"
	"\tregister_command(\"pickbad\", \"bad pictures\");\n"
	"\tregister_command(\"evil-origin\", \"x\");\n"
	"\tregister_command(\"evil-http\", \"x\");\n"
	"\tregister_command(\"evil-cred\", \"x\");\n"
	"\tregister_command(\"evil-long\", \"x\");\n"
	"\tregister_command(\"evil-key\", \"x\");\n"
	"\tregister_command(\"evil-many\", \"x\");\n"
	"\tregister_command(\"evil-token\", \"x\");\n"
	"\tregister_command(\"evil-token-space\", \"x\");\n"
	"\tregister_command(\"evil-size\", \"x\");\n"
	"\tregister_command(\"evil-id\", \"x\");\n"
	"\tregister_command(\"steal\", \"x\");\n"
	"\tregister_command(\"more-opens\", \"x\");\n"
	"}\n"
	"\n"
	"fn on_command(ev: Event) -> own ?str {\n"
	"\tif ev.command == \"steal\" {\n"
	"\t\tmedia_picker_add(ev.args, \"One\", \"stolen\", \"BASE/preview.gif\", \"BASE/pick.gif\", 4, 4);\n"
	"\t\treturn none;\n"
	"\t}\n"
	"\tif ev.command == \"evil-id\" {\n"
	"\t\tmedia_picker_add(\"pick-99999\", \"One\", \"x\", \"BASE/preview.gif\", \"BASE/pick.gif\", 4, 4);\n"
	"\t\treturn none;\n"
	"\t}\n"
	"\tlet id = media_picker_open(\"Test: ${ev.args}\");\n"
	"\tif ev.command == \"pick\" {\n"
	"\t\tmedia_picker_group(id, \"One\");\n"
	"\t\tmedia_picker_group(id, \"Two\");\n"
	"\t\tmedia_picker_add(id, \"One\", \"Good one\", \"BASE/preview.gif\", \"BASE/pick.gif\", 4, 4);\n"
	"\t\tmedia_picker_add(id, \"One\", \"Second\", \"BASE/preview.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t\tmedia_picker_done(id, \"One\", \"\", \"page2\");\n"
	"\t\tmedia_picker_done(id, \"Two\", \"Nothing here\", \"\");\n"
	"\t\treturn some id;\n"
	"\t}\n"
	"\tif ev.command == \"pickbad\" {\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"html\", \"BASE/html\", \"BASE/html\", 0, 0);\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"svg\", \"BASE/svg\", \"BASE/svg\", 0, 0);\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"garbage\", \"BASE/garbage\", \"BASE/garbage\", 0, 0);\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"big\", \"BASE/big\", \"BASE/big\", 0, 0);\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"redirect\", \"BASE/redirect\", \"BASE/redirect\", 0, 0);\n"
	"\t\tmedia_picker_add(id, \"Bad\", \"missing\", \"BASE/missing\", \"BASE/missing\", 0, 0);\n"
	"\t\tmedia_picker_done(id, \"Bad\", \"\", \"\");\n"
	"\t\treturn some id;\n"
	"\t}\n"
	"\tif ev.command == \"more-opens\" {\n"
	"\t\tmedia_picker_done(id, \"G\", \"\", \"next\");\n"
	"\t\treturn some id;\n"
	"\t}\n"
	"\tif ev.command == \"evil-origin\" {\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"https://evil.example/a.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t}\n"
	"\tif ev.command == \"evil-http\" {\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"http://example.org/a.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t}\n"
	"\tif ev.command == \"evil-cred\" {\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"CREDBASE/a.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t}\n"
	"\tif ev.command == \"evil-long\" {\n"
	"\t\tlet tail = \"a\".repeat(3000);\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"BASE/${tail}\", \"BASE/pick.gif\", 0, 0);\n"
	"\t}\n"
	"\tif ev.command == \"evil-key\" {\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"BASE/{key}/a.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t}\n"
	"\tif ev.command == \"evil-many\" {\n"
	"\t\tfor i in 0..201 {\n"
	"\t\t\tmedia_picker_add(id, \"E\", \"n${i}\", \"BASE/preview.gif\", \"BASE/pick.gif\", 0, 0);\n"
	"\t\t}\n"
	"\t\tmedia_picker_done(id, \"E\", \"\", \"\");\n"
	"\t}\n"
	"\tif ev.command == \"evil-token\" {\n"
	"\t\tmedia_picker_done(id, \"E\", \"\", \"t\".repeat(300));\n"
	"\t}\n"
	"\tif ev.command == \"evil-token-space\" {\n"
	"\t\tmedia_picker_done(id, \"E\", \"\", \"a b\");\n"
	"\t}\n"
	"\tif ev.command == \"evil-size\" {\n"
	"\t\tmedia_picker_add(id, \"E\", \"x\", \"BASE/preview.gif\", \"BASE/pick.gif\", 0 - 5, 4);\n"
	"\t}\n"
	"\treturn some id;\n"
	"}\n"
	"\n"
	"fn on_media_more(ev: Event) -> own ?str {\n"
	"\tif ev.args == \"G\" {\n"
	"\t\tlet again = media_picker_open(\"again\");\n"
	"\t\treturn none;\n"
	"\t}\n"
	"\tmedia_picker_add(ev.name, ev.args, \"More ${ev.body}\", \"BASE/preview.gif\", \"BASE/pick.gif\", 4, 4);\n"
	"\tmedia_picker_done(ev.name, ev.args, \"\", \"\");\n"
	"\treturn none;\n"
	"}\n";

/* The Lua plugin: hostile text (a stranger's titles) through the bindings. */
static const gchar LUA_SOURCE[] =
	"lattice.register_command('lua-pick', 'a picker from Lua')\n"
	"lattice.register_command('many', 'more requests than run at a time')\n"
	"lattice.register_command('lua-broken', 'an answer it fails on')\n"
	"local answers, broken = 0, false\n"
	"function on_http_response(ev)\n"
	"  if broken then lattice.notify('no', 'grant') end\n"
	"  answers = answers + 1\n"
	"  lattice.storage_set('answers', ev.args .. ' ' .. answers)\n"
	"end\n"
	"function on_command(ev)\n"
	"  if ev.command == 'many' then\n"
	"    if ev.args == 'said' then return lattice.storage_get('answers') or '' end\n"
	"    for i = 1, tonumber(ev.args) do lattice.http_get('BASE/pick.gif') end\n"
	"    return 'asked'\n"
	"  end\n"
	"  if ev.command == 'lua-broken' then\n"
	"    broken = true\n"
	"    local id = lattice.media_picker_open('Broken')\n"
	"    lattice.media_picker_group(id, 'G')\n"
	"    lattice.http_get('BASE/pick.gif')\n"
	"    return id\n"
	"  end\n"
	"  local id = lattice.media_picker_open('Lua\\n\\226\\128\\174gnp.exe')\n"
	"  lattice.media_picker_group(id, '\\226\\128\\174evil\\ngroup\\1')\n"
	"  lattice.media_picker_add(id, '\\226\\128\\174evil\\ngroup\\1', 'A\\tB\\226\\128\\174<b>C</b>\\1\\r\\nD',\n"
	"    'BASE/preview.gif', 'BASE/pick.gif')\n"
	"  lattice.media_picker_done(id, '\\226\\128\\174evil\\ngroup\\1', 'all\\ngood\\226\\129\\166', '')\n"
	"  return id\n"
	"end\n";

typedef struct
{
	Site                 *site;
	LatticeConfig        *config;
	LatticeApp           *app;
	LatticePluginManager *plugins;
	GPtrArray            *pickers;   /* every LatticeApp::plugin-media-picker */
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

static gchar *
with_base(
	const gchar *source,
	const gchar *base
){
	g_autofree gchar *cred = g_strdup_printf("http://user:pw@%s", base + strlen("http://"));
	g_autofree gchar *a = NULL;
	GString *s = g_string_new(source);

	g_string_replace(s, "CREDBASE", cred, 0);
	g_string_replace(s, "BASE", base, 0);
	(void)a;
	return g_string_free(s, FALSE);
}

static void
approve(
	Fixture     *f,
	const gchar *id
){
	g_autoptr(GError) error = NULL;
	LatticePlugin *plugin = lattice_plugin_manager_lookup(f->plugins, id);

	g_assert_nonnull(plugin);
	g_assert_true(lattice_plugin_manager_approve(f->plugins, plugin, &error));
	g_assert_no_error(error);
}

static gboolean
fixture_setup(
	Fixture *f
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *network = NULL;
	g_autofree gchar *tallow = NULL;
	g_autofree gchar *lua = NULL;
	g_autofree gchar *d1 = NULL;
	g_autofree gchar *d2 = NULL;
	const gchar *path[2];
	const gchar *enable[] = { "picker-t", "picker-l", NULL };

	if (!lattice_plugin_runtime_is_supported("tallow"))
	{
		g_test_skip("no Tallow runtime (SUET=0)");
		return FALSE;
	}
	f->site = site_new();
	f->pickers = g_ptr_array_new_with_free_func(g_object_unref);
	f->root = test_plugin_root("media-picker");
	network = g_strdup_printf("network: [\"%s\"]\n", f->site->base);
	tallow = with_base(TALLOW_SOURCE, f->site->base);
	d1 = write_plugin_extra(f->root, "picker-t", "tallow", "[\"commands\", \"network\", \"media\"]",
	                        "[\"command\", \"media_more\"]", network, tallow);
	if (lattice_plugin_runtime_is_supported("lua"))
	{
		lua = with_base(LUA_SOURCE, f->site->base);
		d2 = write_plugin_extra(f->root, "picker-l", "lua",
		                        "[\"commands\", \"network\", \"media\", \"storage\"]",
		                        "[\"command\", \"http_response\"]", network, lua);
	}

	f->config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(f->config, "plugins.enable", enable, &error));
	g_assert_no_error(error);
	f->app = lattice_app_new(f->config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(f->app));
	lattice_app_activate_demo(f->app);
	g_signal_connect(f->app, "plugin-media-picker", G_CALLBACK(on_picker), f);
	f->plugins = lattice_app_get_plugins(f->app);
	path[0] = f->root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(f->plugins, path);
	lattice_plugin_manager_load_all(f->plugins);
	approve(f, "picker-t");
	if (d2 != NULL)
		approve(f, "picker-l");
	lattice_plugin_manager_load_all(f->plugins);
	expect_state(f->plugins, "picker-t", LATTICE_PLUGIN_STATE_LOADED);
	return TRUE;
}

static void
fixture_teardown(
	Fixture *f
){
	g_clear_pointer(&f->pickers, g_ptr_array_unref);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	if (f->site != NULL)
		site_free(f->site);
	g_free(f->root);
}

/* /@line in the demo room; the picker it opened (the last one emitted) */
static LatticeMediaPicker *
open_picker(
	Fixture     *f,
	const gchar *line
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;
	guint before = f->pickers->len;

	if (!lattice_plugin_manager_run_command(f->plugins, LATTICE_DEMO_ROOM_ID, line, &said, &error))
		g_error("%s: %s", line, error->message);
	g_assert_cmpuint(f->pickers->len, ==, before + 1);
	return g_ptr_array_index(f->pickers, f->pickers->len - 1);
}

/* /@line must fail with @code, and the plugin stays loaded */
static void
refused(
	Fixture     *f,
	const gchar *line,
	gint         code
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *said = NULL;

	if (lattice_plugin_manager_run_command(f->plugins, LATTICE_DEMO_ROOM_ID, line, &said, &error))
		g_error("%s was not refused", line);
	if (!g_error_matches(error, LATTICE_ERROR, code))
		g_error("%s: expected code %d, got %s", line, code, error->message);
	expect_state(f->plugins, "picker-t", LATTICE_PLUGIN_STATE_LOADED);
}

typedef struct
{
	gboolean  done;
	GBytes   *bytes;
	gchar    *mimetype;
	gboolean  ok;
	GError   *error;
} Wait;

static void
spin(
	gboolean *flag
){
	gint64 until = g_get_monotonic_time() + WAIT_US;

	while (!*flag && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_true(*flag);
}

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	w->bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, &w->mimetype,
	                                                     &w->error);
	w->done = TRUE;
}

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wait *w = user_data;

	w->ok = lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &w->error);
	w->done = TRUE;
}

static void
wait_clear(
	Wait *w
){
	g_clear_pointer(&w->bytes, g_bytes_unref);
	g_clear_pointer(&w->mimetype, g_free);
	g_clear_error(&w->error);
	w->done = FALSE;
	w->ok = FALSE;
}

/* ── tests ───────────────────────────────────────────────────────────── */

/* a picker in the command's room: groups, pictures, status, next token */
static void
test_open_add_done(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_auto(GStrv) groups = NULL;
	GListModel *one;
	LatticeMediaPickerItem *item;

	if (!fixture_setup(&f))
		return;
	picker = open_picker(&f, "/pick penguins");
	g_assert_cmpstr(lattice_media_picker_get_room_id(picker), ==, LATTICE_DEMO_ROOM_ID);
	g_assert_cmpstr(lattice_media_picker_get_plugin_id(picker), ==, "picker-t");
	g_assert_cmpstr(lattice_media_picker_get_title(picker), ==, "Test: penguins");
	g_assert_true(g_str_has_prefix(lattice_media_picker_get_id(picker), "pick-"));
	groups = lattice_media_picker_dup_groups(picker);
	g_assert_cmpuint(g_strv_length(groups), ==, 2);
	g_assert_cmpstr(groups[0], ==, "One");
	g_assert_cmpstr(groups[1], ==, "Two");

	one = lattice_media_picker_get_items(picker, "One");
	g_assert_cmpuint(g_list_model_get_n_items(one), ==, 2);
	item = lattice_media_picker_lookup(picker, "One", 0);
	g_assert_cmpstr(lattice_media_picker_item_get_title(item), ==, "Good one");
	g_assert_cmpstr(lattice_media_picker_item_get_group(item), ==, "One");
	g_assert_cmpuint(lattice_media_picker_item_get_width(item), ==, 4);
	g_assert_false(lattice_media_picker_get_group_loading(picker, "One"));
	g_assert_true(lattice_media_picker_get_group_has_more(picker, "One"));
	g_assert_null(lattice_media_picker_get_group_status(picker, "One"));
	g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "Two"), ==, "Nothing here");
	g_assert_false(lattice_media_picker_get_group_has_more(picker, "Two"));
	g_assert_null(lattice_media_picker_get_items(picker, "Three"));
	g_assert_null(lattice_media_picker_lookup(picker, "One", 9));
	fixture_teardown(&f);
}

/* "more" reaches on_media_more with the group and the token */
static void
test_more(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_autoptr(GError) error = NULL;
	gint64 until;

	if (!fixture_setup(&f))
		return;
	picker = open_picker(&f, "/pick more");
	g_assert_true(lattice_media_picker_load_more(picker, "One", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_media_picker_get_group_loading(picker, "One"));
	g_assert_false(lattice_media_picker_load_more(picker, "One", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	until = g_get_monotonic_time() + WAIT_US;
	while (lattice_media_picker_get_group_loading(picker, "One") && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_media_picker_get_items(picker, "One")), ==, 3);
	g_assert_cmpstr(lattice_media_picker_item_get_title(lattice_media_picker_lookup(picker, "One", 2)), ==,
	                "More page2");
	g_assert_false(lattice_media_picker_get_group_has_more(picker, "One"));
	g_assert_false(lattice_media_picker_load_more(picker, "Two", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	fixture_teardown(&f);
}

/* on_media_more cannot open a picker: the group is done, saying so */
static void
test_more_cannot_open(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_autoptr(GError) error = NULL;
	gint64 until;
	guint before;

	if (!fixture_setup(&f))
		return;
	picker = open_picker(&f, "/more-opens");
	before = f.pickers->len;
	g_assert_true(lattice_media_picker_load_more(picker, "G", &error));
	until = g_get_monotonic_time() + WAIT_US;
	while (lattice_media_picker_get_group_loading(picker, "G") && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "G"), ==, "the plugin could not load more");
	g_assert_cmpuint(f.pickers->len, ==, before);
	g_assert_false(lattice_media_picker_get_closed(picker));
	expect_state(f.plugins, "picker-t", LATTICE_PLUGIN_STATE_LOADED);
	fixture_teardown(&f);
}

/* a preview: fetched from the site, checked, its type sniffed */
static void
test_preview(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	Wait w = { 0 };

	if (!fixture_setup(&f))
		return;
	picker = open_picker(&f, "/pick preview");
	lattice_media_picker_load_preview_async(picker, lattice_media_picker_lookup(picker, "One", 0), NULL, on_preview,
	                                        &w);
	g_assert_false(w.done);
	spin(&w.done);
	g_assert_no_error(w.error);
	g_assert_cmpstr(w.mimetype, ==, "image/gif");
	g_assert_true(g_bytes_equal(w.bytes, f.site->gif));
	wait_clear(&w);
	fixture_teardown(&f);
}

/* choosing sends the GIF to the command's room under lattice's name; the picker closes */
static void
test_choose(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	LatticeTimelineModel *timeline;
	g_autoptr(LatticeTimelineItem) last = NULL;
	Wait w = { 0 };
	guint before;

	if (!fixture_setup(&f))
		return;
	timeline = lattice_app_get_timeline(f.app, LATTICE_DEMO_ROOM_ID);
	before = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	picker = open_picker(&f, "/pick send");
	lattice_media_picker_choose_async(picker, lattice_media_picker_lookup(picker, "One", 0), NULL, on_chosen, &w);
	spin(&w.done);
	g_assert_no_error(w.error);
	g_assert_true(w.ok);
	g_assert_true(lattice_media_picker_get_closed(picker));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(timeline)), >, before);
	last = g_list_model_get_item(G_LIST_MODEL(timeline), g_list_model_get_n_items(G_LIST_MODEL(timeline)) - 1);
	g_assert_cmpint(lattice_timeline_item_get_kind(last), ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_cmpstr(lattice_timeline_item_get_media_filename(last), ==, "good-one.gif");
	g_assert_cmpstr(lattice_timeline_item_get_media_mimetype(last), ==, "image/gif");

	/* closed: nothing more is fetched or sent */
	wait_clear(&w);
	lattice_media_picker_choose_async(picker, lattice_media_picker_lookup(picker, "One", 1), NULL, on_chosen, &w);
	spin(&w.done);
	g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	wait_clear(&w);
	fixture_teardown(&f);
}

/* HTML, SVG, garbage, oversized, a redirect, a 404: refused, nothing sent */
static void
test_untrusted_bytes(void)
{
	static const struct
	{
		guint position;
		gint  code;
	} bad[] = {
		{ 0, LATTICE_ERROR_INVALID },    /* HTML */
		{ 1, LATTICE_ERROR_INVALID },    /* SVG */
		{ 2, LATTICE_ERROR_INVALID },    /* a GIF signature and junk */
		{ 3, LATTICE_ERROR_TOO_LARGE },  /* 17 MiB */
		{ 4, LATTICE_ERROR_FAILED },     /* a redirect, not followed */
		{ 5, LATTICE_ERROR_FAILED },     /* 404 */
	};
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	LatticeTimelineModel *timeline;
	guint before;
	guint i;

	if (!fixture_setup(&f))
		return;
	timeline = lattice_app_get_timeline(f.app, LATTICE_DEMO_ROOM_ID);
	before = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	picker = open_picker(&f, "/pickbad");
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		Wait w = { 0 };

		lattice_media_picker_load_preview_async(picker, lattice_media_picker_lookup(picker, "Bad", bad[i].position),
		                                        NULL, on_preview, &w);
		spin(&w.done);
		if (w.bytes != NULL)
			g_error("preview %u was accepted", i);
		if (!g_error_matches(w.error, LATTICE_ERROR, bad[i].code))
			g_error("preview %u: expected %d, got %s", i, bad[i].code, w.error != NULL ? w.error->message : "none");
		wait_clear(&w);

		lattice_media_picker_choose_async(picker, lattice_media_picker_lookup(picker, "Bad", bad[i].position), NULL,
		                                  on_chosen, &w);
		spin(&w.done);
		g_assert_false(w.ok);
		g_assert_true(g_error_matches(w.error, LATTICE_ERROR, bad[i].code));
		g_assert_false(lattice_media_picker_get_closed(picker));
		wait_clear(&w);
	}
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(timeline)), ==, before);
	fixture_teardown(&f);
}

/* everything a plugin may get wrong: refused, the plugin stays loaded */
static void
test_refusals(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *first;
	g_autofree gchar *steal = NULL;
	g_autoptr(GError) error = NULL;

	if (!fixture_setup(&f))
		return;
	refused(&f, "/evil-origin", LATTICE_ERROR_DENIED);
	refused(&f, "/evil-http", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-cred", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-long", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-key", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-token", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-token-space", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-size", LATTICE_ERROR_INVALID);
	refused(&f, "/evil-id", LATTICE_ERROR_DENIED);

	/* one too many is left out, and the group still ends */
	first = open_picker(&f, "/evil-many");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_media_picker_get_items(first, "E")), ==,
	                 LATTICE_MEDIA_PICKER_MAX_ITEMS);
	g_assert_false(lattice_media_picker_get_group_loading(first, "E"));

	/* another plugin's picker id */
	if (lattice_plugin_runtime_is_supported("lua"))
	{
		first = open_picker(&f, "/lua-pick");
		steal = g_strdup_printf("/steal %s", lattice_media_picker_get_id(first));
		refused(&f, steal, LATTICE_ERROR_DENIED);
		g_assert_cmpuint(g_list_model_get_n_items(lattice_media_picker_get_items(first, "evil group")), ==, 1);
	}

	/* without the media grant: no picker at all */
	g_assert_true(lattice_plugin_manager_set_granted(f.plugins, "picker-t", "media", FALSE, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(f.plugins);
	refused(&f, "/pick nope", LATTICE_ERROR_DENIED);
	fixture_teardown(&f);
}

/* titles, groups and status lines from strangers: one clean line each */
static void
test_hostile_text(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_auto(GStrv) groups = NULL;
	LatticeMediaPickerItem *item;

	if (!fixture_setup(&f))
		return;
	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		fixture_teardown(&f);
		g_test_skip("no Lua runtime");
		return;
	}
	picker = open_picker(&f, "/lua-pick");
	g_assert_cmpstr(lattice_media_picker_get_title(picker), ==, "Lua gnp.exe");
	groups = lattice_media_picker_dup_groups(picker);
	g_assert_cmpuint(g_strv_length(groups), ==, 1);
	g_assert_cmpstr(groups[0], ==, "evil group");
	item = lattice_media_picker_lookup(picker, "evil group", 0);
	g_assert_nonnull(item);
	g_assert_cmpstr(lattice_media_picker_item_get_title(item), ==, "A B <b>C</b> D");
	g_assert_cmpstr(lattice_media_picker_get_group_status(picker, "evil group"), ==, "all good");
	fixture_teardown(&f);
}

/* more requests than run at a time: the others wait and come too, up to a
 * bound; an answer the plugin fails on leaves no group loading */
static void
test_many_requests(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *picker;
	g_autofree gchar *said = NULL;
	g_autoptr(GError) error = NULL;
	gint64 until = g_get_monotonic_time() + lattice_test_patience(30);

	if (!fixture_setup(&f))
		return;
	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		fixture_teardown(&f);
		g_test_skip("no Lua runtime");
		return;
	}
	g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/many 9", NULL, &error));
	g_assert_no_error(error);
	while (g_strcmp0(said, "200 9") != 0 && g_get_monotonic_time() < until)
	{
		g_main_context_iteration(NULL, FALSE);
		g_clear_pointer(&said, g_free);
		g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/many said", &said, &error));
	}
	g_assert_cmpstr(said, ==, "200 9");
	g_assert_cmpuint(f.site->hits, ==, 9);
	/* not without end */
	g_assert_false(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/many 100", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	lattice_plugin_manager_load_all(f.plugins);
	picker = open_picker(&f, "/lua-broken");
	g_assert_true(lattice_media_picker_get_group_loading(picker, "G"));
	until = g_get_monotonic_time() + lattice_test_patience(30);
	while (lattice_media_picker_get_group_loading(picker, "G") && g_get_monotonic_time() < until)
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(lattice_media_picker_get_group_loading(picker, "G"));
	g_assert_nonnull(lattice_media_picker_get_group_status(picker, "G"));
	fixture_teardown(&f);
}

/* one picker per plugin: a second closes the first; a closed one takes nothing */
static void
test_second_closes_first(void)
{
	Fixture f = { 0 };
	LatticeMediaPicker *first;
	LatticeMediaPicker *second;
	g_autoptr(GError) error = NULL;

	if (!fixture_setup(&f))
		return;
	first = open_picker(&f, "/pick a");
	second = open_picker(&f, "/pick b");
	g_assert_true(lattice_media_picker_get_closed(first));
	g_assert_false(lattice_media_picker_get_closed(second));
	g_assert_false(lattice_media_picker_get_group_has_more(first, "One"));
	g_assert_false(lattice_media_picker_load_more(first, "One", &error));
	g_clear_error(&error);
	lattice_media_picker_close(second);
	lattice_media_picker_close(second);
	g_assert_true(lattice_media_picker_get_closed(second));
	fixture_teardown(&f);
}

/* the manifest: media needs network and commands; media_more needs media */
/*
 * Cards from Lua: hostile text is cleaned, what is no card is refused, an
 * action reaches on_choice with the card's token and the action's name,
 * and a plugin with cards only cannot add pictures.
 */
static const gchar CARDS_SOURCE[] =
	"lattice.register_command('cards', 'cards from Lua')\n"
	"local function no(...) if pcall(...) then error('not refused') end end\n"
	"function on_command(ev)\n"
	"  local id = lattice.media_picker_open('Cards')\n"
	"  lattice.choice_add(id, 'G', 'one', 'A\\tB\\226\\128\\174<b>C</b>\\nD', 'no\\nte', 'line\\none', '', 'Do <it>\\n\\nOr\\226\\128\\174 not')\n"
	"  lattice.choice_add(id, 'G', 'two', 'Bare')\n"
	"  no(lattice.choice_add, id, 'G', '', 'no token')\n"
	"  no(lattice.choice_add, id, 'G', 'a b', 'a space')\n"
	"  no(lattice.choice_add, id, 'G', string.rep('x', 257), 'long')\n"
	"  no(lattice.choice_add, id, 'G', 'x', 'five', '', '', '', 'a\\nb\\nc\\nd\\ne')\n"
	"  no(lattice.choice_add, id, 'G', 'x', 'twice', '', '', '', 'a\\na')\n"
	"  no(lattice.choice_add, id, 'G', 'x', 'a poster without network', '', '', 'https://a.example/p.png')\n"
	"  no(lattice.choice_add, 'pick-999', 'G', 'x', 'not its picker')\n"
	"  no(lattice.media_picker_add, id, 'G', 'a picture', 'https://a.example/p.png', 'https://a.example/p.png')\n"
	"  lattice.choice_update('pick-999', 'x', 'gone: no error')\n"
	"  lattice.media_picker_done(id, 'G')\n"
	"  return tostring(lattice.media_picker_is_open(id)) .. tostring(lattice.media_picker_is_open('pick-999'))\n"
	"end\n"
	"function on_choice(ev)\n"
	"  lattice.choice_update(ev.name, ev.args, ev.args .. ': ' .. ev.body, 'Again')\n"
	"end\n";

static void
on_card_changed(
	LatticeMediaPickerItem *item,
	gpointer                user_data
){
	(void)item;
	(*(guint *)user_data)++;
}

static void
test_cards(void)
{
	g_autofree gchar *root = test_plugin_root("picker-cards");
	g_autofree gchar *dir = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *actions = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GPtrArray) pickers = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GError) error = NULL;
	const gchar *enable[] = { "picker-c", NULL };
	const gchar *path[] = { root, NULL };
	Fixture f = { NULL, NULL, NULL, NULL, pickers, NULL };
	LatticeMediaPicker *picker;
	LatticeMediaPickerItem *item;
	gint64 until;
	guint changed = 0;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	dir = write_plugin_extra(root, "picker-c", "lua", "[\"commands\", \"choices\"]", "[\"command\", \"choice\"]", NULL,
	                         CARDS_SOURCE);
	g_assert_true(lattice_config_set_string_list(config, "plugins.enable", enable, &error));
	app = lattice_app_new(config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(app));
	lattice_app_activate_demo(app);
	g_signal_connect(app, "plugin-media-picker", G_CALLBACK(on_picker), &f);
	f.plugins = lattice_app_get_plugins(app);
	lattice_plugin_manager_set_search_path(f.plugins, path);
	lattice_plugin_manager_load_all(f.plugins);
	approve(&f, "picker-c");
	lattice_plugin_manager_load_all(f.plugins);
	expect_state(f.plugins, "picker-c", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_manager_run_command(f.plugins, LATTICE_DEMO_ROOM_ID, "/cards", &said, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(said, ==, "truefalse");
	g_assert_cmpuint(pickers->len, ==, 1);
	picker = g_ptr_array_index(pickers, 0);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_media_picker_get_items(picker, "G")), ==, 2);

	item = lattice_media_picker_lookup(picker, "G", 0);
	g_assert_cmpstr(lattice_media_picker_item_get_title(item), ==, "A B <b>C</b> D");
	g_assert_cmpstr(lattice_media_picker_item_get_note(item), ==, "no te");
	g_assert_cmpstr(lattice_media_picker_item_get_detail(item), ==, "line one");
	actions = g_strjoinv("|", (gchar **)lattice_media_picker_item_get_actions(item));
	g_assert_cmpstr(actions, ==, "Do <it>|Or not");
	g_assert_false(lattice_media_picker_item_get_has_preview(item));
	g_assert_null(lattice_media_picker_item_get_actions(lattice_media_picker_lookup(picker, "G", 1)));

	g_signal_connect(item, "changed", G_CALLBACK(on_card_changed), &changed);
	g_assert_true(lattice_media_picker_act(picker, item, 0, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_media_picker_item_get_busy(item));
	g_assert_cmpuint(changed, ==, 1);
	for (until = g_get_monotonic_time() + lattice_test_patience(10);
	     lattice_media_picker_item_get_busy(item) && g_get_monotonic_time() < until; )
		g_main_context_iteration(NULL, FALSE);
	g_assert_false(lattice_media_picker_item_get_busy(item));
	g_assert_cmpuint(changed, ==, 2);
	g_assert_cmpstr(lattice_media_picker_item_get_note(item), ==, "one: Do <it>");
	g_assert_cmpstr(lattice_media_picker_item_get_actions(item)[0], ==, "Again");
	g_assert_false(lattice_media_picker_get_closed(picker));
}

static void
test_manifest(void)
{
	static const struct
	{
		const gchar *capabilities;
		const gchar *hooks;
		const gchar *extra;
		gboolean     ok;
	} cases[] = {
		{ "[\"commands\", \"network\", \"media\"]", "[\"command\", \"media_more\"]", "network: [\"https://a.example\"]\n", TRUE },
		{ "[\"commands\", \"media\"]", "[\"command\"]", NULL, FALSE },
		{ "[\"network\", \"media\"]", "[\"command\"]", "network: [\"https://a.example\"]\n", FALSE },
		{ "[\"commands\", \"network\"]", "[\"command\", \"media_more\"]", "network: [\"https://a.example\"]\n", FALSE },
		{ "[\"commands\", \"choices\"]", "[\"command\", \"media_more\", \"choice\"]", NULL, TRUE },
		{ "[\"choices\"]", "[\"room_opened\"]", NULL, FALSE },
		{ "[\"commands\", \"network\", \"media\"]", "[\"command\", \"choice\"]", "network: [\"https://a.example\"]\n", FALSE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *name = g_strdup_printf("media-manifest-%u", i);
		g_autofree gchar *root = test_plugin_root(name);
		g_autofree gchar *dir = write_plugin_extra(root, "m", "lua", cases[i].capabilities, cases[i].hooks,
		                                           cases[i].extra,
		                                           "function on_command(ev) end\nfunction on_room_opened(ev) end\n");
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);

		if (cases[i].ok)
		{
			g_assert_no_error(error);
			g_assert_nonnull(plugin);
		}
		else
		{
			g_assert_null(plugin);
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
		}
	}
	g_assert_true(lattice_plugin_capability_is_known("media"));
	g_assert_cmpstr(lattice_plugin_capability_describe("media"), !=, "");
	g_assert_true(lattice_plugin_capability_is_known("choices"));
	g_assert_cmpstr(lattice_plugin_capability_describe("choices"), !=, "");
}

/* the demo picker: generated GIFs, no network, sendable once the app adopts it */
static void
test_demo(void)
{
	g_autoptr(LatticeMediaPicker) picker = lattice_media_picker_new_demo();
	g_auto(GStrv) groups = lattice_media_picker_dup_groups(picker);
	Wait w = { 0 };

	g_assert_cmpuint(g_strv_length(groups), ==, 2);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_media_picker_get_items(picker, "GifSnap")), ==, 7);
	lattice_media_picker_load_preview_async(picker, lattice_media_picker_lookup(picker, "GifSnap", 2), NULL, on_preview,
	                                        &w);
	spin(&w.done);
	g_assert_no_error(w.error);
	g_assert_cmpstr(w.mimetype, ==, "image/gif");
	wait_clear(&w);
	/* adopted by nothing: it cannot send */
	lattice_media_picker_choose_async(picker, lattice_media_picker_lookup(picker, "GifSnap", 0), NULL, on_chosen, &w);
	spin(&w.done);
	g_assert_error(w.error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	wait_clear(&w);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/picker/open-add-done", test_open_add_done);
	g_test_add_func("/picker/more", test_more);
	g_test_add_func("/picker/more-cannot-open", test_more_cannot_open);
	g_test_add_func("/picker/preview", test_preview);
	g_test_add_func("/picker/choose", test_choose);
	g_test_add_func("/picker/untrusted-bytes", test_untrusted_bytes);
	g_test_add_func("/picker/refusals", test_refusals);
	g_test_add_func("/picker/hostile-text", test_hostile_text);
	g_test_add_func("/picker/many-requests", test_many_requests);
	g_test_add_func("/picker/second-closes-first", test_second_closes_first);
	g_test_add_func("/picker/cards", test_cards);
	g_test_add_func("/picker/manifest", test_manifest);
	g_test_add_func("/picker/demo", test_demo);
	return g_test_run();
}
