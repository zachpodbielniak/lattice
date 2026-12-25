/* lattice-lrg-script.c - headless runs driven by a script
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * make lrg-smoke, lrg-drive and lrg-screenshots run the real window on a
 * private display and act on it through LATTICE_GUI_SMOKE_KEYS: words with
 * a space between them, done one after the other once the window settled.
 *
 *   C-x, RET, M-x ...  a key, by its key map name
 *   type:some_text     typed into what has the focus ('_' is a space)
 *   SERVER USER PASSWORD   the same, from LATTICE_GUI_SMOKE_SERVER, _USER
 *                      and _PASSWORD; never printed
 *   press:Return       a key given to the focused widget (Return, Tab,
 *                      Escape, All for Ctrl+A)
 *   click:X,Y          the left button, in window pixels
 *   rclick:X,Y         the right button
 *   drag:X,Y,X2,Y2     the left button held from one place to the other
 *   hover:X,Y          the pointer rests there
 *   wheel:X,Y,N        the wheel over a place, N notches (up is positive)
 *   text:WORD          put into the composer; SEND sends it
 *   wait:MS            time passes
 *   await:COND         waits until COND holds; 30 seconds, then it fails
 *   expect:COND        fails unless COND holds now
 *
 * COND is one of page=NAME, fields=N (entries on that page),
 * choices=N (ways to sign in, at least), room=ID (empty for none), rooms=N and rows=N (at least N), message=WORD, sent=WORD (it is on
 * the server), draft=TEXT, scene=NAME, background=EFFECT, scale=N,
 * prompt=TEXT and matches=N (at least),
 * open=menu|viewer|picker|none, form=NAME (none without one), row=ID (a row of it), panes=N, side=N (how wide the room list is, at least), tip=WORD (what the pointer rests on), drag=none|some, size=WxH (the window), maximized=yes|no, bar=yes|no (a title bar of its own), newest=yes|no (the conversation shows its end), call=joined|none, film=playing|paused (some video), playing=yes|no (a moving picture is on
 * screen), files=N, locked=yes|no, and thread=yes|no.  A failure is printed and makes the exit status 1.
 *
 * With the picture comes "lrg-picture: N colours": how many different ones
 * a coarse look at it finds.  A window that lost its interface has a few.
 *
 * What is typed and clicked goes in as the frame's input, so it takes the
 * way a person's takes.  Nothing here runs without LATTICE_SCREENSHOT.
 */

#include "lattice-lrg-private.h"

#include <raylib.h>
#include <stdio.h>
#include <string.h>

/* How long await: waits, and the pause after a word */
#define AWAIT_US (30 * G_USEC_PER_SEC)
#define WORD_US  (60000)

/* Over how many frames the pointer goes from one end of a drag to the other */
#define DRAG_FRAMES (10)

/* Every how many pixels the picture is looked at for its colours */
#define LOOK_STEP (8)

/* Reads the script; the picture's path is what turns it on. */
void
lattice_lrg_script_start(
	LatticeLrgBackend *self
){
	const gchar *keys = g_getenv("LATTICE_GUI_SMOKE_KEYS");

	self->shot_path = g_strdup(g_getenv("LATTICE_SCREENSHOT"));
	self->script_failed = FALSE;
	if (self->shot_path != NULL && keys != NULL)
		self->smoke_keys = g_strsplit(keys, " ", -1);
}

void
lattice_lrg_script_stop(
	LatticeLrgBackend *self
){
	g_clear_pointer(&self->shot_path, g_free);
	g_clear_pointer(&self->smoke_keys, g_strfreev);
	lattice_secret_free(g_steal_pointer(&self->script_text));
	g_clear_pointer(&self->script_frames, g_array_unref);
	self->smoke_next = 0;
}

static gint
compare_seconds(
	gconstpointer a,
	gconstpointer b
){
	gdouble x = *(const gdouble *)a;
	gdouble y = *(const gdouble *)b;

	return x < y ? -1 : x > y;
}

