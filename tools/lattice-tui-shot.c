/* lattice-tui-shot.c - render a terminal program to a PNG screenshot
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs a command inside a VTE terminal widget (truecolor, a fixed grid of
 * columns and rows), types a scripted sequence of keys into it with pauses,
 * then snapshots the window with its own renderer and writes a PNG.  This is
 * how `make screenshots` produces real images of the ncurses frontend
 * instead of plain-text captures.
 *
 * It opens a window, so it must only ever run on a private display: the
 * Makefile always starts it through tools/lattice-headless.sh.  The child
 * is killed when the shot is taken; nothing outlives the tool.
 *
 * Script syntax (--script): steps separated by `;`.  A step is either
 * `wait:MS` or `keys:TEXT`, where TEXT may use \e (Escape), \r (Enter),
 * \t (Tab), \\ and \; for a literal semicolon.
 */

#include <gtk/gtk.h>
#include <vte/vte.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#define TUI_SHOT_DEFAULT_COLS   (120)
#define TUI_SHOT_DEFAULT_ROWS   (36)
#define TUI_SHOT_START_DELAY_MS (1500)
#define TUI_SHOT_MAX_STEPS      (256)

static gchar     *opt_output = NULL;
static gint       opt_cols = TUI_SHOT_DEFAULT_COLS;
static gint       opt_rows = TUI_SHOT_DEFAULT_ROWS;
static gchar     *opt_script = NULL;
static gchar     *opt_font = NULL;
static gboolean   opt_license = FALSE;
static gchar    **opt_command = NULL;

static GOptionEntry entries[] = {
	{ "output", 'o', 0, G_OPTION_ARG_FILENAME, &opt_output, "PNG file to write", "PATH" },
	{ "cols", 'c', 0, G_OPTION_ARG_INT, &opt_cols, "Terminal width in columns (default 120)", "N" },
	{ "rows", 'r', 0, G_OPTION_ARG_INT, &opt_rows, "Terminal height in rows (default 36)", "N" },
	{ "script", 's', 0, G_OPTION_ARG_STRING, &opt_script, "Key script (see --help)", "STEPS" },
	{ "font", 'f', 0, G_OPTION_ARG_STRING, &opt_font, "Pango font (default \"Monospace 11\")", "FONT" },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ G_OPTION_REMAINING, 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_command, NULL, "-- COMMAND [ARGS...]" },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

static const gchar description[] =
	"Script steps are separated by ';': wait:MS pauses, keys:TEXT types TEXT\n"
	"(\\e Escape, \\r Enter, \\t Tab, \\\\ backslash, \\; semicolon).\n"
	"\n"
	"Examples (always on a private display):\n"
	"  tools/lattice-headless.sh build/release/lattice-tui-shot -o tui.png \\\n"
	"      -- build/release/lattice --demo --backend tui\n"
	"  tools/lattice-headless.sh build/release/lattice-tui-shot -o threads.png \\\n"
	"      -s 'wait:800;keys:T;wait:500' -- build/release/lattice --demo -b tui\n";

/* One parsed script step. */
typedef struct
{
	gboolean  is_wait;
	guint     wait_ms;
	gchar    *keys;
} TuiStep;

typedef struct
{
	GtkApplication *app;
	GtkWidget      *window;
	VteTerminal    *terminal;
	GPid            child;
	GPtrArray      *steps; /* (element-type TuiStep) */
	guint           next;
	gint            status;
} TuiShot;

static void
step_free(
	gpointer data
){
	TuiStep *step;

	step = data;
	g_free(step->keys);
	g_free(step);
}

/*
 * unescape_keys:
 *
 * Expands the script's escapes into the bytes typed into the terminal.
 */
static gchar *
unescape_keys(
	const gchar *text
){
	GString *out;
	const gchar *p;

	out = g_string_new(NULL);
	for (p = text; *p != '\0'; p++)
	{
		if (*p != '\\' || p[1] == '\0')
		{
			g_string_append_c(out, *p);
			continue;
		}
		p++;
		switch (*p)
		{
		case 'e': g_string_append_c(out, '\033'); break;
		case 'r': g_string_append_c(out, '\r'); break;
		case 't': g_string_append_c(out, '\t'); break;
		case ';': g_string_append_c(out, ';'); break;
		default:  g_string_append_c(out, *p); break;
		}
	}
	return g_string_free(out, FALSE);
}

