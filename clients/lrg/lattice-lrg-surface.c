/* lattice-lrg-surface.c - the window, its input and the frame loop
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The only file that knows there is a window.  It gives the canvas a size,
 * input and frames; a 3D or VR surface would do the same from elsewhere.
 *
 * The loop is GLib's as much as the screen's.  When nothing moves it sleeps
 * in the main context, which also watches the window system's connection:
 * a key press wakes it at once and an idle window costs nothing.  Three
 * speeds: the display's rate while something is touched or animating;
 * lrg.background_fps while only the background drifts (a third of it
 * without the focus); asleep otherwise.
 *
 * The buffer swap never waits for the display (no vsync flag): on Wayland
 * it would block for as long as the window is on another workspace, and
 * with it the sync loop.  The pace is kept here instead.
 */

#include "lattice-lrg-private.h"

#include <glib-unix.h>
#include <math.h>
#include <raylib.h>
#include <rlgl.h>
#include <string.h>

/* Main-context callbacks run before a frame at most */
#define DISPATCH_LIMIT (64)

/* Longest sleep: the clock in the corner and expiring messages */
#define IDLE_MS (500)

/* From GLFW, which raylib carries; its header is not ours to include */
extern int   glfwGetPlatform(void);
extern void  glfwInitHint(int hint, int value);
extern void *glfwGetWaylandDisplay(void);
extern int   wl_display_get_fd(void *display);
extern void *glfwGetX11Display(void);
extern int   XConnectionNumber(void *display);
#define PLATFORM_WAYLAND (0x00060003)
#define PLATFORM_X11     (0x00060004)
#define HINT_LIBDECOR    (0x00053001)
#define DISABLE_LIBDECOR (0x00038002)

typedef struct
{
	LatticeLrgBackend *self;
	GMainContext      *context;
	guint              fd_source;
	guint              signals[2];
	gboolean           event;          /* the window system has something */
	gboolean           polled;         /* EndDrawing() took events that are not looked at yet */
	gboolean           looked;         /* the focus was asked for once */
	gdouble            frame_time;     /* seconds between frames at full rate */
	gdouble            last_frame;
	gdouble            settle_until;   /* stay at full rate a moment after input */
	gfloat             last_x;
	gfloat             last_y;
	guint              held;           /* the buttons the canvas knows to be down */
	gint               last_w;
	gint               last_h;
	LrgInputMethod    *method;
} Loop;

/* Something changed: draw soon. */
void
lattice_lrg_wake(
	LatticeLrgBackend *self
){
	self->dirty = TRUE;
	g_main_context_wakeup(NULL);
}