/* How long a frame took to draw and hand over, for the summary at the end. */
void
lattice_lrg_script_frame(
	LatticeLrgBackend *self,
	gdouble            seconds
){
	if (self->shot_path == NULL)
		return;
	if (self->script_frames == NULL)
		self->script_frames = g_array_new(FALSE, FALSE, sizeof(gdouble));
	g_array_append_val(self->script_frames, seconds);
	if (!self->quit)
		return;
	g_array_sort(self->script_frames, compare_seconds);
	g_print("lrg-frames: %u, median %.1f ms, slowest tenth from %.1f ms\n", self->script_frames->len,
	        g_array_index(self->script_frames, gdouble, self->script_frames->len / 2) * 1000.0,
	        g_array_index(self->script_frames, gdouble, self->script_frames->len * 9 / 10) * 1000.0);
}

/* ── what holds ───────────────────────────────────────────────────────── */

/* A row whose text contains @word; with @sent, one the server has. */
static gboolean
has_message(
	LatticeLrgBackend *self,
	const gchar       *word,
	gboolean           sent
){
	guint n = self->pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), i);
		const gchar *body = lattice_timeline_item_get_body(item);

		if (body != NULL && strstr(body, word) != NULL &&
		    (!sent || lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT))
			return TRUE;
	}
	return FALSE;
}

static gboolean
at_least(
	guint        n,
	const gchar *wanted
){
	return n >= (guint)g_ascii_strtoull(wanted, NULL, 10);
}

