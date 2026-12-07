/* lattice-tui-backend.c - the terminal (ncursesw) frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only, like the GTK backend: it draws what LatticeApp holds
 * and calls liblattice to act.  Colours come from the same LatticeTheme
 * the GTK backend uses, read as RGB: on a terminal that can redefine
 * colours they are installed exactly, elsewhere they are mapped to the
 * nearest entry of the xterm 256-colour cube.
 *
 * Keys: q quit, t next theme (saved to the config), ? help.
 */

#define _XOPEN_SOURCE_EXTENDED 1

#include <lattice.h>
#include <locale.h>
#include <ncurses.h>
#include <wchar.h>
#include <string.h>
#include <unistd.h>

#include "../clients.h"

#define LATTICE_TYPE_TUI_BACKEND (lattice_tui_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE, TUI_BACKEND, LatticeBackend)

/* Colour pairs, one per role. */
enum
{
	PAIR_VIEW = 1,
	PAIR_SIDEBAR,
	PAIR_HEADER,
	PAIR_ACCENT,
	PAIR_DIM,
	PAIR_STATUS,
	PAIR_SUCCESS,
	PAIR_WARNING,
	PAIR_COMPOSER
};

/* First colour slot we redefine, above the 16 the user's terminal owns. */
#define COLOR_BASE (16)

struct _LatticeTuiBackend
{
	LatticeBackend  parent_instance;

	LatticeApp     *app;
	gchar          *status;  /* transient status-line message */
	gboolean        help;
};

G_DEFINE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE_TYPE_BACKEND)

/* ── colours ─────────────────────────────────────────────────────────── */

/*
 * nearest_256:
 *
 * Maps an RGB colour to the closest xterm-256 cube or grey-ramp index.
 */
static gshort
nearest_256(
	guint8 r,
	guint8 g,
	guint8 b
){
	static const guint8 steps[6] = { 0, 95, 135, 175, 215, 255 };
	gint ri;
	gint gi;
	gint bi;
	gint grey;
	gint grey_level;
	glong cube_d;
	glong grey_d;

	ri = (r < 48) ? 0 : (r < 115) ? 1 : (r - 35) / 40;
	gi = (g < 48) ? 0 : (g < 115) ? 1 : (g - 35) / 40;
	bi = (b < 48) ? 0 : (b < 115) ? 1 : (b - 35) / 40;
	cube_d = (glong)(r - steps[ri]) * (r - steps[ri]) + (glong)(g - steps[gi]) * (g - steps[gi]) +
	         (glong)(b - steps[bi]) * (b - steps[bi]);
	grey = (r + g + b) / 3;
	grey_level = (grey > 238) ? 23 : (grey < 8) ? 0 : (grey - 8) / 10;
	grey = 8 + grey_level * 10;
	grey_d = (glong)(r - grey) * (r - grey) + (glong)(g - grey) * (g - grey) + (glong)(b - grey) * (b - grey);
	if (grey_d < cube_d)
		return (gshort)(232 + grey_level);
	return (gshort)(16 + 36 * ri + 6 * gi + bi);
}

/*
 * theme_color:
 *
 * Returns a curses colour number for theme colour @name, installing the
 * exact RGB in slot @slot when the terminal allows redefinition.
 */
static gshort
theme_color(
	LatticeTheme *theme,
	const gchar  *name,
	gshort        slot
){
	guint8 r;
	guint8 g;
	guint8 b;

	if (!lattice_theme_get_rgb(theme, name, &r, &g, &b))
		return -1;
	if (can_change_color() && COLORS > COLOR_BASE + 16)
	{
		init_color(slot, (gshort)(r * 1000 / 255), (gshort)(g * 1000 / 255), (gshort)(b * 1000 / 255));
		return slot;
	}
	if (COLORS >= 256)
		return nearest_256(r, g, b);
	return -1;
}

