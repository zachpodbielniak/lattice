/* lattice-web-shot.c - render the web frontend to a PNG screenshot
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Loads a URL in a WebKitGTK view (an ephemeral network session: no
 * cookie, cache or storage is written to disk), waits until the page has
 * loaded and settled, snapshots the visible area and writes a PNG.  It is
 * how `make web-smoke` produces docs/screenshots/web-chat-demo.png.
 *
 * The URL comes from $LATTICE_WEB_SHOT_URL rather than the command line,
 * because the login link carries the web frontend's access token and
 * argv is visible to every user in /proc.  $LATTICE_WEB_SHOT_NEXT (a
 * path on the same server, "/?pane=dashboard") is loaded after it, with
 * the session the login made, and that page is the one captured.
 *
 * It opens a window, so it must only ever run on a private display: the
 * Makefile always starts it through tools/lattice-headless.sh.
 */

#include <gtk/gtk.h>
#include <webkit/webkit.h>
#include <stdlib.h>
#include <string.h>

#define WEB_SHOT_SETTLE_MS  (1500)
#define WEB_SHOT_TIMEOUT_S  (60)

static gchar    *opt_output = NULL;
static gint      opt_width = 1280;
static gint      opt_height = 800;
static gboolean  opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &opt_output, "PNG file to write", "PATH" },
	{ "width", 'W', 0, G_OPTION_ARG_INT, &opt_width, "Viewport width (default 1280)", "N" },
	{ "height", 'H', 0, G_OPTION_ARG_INT, &opt_height, "Viewport height (default 800)", "N" },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

/*
 * url_is_local:
 *
 * Whether @url is plain http on this computer: the loopback address, or a
 * name under .localhost (the web frontend serves under a private one of
 * those, new at every start).
 */
static gboolean
url_is_local(
	const gchar *url
){
	g_autoptr(GUri) uri = NULL;
	const gchar *host;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_strcmp0(g_uri_get_scheme(uri), "http") != 0)
		return FALSE;
	host = g_uri_get_host(uri);
	return host != NULL && (strcmp(host, "127.0.0.1") == 0 || g_str_has_suffix(host, ".localhost"));
}

static const gchar description[] =
	"The page to load is read from $LATTICE_WEB_SHOT_URL (it may hold a token);\n"
	"$LATTICE_WEB_SHOT_NEXT, a path on the same server (\"/?pane=dashboard\"),\n"
	"is loaded after it and captured instead.\n"
	"\n"
	"Examples (always on a private display):\n"
	"  LATTICE_WEB_SHOT_URL='http://NAME.localhost:8765/login?token=...' \\\n"
	"      tools/lattice-headless.sh build/release/lattice-web-shot -o web.png\n"
	"  tools/lattice-headless.sh env LATTICE_WEB_SHOT_URL=\"$url\" \\\n"
	"      build/release/lattice-web-shot -W 1440 -H 900 -o web-wide.png\n";

static const gchar license_text[] =
	"lattice-web-shot - part of lattice\n"
	"Copyright (C) 2026 Zach Podbielniak\n"
	"License: AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>\n";

typedef struct
{
	GMainLoop   *loop;
	gint         status;
	gboolean     shot;
	const gchar *next;   /* a path to load once signed in, or NULL */
	gchar       *origin; /* "http://host:port" of the first URL */
} WebShot;

/* Whether @path is a path on the same server: "/" then no second "/" or scheme. */
static gboolean
path_is_local(
	const gchar *path
){
	return path != NULL && path[0] == '/' && path[1] != '/' && strstr(path, "://") == NULL &&
	       strchr(path, '\\') == NULL;
}

/* The snapshot arrived: write it and stop. */
static void
on_snapshot(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	WebShot *state;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GError) error = NULL;

	state = user_data;
	texture = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), result, &error);
	if (texture == NULL)
		g_printerr("lattice-web-shot: snapshot failed: %s\n", error->message);
	else if (!gdk_texture_save_to_png(texture, opt_output))
		g_printerr("lattice-web-shot: cannot write %s\n", opt_output);
	else
		state->status = EXIT_SUCCESS;
	g_main_loop_quit(state->loop);
}