/* Whether @condition ("name=value") holds in the window as it is. */
static gboolean
holds(
	LatticeLrgBackend *self,
	const gchar       *condition
){
	static const gchar *pages[] = { "none", "lock", "login", "passphrase", "confirm", "text", "pin" };
	const gchar *value = strchr(condition, '=');
	g_autofree gchar *name = NULL;

	if (value == NULL)
		return FALSE;
	name = g_strndup(condition, (gsize)(value - condition));
	value++;
	if (strcmp(name, "page") == 0)
		return (guint)self->page < G_N_ELEMENTS(pages) && strcmp(pages[self->page], value) == 0;
	if (strcmp(name, "fields") == 0)
		return lattice_lrg_dialog_n_fields(self) == (guint)g_ascii_strtoull(value, NULL, 10);
	if (strcmp(name, "choices") == 0)
		return at_least(lattice_lrg_dialog_n_choices(self), value);
	if (strcmp(name, "room") == 0)
		return strcmp(self->pane->room_id != NULL ? self->pane->room_id : "", value) == 0;
	if (strcmp(name, "thread") == 0)
		return (self->pane->thread_root != NULL) == (strcmp(value, "yes") == 0);
	if (strcmp(name, "open") == 0)
		return strcmp(lattice_lrg_menu_is_open(self) ? "menu" : lattice_lrg_picker_is_open(self) ? "picker"
		              : lattice_lrg_viewer_is_open(self) ? "viewer" : "none", value) == 0;
	if (strcmp(name, "form") == 0)
		return strcmp(lattice_lrg_form_is_open(self) ? lattice_lrg_form_top(self)->funcs->name : "none", value) == 0;
	if (strcmp(name, "row") == 0)
		return lattice_lrg_form_is_open(self) && lattice_lrg_form_find(lattice_lrg_form_top(self)->rows, value) != NULL;
	if (strcmp(name, "call") == 0)
		return (lattice_app_get_active_call(self->app) != NULL &&
		        lattice_call_get_state(lattice_app_get_active_call(self->app)) == LATTICE_CALL_STATE_CONNECTED) == (strcmp(value, "joined") == 0);
	if (strcmp(name, "film") == 0)
		return lattice_lrg_video_any(self, value);
	if (strcmp(name, "panes") == 0)
		return self->panes->len == (guint)g_ascii_strtoull(value, NULL, 10);
	if (strcmp(name, "side") == 0)
		return at_least((guint)lrg_widget_get_width(LRG_WIDGET(self->side)), value);
	if (strcmp(name, "info") == 0)
		return lattice_lrg_info_is_shown(self) == (strcmp(value, "yes") == 0);
	if (strcmp(name, "tip") == 0)
		return g_strcmp0(self->tip != NULL ? self->tip : "none", value) == 0;
	if (strcmp(name, "size") == 0)
	{
		g_autofree gchar *size = g_strdup_printf("%dx%d", GetScreenWidth(), GetScreenHeight());

		return strcmp(size, value) == 0;
	}
	if (strcmp(name, "maximized") == 0)
		return IsWindowMaximized() == (strcmp(value, "yes") == 0);
	if (strcmp(name, "bar") == 0)
		return self->frame_bar == (strcmp(value, "yes") == 0);
	if (strcmp(name, "drag") == 0)
		return (self->dragging == LATTICE_LRG_DRAG_NOTHING) == (strcmp(value, "none") == 0);
	if (strcmp(name, "newest") == 0)
		return lrg_flow_list_get_at_end(self->pane->timeline_list) == (strcmp(value, "yes") == 0);
	if (strcmp(name, "playing") == 0)
		return (self->frame_due != 0) == (strcmp(value, "yes") == 0);
	if (strcmp(name, "files") == 0)
		return lattice_lrg_attach_count(self->pane) == (guint)g_ascii_strtoull(value, NULL, 10);
	if (strcmp(name, "locked") == 0)
		return lattice_lrg_is_locked(self) == (strcmp(value, "yes") == 0);
	if (strcmp(name, "rooms") == 0)
		return at_least(self->rooms != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->rooms)) : 0, value);
	if (strcmp(name, "rows") == 0)
		return at_least(self->pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)) : 0, value);
	if (strcmp(name, "message") == 0)
		return has_message(self, value, FALSE);
	if (strcmp(name, "sent") == 0)
		return has_message(self, value, TRUE);
	if (strcmp(name, "draft") == 0)
	{
		g_autofree gchar *draft = g_strdup(lrg_text_area_get_text(self->pane->entry));

		return g_strcmp0(draft != NULL ? g_strdelimit(draft, " ", '_') : "", value) == 0;
	}
	if (strcmp(name, "scene") == 0)
		return g_strcmp0(lattice_scene_get_nick(self->scene), value) == 0;
	if (strcmp(name, "background") == 0)
	{
		const gchar *effect = lrg_paint_effect_get_name(self->background);

		return g_strcmp0(effect, value) == 0;
	}
	if (strcmp(name, "scale") == 0)
		return strcmp(lattice_scene_get_text(self->scene, "background.scale"), value) == 0;
	if (strcmp(name, "prompt") == 0)
	{
		g_autofree gchar *prompt = g_strdup(lattice_minibuffer_get_prompt(self->minibuffer));

		return lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT &&
		       g_strcmp0(prompt != NULL ? g_strdelimit(prompt, " ", '_') : NULL, value) == 0;
	}
	if (strcmp(name, "matches") == 0)
		return at_least(lattice_minibuffer_get_n_matches(self->minibuffer), value);
	return FALSE;
}

/* ── the frame's input ────────────────────────────────────────────────── */

/* Queues @text to be typed, some of it each frame. */
static void
type_text(
	LatticeLrgBackend *self,
	const gchar       *text
){
	lattice_secret_free(self->script_text);
	self->script_text = g_strdup(text != NULL ? text : "");
	self->script_offset = 0;
}

/*
 * lattice_lrg_script_input:
 *
 * Adds what the script types and clicks to the frame's input.
 */