/*
 * parse_script:
 *
 * Splits the script on unescaped ';' into wait/keys steps.  Returns NULL
 * with @error set on a malformed step.
 */
static GPtrArray *
parse_script(
	const gchar  *script,
	GError      **error
){
	GPtrArray *steps;
	GString *current;
	const gchar *p;

	steps = g_ptr_array_new_with_free_func(step_free);
	if (script == NULL)
		return steps;
	current = g_string_new(NULL);
	for (p = script;; p++)
	{
		if (*p == '\\' && p[1] != '\0')
		{
			g_string_append_c(current, *p);
			p++;
			g_string_append_c(current, *p);
			continue;
		}
		if (*p == ';' || *p == '\0')
		{
			TuiStep *step;

			if (current->len > 0)
			{
				step = g_new0(TuiStep, 1);
				if (g_str_has_prefix(current->str, "wait:"))
				{
					step->is_wait = TRUE;
					step->wait_ms = (guint)g_ascii_strtoull(current->str + 5, NULL, 10);
				}
				else if (g_str_has_prefix(current->str, "keys:"))
					step->keys = unescape_keys(current->str + 5);
				else
				{
					g_set_error(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE,
					            "bad script step \"%s\" (want wait:MS or keys:TEXT)", current->str);
					g_free(step);
					g_string_free(current, TRUE);
					g_ptr_array_unref(steps);
					return NULL;
				}
				g_ptr_array_add(steps, step);
				if (steps->len > TUI_SHOT_MAX_STEPS)
				{
					g_set_error_literal(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE, "too many script steps");
					g_string_free(current, TRUE);
					g_ptr_array_unref(steps);
					return NULL;
				}
			}
			g_string_truncate(current, 0);
			if (*p == '\0')
				break;
			continue;
		}
		g_string_append_c(current, *p);
	}
	g_string_free(current, TRUE);
	return steps;
}

/*
 * take_shot:
 *
 * Renders the window through its own GSK renderer and writes the PNG,
 * then ends the program (and with it the child).
 */
static void
take_shot(
	TuiShot *shot
){
	GdkPaintable *paintable;
	GtkSnapshot *snapshot;
	GskRenderNode *node;
	GskRenderer *renderer;
	GdkTexture *texture;
	gint w;
	gint h;

	w = gtk_widget_get_width(shot->window);
	h = gtk_widget_get_height(shot->window);
	paintable = gtk_widget_paintable_new(shot->window);
	snapshot = gtk_snapshot_new();
	gdk_paintable_snapshot(paintable, snapshot, w, h);
	node = gtk_snapshot_free_to_node(snapshot);
	renderer = gtk_native_get_renderer(GTK_NATIVE(shot->window));
	if (node == NULL || renderer == NULL)
	{
		g_printerr("lattice-tui-shot: nothing to render\n");
		shot->status = EXIT_FAILURE;
	}
	else
	{
		texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
		if (!gdk_texture_save_to_png(texture, opt_output))
		{
			g_printerr("lattice-tui-shot: could not write %s\n", opt_output);
			shot->status = EXIT_FAILURE;
		}
		g_object_unref(texture);
	}
	if (node != NULL)
		gsk_render_node_unref(node);
	g_object_unref(paintable);
	if (shot->child > 0)
		kill(shot->child, SIGTERM);
	g_application_quit(G_APPLICATION(shot->app));
}

/*
 * run_next_step:
 *
 * Executes script steps in order (typing keys, pausing), then takes the
 * shot after a short settle so the last redraw is on screen.
 */
static gboolean
run_next_step(
	gpointer user_data
){
	TuiShot *shot;
	TuiStep *step;

	shot = user_data;
	while (shot->next < shot->steps->len)
	{
		step = g_ptr_array_index(shot->steps, shot->next++);
		if (step->is_wait)
		{
			g_timeout_add(step->wait_ms, run_next_step, shot);
			return G_SOURCE_REMOVE;
		}
		vte_terminal_feed_child(shot->terminal, step->keys, (gssize)strlen(step->keys));
	}
	if (shot->next == shot->steps->len)
	{
		shot->next++;
		g_timeout_add(600, run_next_step, shot);
		return G_SOURCE_REMOVE;
	}
	take_shot(shot);
	return G_SOURCE_REMOVE;
}