/* The page settled: take the visible area. */
static gboolean
take_shot(
	gpointer user_data
){
	GtkWidget *view;

	view = user_data;
	webkit_web_view_get_snapshot(WEBKIT_WEB_VIEW(view), WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
	                             NULL, on_snapshot, g_object_get_data(G_OBJECT(view), "web-shot-state"));
	return G_SOURCE_REMOVE;
}

/* Waits for the page after the login redirect, then lets it settle. */
static void
on_load_changed(
	WebKitWebView   *view,
	WebKitLoadEvent  event,
	gpointer         user_data
){
	WebShot *state;
	const gchar *uri;

	state = user_data;
	if (event != WEBKIT_LOAD_FINISHED || state->shot)
		return;
	uri = webkit_web_view_get_uri(view);
	if (uri != NULL && strstr(uri, "/login") != NULL)
		return;
	/* signed in: the page asked for, then that one is captured */
	if (state->next != NULL)
	{
		g_autofree gchar *target = g_strconcat(state->origin, state->next, NULL);

		state->next = NULL;
		webkit_web_view_load_uri(view, target);
		return;
	}
	state->shot = TRUE;
	g_timeout_add(WEB_SHOT_SETTLE_MS, take_shot, view);
}

static gboolean
on_timeout(
	gpointer user_data
){
	WebShot *state;

	state = user_data;
	g_printerr("lattice-web-shot: the page did not load in %d s\n", WEB_SHOT_TIMEOUT_S);
	g_main_loop_quit(state->loop);
	return G_SOURCE_REMOVE;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(WebKitNetworkSession) session = NULL;
	const gchar *url;
	GtkWidget *window;
	GtkWidget *view;
	WebShot state;

	ctx = g_option_context_new("- render the lattice web frontend to a PNG");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx, description);
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("lattice-web-shot: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_license)
	{
		g_print("%s", license_text);
		return EXIT_SUCCESS;
	}
	url = g_getenv("LATTICE_WEB_SHOT_URL");
	if (opt_output == NULL || url == NULL || !url_is_local(url))
	{
		g_printerr("lattice-web-shot: needs -o PATH and $LATTICE_WEB_SHOT_URL on this computer "
		           "(the link lattice printed: http://NAME.localhost:PORT/...)\n");
		return EXIT_FAILURE;
	}
	gtk_init();

	/* nothing is kept: no cookie jar, cache or storage on disk */
	session = webkit_network_session_new_ephemeral();
	view = g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", session, NULL);
	state.loop = g_main_loop_new(NULL, FALSE);
	state.status = EXIT_FAILURE;
	state.shot = FALSE;
	state.next = g_getenv("LATTICE_WEB_SHOT_NEXT");
	if (state.next != NULL && *state.next == '\0')
		state.next = NULL;
	if (state.next != NULL && !path_is_local(state.next))
	{
		g_printerr("lattice-web-shot: $LATTICE_WEB_SHOT_NEXT must be a path on the same server\n");
		return EXIT_FAILURE;
	}
	{
		g_autoptr(GUri) parsed = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

		state.origin = g_strdup_printf("http://%s:%d", g_uri_get_host(parsed), g_uri_get_port(parsed));
	}
	g_object_set_data(G_OBJECT(view), "web-shot-state", &state);
	g_signal_connect(view, "load-changed", G_CALLBACK(on_load_changed), &state);

	window = gtk_window_new();
	gtk_window_set_default_size(GTK_WINDOW(window), opt_width, opt_height);
	gtk_window_set_child(GTK_WINDOW(window), view);
	gtk_window_present(GTK_WINDOW(window));
	webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), url);
	g_timeout_add_seconds(WEB_SHOT_TIMEOUT_S, on_timeout, &state);
	g_main_loop_run(state.loop);

	gtk_window_destroy(GTK_WINDOW(window));
	g_main_loop_unref(state.loop);
	g_free(state.origin);
	return state.status;
}