void
lattice_lrg_script_input(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
){
	if (self->shot_path == NULL || self->smoke_keys == NULL)
		return;
	/* the pointer stays where the script left it: a headless one has none,
	 * unless tests/gi/real-input.py moves a real one */
	if (self->script_x != 0.0f || self->script_y != 0.0f)
	{
		input->pointer_x = self->script_x;
		input->pointer_y = self->script_y;
	}
	if (self->script_button == 1)
	{
		input->buttons_pressed = input->buttons_down = LRG_CANVAS_BUTTON_MASK(self->script_right ? GRL_MOUSE_BUTTON_RIGHT : GRL_MOUSE_BUTTON_LEFT);
		self->script_button = self->script_drags ? 2 + DRAG_FRAMES : 2;
	}
	else if (self->script_button > 2)
	{
		gfloat left = (gfloat)(self->script_button - 2);

		self->script_x += (self->script_to_x - self->script_x) / left;
		self->script_y += (self->script_to_y - self->script_y) / left;
		input->pointer_x = self->script_x;
		input->pointer_y = self->script_y;
		input->buttons_down = LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT);
		self->script_button--;
	}
	else if (self->script_button == 2)
	{
		input->buttons_released = LRG_CANVAS_BUTTON_MASK(self->script_right ? GRL_MOUSE_BUTTON_RIGHT : GRL_MOUSE_BUTTON_LEFT);
		self->script_right = self->script_drags = FALSE;
		self->script_button = 0;
	}
	input->wheel_y += self->script_wheel;
	self->script_wheel = 0.0f;
	if (self->script_key != 0)
	{
		if (self->script_key == GRL_KEY_A)
			input->modifiers |= LRG_INPUT_MODIFIER_CTRL;
		input->keys[0] = (GrlKey)self->script_key;
		input->n_keys = 1;
		self->script_key = 0;
	}
	while (self->script_text != NULL && self->script_text[self->script_offset] != '\0' &&
	       input->n_chars < LRG_CANVAS_INPUT_MAX_KEYS)
	{
		const gchar *at = self->script_text + self->script_offset;

		input->chars[input->n_chars++] = g_utf8_get_char(at);
		self->script_offset += (gsize)(g_utf8_next_char(at) - at);
	}
}

/* Whether everything asked for has gone in. */
static gboolean
input_done(
	LatticeLrgBackend *self
){
	return self->script_button == 0 && self->script_key == 0 &&
	       (self->script_text == NULL || self->script_text[self->script_offset] == '\0');
}

/* ── the words ────────────────────────────────────────────────────────── */

static void
fail(
	LatticeLrgBackend *self,
	const gchar       *word
){
	g_printerr("lrg-smoke: failed: %s (page %d, room %s)\n", word, (int)self->page,
	           self->pane->room_id != NULL ? self->pane->room_id : "none");
	self->script_failed = TRUE;
	/* the picture shows what there was instead */
	while (self->smoke_keys[self->smoke_next] != NULL)
		self->smoke_next++;
}

/* press:NAME, for what the key maps do not see. */
static gint
key_by_name(
	const gchar *name
){
	static const struct
	{
		const gchar *name;
		GrlKey       key;
	} keys[] = {
		{ "Return", GRL_KEY_ENTER }, { "Tab", GRL_KEY_TAB }, { "Escape", GRL_KEY_ESCAPE }, { "All", GRL_KEY_A }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(keys); i++)
		if (strcmp(name, keys[i].name) == 0)
			return (gint)keys[i].key;
	return 0;
}