static gboolean
on_window_event(
	gint         fd,
	GIOCondition condition,
	gpointer     user_data
){
	(void)fd;
	(void)condition;
	((Loop *)user_data)->event = TRUE;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_signal(
	gpointer user_data
){
	((Loop *)user_data)->self->quit = TRUE;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_timeout(
	gpointer user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Whether something changed that somebody could see.  A call's pictures ask
 * for frames in the tray too; there the slow beat is enough. */
static gboolean
wants_frame(
	LatticeLrgBackend *self
){
	return self->dirty && !self->hidden && !IsWindowMinimized();
}

/* Sleeps in the main context for @ms, or until anything happens. */
static void
sleep_in_context(
	Loop *loop,
	guint ms
){
	gboolean done = FALSE;
	guint id = g_timeout_add_full(G_PRIORITY_HIGH, ms, on_timeout, &done, NULL);

	while (!done && !loop->event && !wants_frame(loop->self) && !loop->self->quit)
		g_main_context_iteration(loop->context, TRUE);
	if (!done)
		g_source_remove(id);
}

/* Watches the connection to the compositor or the X server. */
static void
watch_window_system(
	Loop *loop
){
	gint platform = glfwGetPlatform();
	gint fd = -1;

	if (platform == PLATFORM_WAYLAND && glfwGetWaylandDisplay() != NULL)
		fd = wl_display_get_fd(glfwGetWaylandDisplay());
	else if (platform == PLATFORM_X11 && glfwGetX11Display() != NULL)
		fd = XConnectionNumber(glfwGetX11Display());
	if (fd >= 0)
		loop->fd_source = g_unix_fd_add(fd, G_IO_IN, on_window_event, loop);
}

/* ── input ────────────────────────────────────────────────────────────── */

static gboolean
modifier(
	const LrgCanvasInputEvent *event,
	LrgInputModifiers          which
){
	return (event->modifiers & which) != 0;
}

/* What the key maps call an event, or NULL for one they do not see: a key
 * whose character comes by itself, a release, a modifier. */
static gchar *
event_name(
	LatticeLrgBackend         *self,
	const LrgCanvasInputEvent *event
){
	if (event->type == LRG_CANVAS_INPUT_EVENT_CHAR)
		return lattice_lrg_char_name(event->codepoint, FALSE);
	if (event->type != LRG_CANVAS_INPUT_EVENT_KEY)
		return NULL;
	/* a script presses keys where there may be no keyboard to name them */
	return lattice_lrg_key_name((gint)event->key, self->smoke_keys == NULL ? GetKeyName((gint)event->key) : NULL,
	                            modifier(event, LRG_INPUT_MODIFIER_CTRL), modifier(event, LRG_INPUT_MODIFIER_ALT),
	                            modifier(event, LRG_INPUT_MODIFIER_SHIFT), modifier(event, LRG_INPUT_MODIFIER_SUPER));
}

/* Gives the first @n events of @input to the widgets now, and takes them out:
 * what comes after them may move the focus. */
static void
hand_over(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input,
	guint              n
){
	LrgCanvasInput first = *input;
	guint i;

	for (i = lrg_canvas_input_get_n_events(&first); i > n; i--)
		lrg_canvas_input_remove_event(&first, i - 1);
	/* the pointer's part is still to come, with the rest */
	first.buttons_pressed = first.buttons_released = 0;
	first.wheel_x = first.wheel_y = 0.0f;
	first.nav = LRG_NAV_DIRECTION_NONE;
	first.activate = first.cancel = FALSE;
	lrg_canvas_process_input(self->canvas, &first);
	for (i = 0; i < n; i++)
		lrg_canvas_input_remove_event(input, 0);
}

/*
 * feed_keys:
 *
 * Offers every key and character, in the order in which they were typed, to
 * the key maps before any widget sees it, and takes out what was used.
 */
static void
feed_keys(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
){
	guint n = lrg_canvas_input_get_n_events(input);
	guint i = 0;

	while (i < n)
	{
		LrgCanvasInputEvent event;
		g_autofree gchar *name = NULL;

		if (!lrg_canvas_input_get_event(input, i, &event))
			break;
		name = event_name(self, &event);
		if (name == NULL)
		{
			i++;
			continue;
		}
		/* letters, then Escape, in one slow frame: the letters first */
		if (i > 0 && event.type == LRG_CANVAS_INPUT_EVENT_KEY)
		{
			hand_over(self, input, i);
			n -= i;
			i = 0;
		}
		if (!lattice_lrg_keys_feed(self, name))
		{
			i++;
			continue;
		}
		lrg_canvas_input_remove_event(input, i);
		n--;
		/* what the canvas made of the key is used up with it */
		input->nav = LRG_NAV_DIRECTION_NONE;
		input->activate = FALSE;
		input->cancel = FALSE;
	}
}

/*
 * key_held:
 *
 * Whether a key that types is down.  Its repeats come from a timer inside
 * the window library, which wakes nobody: the loop has to keep looking.
 */
static gboolean
key_held(void)
{
	gint key;

	for (key = KEY_SPACE; key <= KEY_KP_EQUAL; key++)
		if (IsKeyDown(key))
			return TRUE;
	return FALSE;
}

/* Whether anything was touched since the last look. */
static gboolean
is_active(
	Loop                 *loop,
	const LrgCanvasInput *input
){
	gboolean moved = input->pointer_x != loop->last_x || input->pointer_y != loop->last_y;
	gboolean resized = GetScreenWidth() != loop->last_w || GetScreenHeight() != loop->last_h;

	loop->last_x = input->pointer_x;
	loop->last_y = input->pointer_y;
	loop->last_w = GetScreenWidth();
	loop->last_h = GetScreenHeight();
	return moved || resized || key_held() || input->n_keys > 0 || input->n_chars > 0 || input->buttons_down != 0 ||
	       input->buttons_released != 0 || input->wheel_x != 0.0f || input->wheel_y != 0.0f || input->n_touches > 0;
}

/*
 * look_for_user:
 *
 * Whether somebody is at the window.  Asked on every turn of the loop, not
 * with a frame: a window that lost the focus may have nothing to draw, and
 * the daemon has to know at once that nobody sees what arrives.
 */
static void
look_for_user(
	Loop *loop
){
	gboolean focused = IsWindowFocused() && !IsWindowHidden() && !IsWindowMinimized();

	if (loop->looked && focused == loop->self->focused)
		return;
	loop->looked = TRUE;
	if (loop->self->tray != NULL)
		lattice_tray_set_window_state(loop->self->tray, !IsWindowHidden(), focused);
	lattice_lrg_set_focused(loop->self, focused);
}

/* Files dropped on the window go to the composer. */
static void
take_dropped_files(
	LatticeLrgBackend *self
){
	FilePathList files;
	LatticeLrgPane *pane = self->pane;
	gdouble at_x = GetMouseX();
	gdouble at_y = GetMouseY();
	guint i;

	if (!IsFileDropped())
		return;
	files = LoadDroppedFiles();
	/* to the conversation it was dropped on; on Wayland the pointer has not
	 * moved since the drag came in, and the clipboard's reader knows better */
	if (self->clipboard != NULL)
	{
		lrg_clipboard_reader_update(self->clipboard);
		(void)lrg_clipboard_reader_get_drag_position(self->clipboard, &at_x, &at_y);
	}
	for (i = 0; i < self->panes->len; i++)
	{
		LatticeLrgPane *one = g_ptr_array_index(self->panes, i);
		LrgWidget *chat = LRG_WIDGET(one->chat);
		gfloat x = (gfloat)at_x / self->scale - lrg_widget_get_world_x(chat);
		gfloat y = (gfloat)at_y / self->scale - lrg_widget_get_world_y(chat);

		if (lrg_widget_get_visible(chat) && x >= 0.0f && y >= 0.0f && x < lrg_widget_get_width(chat) && y < lrg_widget_get_height(chat))
			pane = one;
	}
	for (i = 0; i < files.count && !lattice_lrg_is_locked(self); i++)
		lattice_lrg_attach_path(pane, files.paths[i]);
	UnloadDroppedFiles(files);
}

/* ── frames ───────────────────────────────────────────────────────────── */

/* One frame.  Returns whether something is still animating. */
static gboolean
draw_frame(
	Loop           *loop,
	LrgCanvasInput *input,
	gdouble         delta
){
	LatticeLrgBackend *self = loop->self;
	gfloat dt = (gfloat)CLAMP(delta, 0.0, 0.1);
	gboolean busy;

	self->dirty = FALSE;
	self->clock += dt;
	self->scale = (gfloat)lattice_config_get_int(self->config, "ui.zoom") / 100.0f;
	self->width = (gint)lroundf(GetScreenWidth() / self->scale);
	self->height = (gint)lroundf(GetScreenHeight() / self->scale);
	lattice_lrg_frame_input(self, input);
	input->pointer_x /= self->scale;
	input->pointer_y /= self->scale;
	/* the canvas takes its step below, once */
	input->delta_time = 0.0f;
	self->pointer_x = input->pointer_x;
	self->pointer_y = input->pointer_y;

	lrg_widget_set_size(LRG_WIDGET(self->canvas), (gfloat)self->width, (gfloat)self->height);
	lrg_widget_set_size(LRG_WIDGET(self->shell), (gfloat)self->width, (gfloat)self->height);
	take_dropped_files(self);
	lattice_lrg_security_poll(self);
	if (self->clipboard != NULL)
		lrg_clipboard_reader_update(self->clipboard);
	/* Escape and Return are the input method's while it composes */
	if (loop->method == NULL || !lrg_input_method_get_composing(loop->method))
		feed_keys(self, input);
	/* for the prompt it composes in: not for the composer behind it, which
	 * still has the focus */
	else if (self->method_in_prompt)
		while (lrg_canvas_input_get_n_events(input) > 0)
			lrg_canvas_input_remove_event(input, 0);
	lrg_canvas_process_input(self->canvas, input);

	busy = lattice_lrg_scene_step(self, dt);
	busy |= lrg_canvas_update(self->canvas, dt);

	self->frame_due = 0;
	BeginDrawing();
	ClearBackground(BLACK);

	/* the scene scales itself: its bloom changes the render target, which
	 * must not happen under a pushed matrix (lattice_lrg_scene_render()) */
	lattice_lrg_scene_render(self, dt);
	rlPushMatrix();
	rlScalef(self->scale, self->scale, 1.0f);
	lrg_canvas_render(self->canvas);
	rlDrawRenderBatchActive();
	rlPopMatrix();
	return busy;
}

/* raylib's messages go where lattice's go, at their level. */
static void
on_raylib_log(
	int         level,
	const char *format,
	va_list     args
){
	g_autofree gchar *text = NULL;

	if (level < LOG_WARNING)
		return;
	/* Wayland tells no window its place: asked at every start */
	if (strstr(format, "Description") != NULL)
		level = LOG_DEBUG;
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	text = g_strdup_vprintf(format, args);
G_GNUC_END_IGNORE_DEPRECATIONS
	/* a scene's shader: what its author needs to see */
	if (g_str_has_prefix(text, "SHADER:"))
		g_warning("raylib: %s", text);
	else
		g_log(G_LOG_DOMAIN, level >= LOG_ERROR ? G_LOG_LEVEL_WARNING : G_LOG_LEVEL_DEBUG, "raylib: %s", text);
}

/* The wait until the next frame is due, in milliseconds; 0 for now. */
static guint
wait_for_next(
	Loop     *loop,
	gboolean  busy
){
	LatticeLrgBackend *self = loop->self;
	gdouble now = GetTime();
	gdouble period;
	gdouble left;

	if (self->hidden || IsWindowMinimized())
		period = IDLE_MS / 1000.0;
	else if (busy || now < loop->settle_until || self->shot_path != NULL)
		period = loop->frame_time;
	else if (self->effects.moving && (self->background != LRG_PAINT_EFFECT_NONE || self->effects.particles > 0.0))
	{
		period = self->effects.fps > 0.0 ? MAX(loop->frame_time, 1.0 / self->effects.fps) : loop->frame_time;
		if (!IsWindowFocused())
			period *= 3.0;
		if (IsWindowHidden() || IsWindowMinimized())
			period = IDLE_MS / 1000.0;
	}
	else
		period = IDLE_MS / 1000.0;
	left = loop->last_frame + period - now;
	/* a moving picture on screen: its next frame, not sooner */
	if (self->frame_due > 0 && !IsWindowHidden() && !IsWindowMinimized())
		left = MIN(left, MAX((gdouble)(self->frame_due - g_get_monotonic_time()) / G_USEC_PER_SEC,
		                     loop->last_frame + loop->frame_time - now));
	return left <= 0.0005 ? 0 : (guint)ceil(left * 1000.0);
}

/*
 * lattice_lrg_hidden_changed:
 *
 * The window went into the tray, or came back.  Nothing records, plays or
 * films behind a window that nobody sees; a call goes on, and a notification
 * says so for as long as it does.
 */
void
lattice_lrg_hidden_changed(
	LatticeLrgBackend *self,
	gboolean           hidden
){
	self->hidden = hidden;
	if (hidden)
	{
		lattice_lrg_close_theatre(self);
		lattice_lrg_video_hush(self);
		lattice_lrg_voice_leave(self);
		lattice_lrg_scan_close(self);
	}
	lattice_lrg_dashboard_settle(self);
	lattice_lrg_call_hidden_changed(self);
}

/*
 * lattice_lrg_raise:
 *
 * Brings the window up (the daemon's icon, a click on a notification).
 * The window library takes no activation token, so on Wayland it is the
 * compositor's choice whether it comes in front or only asks to.
 */
void
lattice_lrg_raise(
	LatticeLrgBackend *self
){
	if (!self->has_window)
		return;
	if (IsWindowHidden())
		ClearWindowState(FLAG_WINDOW_HIDDEN);
	if (self->hidden)
		lattice_lrg_hidden_changed(self, FALSE);
	if (IsWindowMinimized())
		RestoreWindow();
	lattice_lrg_frame_refresh(self);
	SetWindowFocused();
	if (self->tray != NULL)
		lattice_tray_set_window_state(self->tray, TRUE, self->focused);
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_hide:
 *
 * The window away, lattice running (lattice-lrg-tray.c).  Only while there
 * is an icon to bring it back.  look_for_user() says that nobody looks.
 */
void
lattice_lrg_hide(
	LatticeLrgBackend *self
){
	if (!self->has_window || self->tray == NULL || IsWindowHidden())
		return;
	/* on disk, should the computer be switched off before it is back */
	lattice_lrg_panes_foreach(self, lattice_lrg_composer_save_draft);
	SetWindowState(FLAG_WINDOW_HIDDEN);
	lattice_lrg_hidden_changed(self, TRUE);
	lattice_tray_set_window_state(self->tray, FALSE, FALSE);
}

/*
 * lattice_lrg_surface_run:
 *
 * Opens the window, builds the interface and runs until it closes.
 */
gint
lattice_lrg_surface_run(
	LatticeLrgBackend *self
){
	const gchar *size = g_getenv("LATTICE_SCREENSHOT_SIZE");
	Loop loop;
	gint w = 1360;
	gint h = 860;
	gint rate;
	gboolean busy = TRUE;

	memset(&loop, 0, sizeof(loop));
	loop.self = self;
	loop.context = g_main_context_default();
	lattice_lrg_script_start(self);
	if (self->shot_path != NULL && size != NULL)
		(void)sscanf(size, "%dx%d", &w, &h);

	SetTraceLogCallback(on_raylib_log);

	/* libdecor's usual plugin draws title bars with GTK 3, which cannot
	 * live in a process that is linked with GTK 4: every GTK type would be
	 * registered twice.  The compositor's own decorations, or our bar, do
	 * without it */
	glfwInitHint(HINT_LIBDECOR, DISABLE_LIBDECOR);
	/* without a frame, until it is known who draws it (lattice-lrg-frame.c) */
	SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_HIGHDPI | FLAG_WINDOW_UNDECORATED);
	InitWindow(CLAMP(w, LRG_MIN_WIDTH, 8192), CLAMP(h, LRG_MIN_HEIGHT, 8192), "lattice");
	if (!IsWindowReady())
	{
		g_printerr("lattice: cannot open a window with OpenGL 3.3\n");
		return 1;
	}
	self->has_window = TRUE;
	/* the dock's name and icon: data/org.lattice.Client.lrg2d.desktop.in */
	(void)lrg_window_frame_set_app_id("org.lattice.Client.lrg2d");
	lattice_lrg_frame_start(self);
	SetWindowMinSize(LRG_MIN_WIDTH, LRG_MIN_HEIGHT);
	SetExitKey(KEY_NULL);
	rate = GetMonitorRefreshRate(GetCurrentMonitor());
	loop.frame_time = 1.0 / CLAMP(rate, 30, 360);
	watch_window_system(&loop);
	/* on the window's connection: both go before it closes */
	loop.method = self->input_method = lrg_input_method_new();
	self->clipboard = lrg_clipboard_reader_new();
	loop.signals[0] = g_unix_signal_add(SIGINT, on_signal, &loop);
	loop.signals[1] = g_unix_signal_add(SIGTERM, on_signal, &loop);

	self->width = GetScreenWidth();
	self->height = GetScreenHeight();
	lattice_lrg_setup(self, self->app);
	loop.last_frame = GetTime();
	lattice_lrg_tray_start(self);

	while (!self->quit)
	{
		LrgCanvasInput input;
		gboolean active;
		gboolean dropped;
		guint dispatched = 0;
		guint wait;
		gdouble now;

		/* closed: away into the tray, or the end */
		if ((WindowShouldClose() || self->close_asked) && !IsWindowHidden())
		{
			self->close_asked = FALSE;
			if (!lattice_lrg_tray_close_hides(self))
				break;
			lattice_lrg_hide(self);
		}
		while (dispatched < DISPATCH_LIMIT && g_main_context_iteration(loop.context, FALSE))
			dispatched++;
		wait = wants_frame(self) || loop.polled ? 0 : wait_for_next(&loop, busy);
		if (wait > 0 && !loop.event)
			sleep_in_context(&loop, wait);

		/* A swap makes the compositor answer, which wakes the loop too:
		 * look first whether there is anything to draw for */
		loop.event = FALSE;

		/* EndDrawing() has polled already, and a second poll throws away
		 * what the first one found: keys typed and buttons let go while
		 * the frame was drawn would never have happened */
		if (!loop.polled)
			PollInputEvents();
		loop.polled = FALSE;
		lrg_canvas_input_init(&input);
		lrg_canvas_input_poll(&input, 0.0f);
		/* ui.scroll_speed: how far a notch of the wheel goes, everywhere */
		input.wheel_y *= (gfloat)lattice_config_get_int(self->config, "ui.scroll_speed") / 100.0f;

		/* the pointer left the window: nothing is under it any more */
		if (!IsCursorOnScreen() && input.buttons_down == 0 && loop.held == 0 && input.n_touches == 0)
			input.pointer_x = input.pointer_y = -10000.0f;

		/* whatever happens to an event: a button that is up is let go,
		 * or what it held (a scrollbar, a room) sticks to the pointer */
		input.buttons_released |= loop.held & ~input.buttons_down;
		look_for_user(&loop);
		active = is_active(&loop, &input);
		/* the first event after a sleep may close the lock: before the
		 * input method types, and before a frame is drawn */
		dropped = lattice_lrg_lock_gate(self, &input);
		if (dropped)
		{
			input.buttons_released = loop.held;
			/* what the method has goes into no entry, the lock's neither */
			lrg_canvas_set_focused_widget(self->canvas, NULL);
			active = TRUE;
		}
		/* what an input method types is no key, and no less typed */
		if (loop.method != NULL && lrg_input_method_update(loop.method, self->canvas, self->scale))
			active = TRUE;
		if (dropped)
			lattice_lrg_dialog_focus(self);
		now = GetTime();
		if (active)
		{
			loop.settle_until = now + 0.5;
			lattice_app_lock_report_activity(lattice_app_get_app_lock(self->app));
		}
		if (!active && !wants_frame(self) && wait_for_next(&loop, busy) > 0)
			continue;

		/* never faster than the display, whatever asks for it */
		if (now - loop.last_frame < loop.frame_time * 0.9)
			g_usleep((gulong)((loop.frame_time - (now - loop.last_frame)) * 1e6));
		now = GetTime();
		loop.held = input.buttons_down;
		lattice_lrg_script_input(self, &input);
		busy = draw_frame(&loop, &input, now - loop.last_frame);
		loop.last_frame = now;
		lattice_lrg_script_step(self);
		EndDrawing();
		loop.polled = TRUE;
		lattice_lrg_script_frame(self, GetTime() - now);
	}

	lattice_lrg_tray_stop(self);
	lattice_lrg_teardown(self);
	if (loop.fd_source != 0)
		g_source_remove(loop.fd_source);
	g_source_remove(loop.signals[0]);
	g_source_remove(loop.signals[1]);
	self->has_window = FALSE;
	self->input_method = NULL;
	g_clear_object(&loop.method);
	g_clear_object(&self->clipboard);
	CloseWindow();
	lattice_lrg_finish(self);
	SetTraceLogCallback(NULL);
	lattice_lrg_script_stop(self);
	return self->script_failed ? 1 : 0;
}