static void
apply_theme(
	LatticeTuiBackend *self
){
	LatticeTheme *t;
	gshort view_bg;
	gshort view_fg;
	gshort side_bg;
	gshort head_bg;
	gshort accent;
	gshort dim;
	gshort success;
	gshort warning;
	gshort card;

	if (!has_colors())
		return;
	t = lattice_app_get_theme(self->app);
	view_bg = theme_color(t, "view_bg_color", COLOR_BASE + 0);
	view_fg = theme_color(t, "view_fg_color", COLOR_BASE + 1);
	side_bg = theme_color(t, "sidebar_bg_color", COLOR_BASE + 2);
	head_bg = theme_color(t, "headerbar_bg_color", COLOR_BASE + 3);
	accent = theme_color(t, "accent_color", COLOR_BASE + 4);
	dim = theme_color(t, "lattice_dim_fg", COLOR_BASE + 5);
	success = theme_color(t, "success_color", COLOR_BASE + 6);
	warning = theme_color(t, "warning_color", COLOR_BASE + 7);
	card = theme_color(t, "card_bg_color", COLOR_BASE + 8);

	init_pair(PAIR_VIEW, view_fg, view_bg);
	init_pair(PAIR_SIDEBAR, view_fg, side_bg);
	init_pair(PAIR_HEADER, view_fg, head_bg);
	init_pair(PAIR_ACCENT, accent, view_bg);
	init_pair(PAIR_DIM, dim, view_bg);
	init_pair(PAIR_STATUS, view_fg, head_bg);
	init_pair(PAIR_SUCCESS, success, view_bg);
	init_pair(PAIR_WARNING, warning, view_bg);
	init_pair(PAIR_COMPOSER, view_fg, card);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
fill_rect(
	gint   y,
	gint   x,
	gint   h,
	gint   w,
	gshort pair
){
	gint row;

	attron(COLOR_PAIR(pair));
	for (row = y; row < y + h; row++)
		mvhline(row, x, ' ', w);
	attroff(COLOR_PAIR(pair));
}

static void
put_centered(
	gint         y,
	gint         x,
	gint         w,
	const gchar *text,
	gshort       pair,
	attr_t       attr
){
	glong len;
	gint col;

	len = g_utf8_strlen(text, -1);
	col = x + (w > len ? (w - (gint)len) / 2 : 0);
	attron(COLOR_PAIR(pair) | attr);
	mvaddnstr(y, col, text, w);
	attroff(COLOR_PAIR(pair) | attr);
}

static void
draw(
	LatticeTuiBackend *self
){
	LatticeConfig *config;
	LatticeTheme *theme;
	gint rows;
	gint cols;
	gint side_w;
	gint main_x;
	gint main_w;
	gint mid;
	g_autofree gchar *themeline = NULL;
	g_autofree gchar *status = NULL;

	config = lattice_app_get_config(self->app);
	theme = lattice_app_get_theme(self->app);
	getmaxyx(stdscr, rows, cols);
	side_w = (gint)lattice_config_get_int(config, "ui.tui.room_list_width");
	if (side_w > cols / 2)
		side_w = cols / 2;
	main_x = side_w + 1;
	main_w = cols - main_x;

	erase();
	fill_rect(0, 0, rows, cols, PAIR_VIEW);

	/* Room list. */
	fill_rect(0, 0, rows - 1, side_w, PAIR_SIDEBAR);
	attron(COLOR_PAIR(PAIR_SIDEBAR) | A_BOLD);
	mvaddstr(0, 1, "lattice");
	attroff(A_BOLD);
	mvaddstr(2, 1, "\xe2\x8c\x95 Search rooms");
	attroff(COLOR_PAIR(PAIR_SIDEBAR));
	attron(COLOR_PAIR(PAIR_SIDEBAR) | A_DIM);
	mvaddstr(4, 1, "No rooms yet");
	mvaddstr(5, 1, "Sign in to see chats");
	attroff(COLOR_PAIR(PAIR_SIDEBAR) | A_DIM);
	{
		/*
		 * A real U+2502 rather than ACS_VLINE: the ACS fallback prints as
		 * "x" in terminals or multiplexers that do not map the alternate
		 * character set, and lattice always runs in a UTF-8 locale.
		 */
		cchar_t bar;
		gint row;

		setcchar(&bar, L"\x2502", A_NORMAL, PAIR_DIM, NULL);
		for (row = 0; row < rows - 1; row++)
			mvadd_wch(row, side_w, &bar);
	}

	/* Header. */
	fill_rect(0, main_x, 1, main_w, PAIR_HEADER);

	/* Welcome. */
	mid = (rows - 4) / 2;
	put_centered(mid - 3, main_x, main_w, "Welcome to lattice", PAIR_ACCENT, A_BOLD);
	put_centered(mid - 1, main_x, main_w, "End-to-end encrypted Matrix chat", PAIR_VIEW, 0);
	themeline = g_strdup_printf("Theme: %s \xc2\xb7 lattice %s", lattice_theme_get_label(theme),
	                            lattice_get_version());
	put_centered(mid, main_x, main_w, themeline, PAIR_DIM, 0);
	put_centered(mid + 2, main_x, main_w, "[ Sign in ]", PAIR_ACCENT, A_REVERSE);
	put_centered(mid + 4, main_x, main_w, "Your keys never leave this device unencrypted.", PAIR_SUCCESS, 0);

	if (self->help)
	{
		put_centered(mid + 6, main_x, main_w, "q quit   t next theme   ? toggle help", PAIR_DIM, 0);
		put_centered(mid + 7, main_x, main_w, "Settings are saved to your config with its comments kept.", PAIR_DIM, 0);
	}

	/* Composer. */
	fill_rect(rows - 3, main_x + 1, 1, main_w - 2, PAIR_COMPOSER);
	attron(COLOR_PAIR(PAIR_COMPOSER) | A_DIM);
	mvaddnstr(rows - 3, main_x + 2, "Sign in to send messages", main_w - 4);
	attroff(COLOR_PAIR(PAIR_COMPOSER) | A_DIM);

	/* Status line. */
	fill_rect(rows - 1, 0, 1, cols, PAIR_STATUS);
	status = g_strdup_printf(" %s \xe2\x94\x82 q quit \xc2\xb7 t theme \xc2\xb7 ? help",
	                         self->status != NULL ? self->status : "offline");
	attron(COLOR_PAIR(PAIR_STATUS));
	mvaddnstr(rows - 1, 0, status, cols);
	attroff(COLOR_PAIR(PAIR_STATUS));
	refresh();
}

/*
 * next_theme:
 *
 * Cycles to the next theme through liblattice, which validates it, stores
 * `ui.theme` and saves the config preserving its comments.
 */
static void
next_theme(
	LatticeTuiBackend *self
){
	g_autoptr(GListModel) themes = NULL;
	g_autoptr(LatticeTheme) chosen = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *current;
	guint n;
	guint i;
	guint next;

	themes = lattice_app_list_themes(self->app);
	n = g_list_model_get_n_items(themes);
	current = lattice_theme_get_nick(lattice_app_get_theme(self->app));
	next = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), current) == 0)
			next = (i + 1) % n;
	}
	chosen = g_list_model_get_item(themes, next);
	g_free(self->status);
	if (lattice_app_set_theme(self->app, lattice_theme_get_nick(chosen), &error))
		self->status = g_strdup_printf("theme: %s (saved)", lattice_theme_get_label(chosen));
	else
		self->status = g_strdup(error->message);
	apply_theme(self);
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
tui_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "tui";
}