/* Does one word.  Returns the pause after it, or -1 to do it again. */
static gint64
run_word(
	LatticeLrgBackend *self,
	const gchar       *word,
	gint64             now
){
	gint x = 0;
	gint y = 0;
	gint n = 0;
	gint to_x = 0;
	gint to_y = 0;

	if (*word == '\0')
		return 0;
	if (g_str_has_prefix(word, "wait:"))
		return CLAMP(g_ascii_strtoll(word + 5, NULL, 10), 1, 60000) * 1000;
	if (g_str_has_prefix(word, "await:"))
	{
		if (holds(self, word + 6))
		{
			self->script_deadline = 0;
			g_print("lrg-smoke: %s\n", word + 6);
			return WORD_US;
		}
		if (self->script_deadline == 0)
			self->script_deadline = now + AWAIT_US;
		if (now < self->script_deadline)
			return -1;
		fail(self, word);
		return 0;
	}
	if (g_str_has_prefix(word, "expect:"))
	{
		if (holds(self, word + 7))
			g_print("lrg-smoke: %s\n", word + 7);
		else
			fail(self, word);
		return 0;
	}
	if (g_str_has_prefix(word, "type:"))
	{
		g_autofree gchar *text = g_strdelimit(g_strdup(word + 5), "_", ' ');

		type_text(self, text);
	}
	else if (strcmp(word, "SERVER") == 0)
		type_text(self, g_getenv("LATTICE_GUI_SMOKE_SERVER"));
	else if (strcmp(word, "USER") == 0)
		type_text(self, g_getenv("LATTICE_GUI_SMOKE_USER"));
	else if (strcmp(word, "PASSWORD") == 0)
		type_text(self, g_getenv("LATTICE_GUI_SMOKE_PASSWORD"));
	else if (g_str_has_prefix(word, "press:") && key_by_name(word + 6) != 0)
		self->script_key = key_by_name(word + 6);
	else if (sscanf(word, "click:%d,%d", &x, &y) == 2)
	{
		self->script_x = (gfloat)x;
		self->script_y = (gfloat)y;
		self->script_button = 1;
	}
	else if (sscanf(word, "rclick:%d,%d", &x, &y) == 2)
	{
		self->script_x = (gfloat)x;
		self->script_y = (gfloat)y;
		self->script_button = 1;
		self->script_right = TRUE;
	}
	else if (sscanf(word, "drag:%d,%d,%d,%d", &x, &y, &to_x, &to_y) == 4)
	{
		self->script_x = (gfloat)x;
		self->script_y = (gfloat)y;
		self->script_to_x = (gfloat)to_x;
		self->script_to_y = (gfloat)to_y;
		self->script_button = 1;
		self->script_drags = TRUE;
	}
	else if (sscanf(word, "hover:%d,%d", &x, &y) == 2)
	{
		self->script_x = (gfloat)x;
		self->script_y = (gfloat)y;
	}
	else if (sscanf(word, "wheel:%d,%d,%d", &x, &y, &n) == 3)
	{
		self->script_x = (gfloat)x;
		self->script_y = (gfloat)y;
		self->script_wheel = (gfloat)n;
	}
	else if (g_str_has_prefix(word, "text:"))
		lrg_text_area_insert(self->pane->entry, word + 5);
	else if (strcmp(word, "SEND") == 0)
		lattice_lrg_composer_send(self->pane);
	else if (!lattice_lrg_keys_feed(self, word))
		fail(self, word);
	return WORD_US;
}

/* Different colours in @shot, looked at every few pixels. */
static guint
count_colours(
	Image shot
){
	g_autoptr(GHashTable) seen = g_hash_table_new(NULL, NULL);
	gint x;
	gint y;

	for (y = 0; y < shot.height; y += LOOK_STEP)
		for (x = 0; x < shot.width; x += LOOK_STEP)
			g_hash_table_add(seen, GUINT_TO_POINTER((guint)ColorToInt(GetImageColor(shot, x, y))));
	return g_hash_table_size(seen);
}

/*
 * lattice_lrg_script_step:
 *
 * After each frame: the next word when the one before is done, and the
 * picture LATTICE_SCREENSHOT_WAIT_MS after the last; then the end.
 */
void
lattice_lrg_script_step(
	LatticeLrgBackend *self
){
	const gchar *wait = g_getenv("LATTICE_SCREENSHOT_WAIT_MS");
	gint64 settle = CLAMP(wait != NULL ? g_ascii_strtoll(wait, NULL, 10) : 1500, 100, 120000) * 1000;
	gint64 now = g_get_monotonic_time();
	Image shot;

	if (self->shot_path == NULL)
		return;
	if (self->shot_at == 0)
		self->shot_at = now + settle;
	if (now < self->shot_at || !input_done(self))
		return;
	if (self->smoke_keys != NULL && self->smoke_keys[self->smoke_next] != NULL)
	{
		guint word = self->smoke_next++;
		gint64 pause = run_word(self, self->smoke_keys[word], now);

		if (pause < 0)
			self->smoke_next = word;
		self->shot_at = now + MAX(pause, 0) + (self->smoke_keys[self->smoke_next] == NULL ? settle : 0);
		return;
	}
	shot = LoadImageFromScreen();
	g_print("lrg-picture: %u colours\n", count_colours(shot));
	if (!ExportImage(shot, self->shot_path))
	{
		g_printerr("lattice: cannot write %s\n", self->shot_path);
		self->script_failed = TRUE;
	}
	UnloadImage(shot);
	self->quit = TRUE;
}