static void
on_spawned(
	VteTerminal *terminal,
	GPid         pid,
	GError      *error,
	gpointer     user_data
){
	TuiShot *shot;

	(void)terminal;
	shot = user_data;
	if (error != NULL)
	{
		g_printerr("lattice-tui-shot: could not start the command: %s\n", error->message);
		shot->status = EXIT_FAILURE;
		g_application_quit(G_APPLICATION(shot->app));
		return;
	}
	shot->child = pid;
	g_timeout_add(TUI_SHOT_START_DELAY_MS, run_next_step, shot);
}

static void
on_child_exited(
	VteTerminal *terminal,
	gint         status,
	gpointer     user_data
){
	TuiShot *shot;

	(void)terminal;
	shot = user_data;
	shot->child = 0;
	if (shot->next <= shot->steps->len)
	{
		g_printerr("lattice-tui-shot: the command exited (status %d) before the shot\n", status);
		shot->status = EXIT_FAILURE;
		g_application_quit(G_APPLICATION(shot->app));
	}
}

static void
on_activate(
	GApplication *app,
	gpointer      user_data
){
	TuiShot *shot;
	g_autoptr(PangoFontDescription) font = NULL;
	g_auto(GStrv) env = NULL;

	(void)app;
	shot = user_data;
	shot->window = gtk_application_window_new(shot->app);
	gtk_window_set_title(GTK_WINDOW(shot->window), "lattice (terminal)");
	shot->terminal = VTE_TERMINAL(vte_terminal_new());
	font = pango_font_description_from_string(opt_font != NULL ? opt_font : "Monospace 11");
	vte_terminal_set_font(shot->terminal, font);
	vte_terminal_set_size(shot->terminal, opt_cols, opt_rows);
	vte_terminal_set_cursor_blink_mode(shot->terminal, VTE_CURSOR_BLINK_OFF);
	gtk_window_set_child(GTK_WINDOW(shot->window), GTK_WIDGET(shot->terminal));
	gtk_window_set_resizable(GTK_WINDOW(shot->window), FALSE);
	gtk_window_present(GTK_WINDOW(shot->window));

	/* A truecolor xterm, so the TUI installs the theme's exact colours. */
	env = g_get_environ();
	env = g_environ_setenv(env, "TERM", "xterm-256color", TRUE);
	env = g_environ_setenv(env, "COLORTERM", "truecolor", TRUE);
	g_signal_connect(shot->terminal, "child-exited", G_CALLBACK(on_child_exited), shot);
	vte_terminal_spawn_async(shot->terminal, VTE_PTY_DEFAULT, NULL, opt_command, env,
	                         G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, -1, NULL, on_spawned, shot);
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	TuiShot shot;

	ctx = g_option_context_new("-- COMMAND [ARGS...] - render a terminal program to PNG");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx, description);
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("lattice-tui-shot: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_license)
	{
		g_print("lattice-tui-shot - part of lattice\nCopyright (C) 2026 Zach Podbielniak\n"
		        "License: GNU AGPL version 3 or later <https://www.gnu.org/licenses/agpl-3.0.html>\n");
		return EXIT_SUCCESS;
	}
	if (opt_output == NULL || opt_command == NULL || opt_command[0] == NULL)
	{
		g_printerr("lattice-tui-shot: --output and a command are required (see --help)\n");
		return EXIT_FAILURE;
	}
	if (opt_cols < 20 || opt_cols > 400 || opt_rows < 10 || opt_rows > 200)
	{
		g_printerr("lattice-tui-shot: --cols must be 20..400 and --rows 10..200\n");
		return EXIT_FAILURE;
	}

	memset(&shot, 0, sizeof(shot));
	shot.status = EXIT_SUCCESS;
	shot.steps = parse_script(opt_script, &error);
	if (shot.steps == NULL)
	{
		g_printerr("lattice-tui-shot: %s\n", error->message);
		return EXIT_FAILURE;
	}
	shot.app = gtk_application_new("org.lattice.TuiShot", G_APPLICATION_NON_UNIQUE);
	g_signal_connect(shot.app, "activate", G_CALLBACK(on_activate), &shot);
	g_application_run(G_APPLICATION(shot.app), 1, argv);
	g_object_unref(shot.app);
	g_ptr_array_unref(shot.steps);
	return shot.status;
}