static const gchar *
tui_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "terminal frontend (ncursesw)";
}

static gboolean
tui_is_available(
	LatticeBackend  *backend,
	GError         **error
){
	const gchar *term;

	(void)backend;
	term = g_getenv("TERM");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "stdin/stdout is not a terminal");
		return FALSE;
	}
	if (term == NULL || *term == '\0' || strcmp(term, "dumb") == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "TERM is unset or dumb");
		return FALSE;
	}
	return TRUE;
}

static gint
tui_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeTuiBackend *self;
	gboolean running;

	(void)argc;
	(void)argv;
	self = LATTICE_TUI_BACKEND(backend);
	self->app = app;

	setlocale(LC_ALL, "");
	initscr();
	raw();
	noecho();
	keypad(stdscr, TRUE);
	curs_set(0);
	if (has_colors())
	{
		start_color();
		use_default_colors();
	}
	apply_theme(self);

	running = TRUE;
	while (running)
	{
		gint ch;

		draw(self);
		ch = getch();
		switch (ch)
		{
		case 'q':
		case 3: /* Ctrl+C in raw mode */
			running = FALSE;
			break;
		case 't':
			next_theme(self);
			break;
		case '?':
			self->help = !self->help;
			break;
		default:
			break;
		}
	}
	endwin();
	self->app = NULL;
	return 0;
}

static void
lattice_tui_backend_finalize(
	GObject *object
){
	g_free(LATTICE_TUI_BACKEND(object)->status);
	G_OBJECT_CLASS(lattice_tui_backend_parent_class)->finalize(object);
}

static void
lattice_tui_backend_class_init(
	LatticeTuiBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_tui_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = tui_get_name;
	backend_class->get_description = tui_get_description;
	backend_class->is_available = tui_is_available;
	backend_class->run = tui_run;
}

static void
lattice_tui_backend_init(
	LatticeTuiBackend *self
){
	self->help = TRUE;
}

/**
 * lattice_tui_backend_new:
 *
 * Returns: (transfer full): the terminal frontend
 */
LatticeBackend *
lattice_tui_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_TUI_BACKEND, NULL);
}
