/* lattice-tui-call.c - calls in the terminal frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A terminal cannot show video, so calls here are audio first: /call
 * and /videocall join (a video call sends the camera; the others' video
 * shows as names), /hangup leaves, /mute and /camera toggle, /screenshare
 * shares a screen (the desktop's portal asks which; shared screens are
 * not drawn here, the call line says who shares), /answer and /decline
 * answer a ring.  What each command does is liblattice's
 * (lattice_call_run_command(), lattice_call_set_screen_share_enabled_async()).
 *
 * Drawn here:
 *
 *   the call line   the first row of the conversation pane while this
 *                   session is in a call (lattice_call_dup_status_line():
 *                   state, encryption and every participant with its
 *                   speaking / muted / camera / sharing screen marks,
 *                   then who shares a screen) or while the open
 *                   room has a call in progress (who is in it, how to
 *                   join)
 *   the call box    an overlay for an incoming ring (a answer, d
 *                   decline, Esc later) and for the questions liblattice
 *                   asks before a join: an older-style call on another
 *                   server's call service (y join through it, o use my
 *                   server), a call whose sound would go around the proxy
 *                   (y connect without it) and an unencrypted call in an
 *                   encrypted room (y join unencrypted).  Enter and Esc
 *                   say no.  Each answer checks again, so one question
 *                   may follow the other
 *
 * A ring never takes the keys from somebody who is typing or answering
 * something else (lattice_tui_can_interrupt()): the status line says so
 * and the box opens as soon as they are done (lattice_tui_call_poll()).
 * A box that opened by itself ignores keys for its first half second.
 */

#include "lattice-tui-private.h"

/* What the call box asks. */
typedef enum
{
	CALL_BOX_RING,
	CALL_BOX_UNENCRYPTED,
	CALL_BOX_CALL_SERVER,
	CALL_BOX_DIRECT_MEDIA    /* the sound would go around matrix.proxy */
} CallBox;

/* the most lines of a question drawn, a short terminal permitting */
#define QUESTION_ROWS (14)

static void share_screen(LatticeTuiBackend *self, LatticeCall *call, const gchar *argument);

/* The call box's state: one call at a time, kept on the backend object. */
typedef struct
{
	LatticeCall       *call;      /* ref: ringing, or waiting for y */
	CallBox            box;
	LatticeCallIntent  intent;    /* what the confirmed join asks for */
	gchar             *question;  /* liblattice's message */
	gint64             shown_at;  /* monotonic µs the box opened by itself, else 0 */
	LatticeCall       *waiting;   /* ref: rings while the user is busy, or NULL */
} CallState;

static CallState *
state_of(
	LatticeTuiBackend *self
){
	CallState *s;

	s = g_object_get_data(G_OBJECT(self), "lattice-tui-call");
	if (s == NULL)
	{
		s = g_new0(CallState, 1);
		g_object_set_data(G_OBJECT(self), "lattice-tui-call", s);
	}
	return s;
}

static void on_ringing(GObject *object, GParamSpec *pspec, gpointer user_data);

static void
state_clear(
	LatticeTuiBackend *self
){
	CallState *s;

	s = state_of(self);
	/* only the box's own handler: follow() listens to the same call with
	 * the same data, for its state, and a joined call must keep that */
	if (s->call != NULL)
		g_signal_handlers_disconnect_by_func(s->call, on_ringing, self);
	s->shown_at = 0;
	g_clear_object(&s->call);
	g_clear_pointer(&s->question, g_free);
}

/* A status line set after the composer's own (which clears it): the
 * commands' feedback outlives the line that sent them. */
typedef struct
{
	LatticeTuiBackend *self;   /* ref */
	gchar             *text;
} LaterStatus;

static gboolean
on_status_later(
	gpointer user_data
){
	LaterStatus *l;

	l = user_data;
	lattice_tui_set_status(l->self, l->text);
	g_object_unref(l->self);
	g_free(l->text);
	g_free(l);
	return G_SOURCE_REMOVE;
}

static void
status_later(
	LatticeTuiBackend *self,
	const gchar       *text
){
	LaterStatus *l;

	l = g_new0(LaterStatus, 1);
	l->self = g_object_ref(self);
	l->text = g_strdup(text);
	g_idle_add(on_status_later, l);
}

/* ── joining ─────────────────────────────────────────────────────────── */

static void
on_call_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	LatticeCall *call;

	(void)pspec;
	self = user_data;
	call = LATTICE_CALL(object);
	if (lattice_call_get_state(call) == LATTICE_CALL_STATE_FAILED && lattice_call_get_error_message(call) != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Call failed: %s", lattice_call_get_error_message(call));

		lattice_tui_set_status(self, text);
	}
	lattice_tui_queue_redraw(self);
}

/* Redraws on every change of a call we show (state, participants, speaking). */
static void
follow(
	LatticeTuiBackend *self,
	LatticeCall       *call
){
	if (call == NULL || g_object_get_data(G_OBJECT(call), "lattice-tui-followed") != NULL)
		return;
	g_object_set_data(G_OBJECT(call), "lattice-tui-followed", GINT_TO_POINTER(1));
	g_signal_connect_object(call, "notify", G_CALLBACK(on_call_changed), self, 0);
	g_signal_connect_object(lattice_call_get_participants(call), "items-changed",
	                        G_CALLBACK(lattice_tui_queue_redraw), self, G_CONNECT_SWAPPED);
}

static void join(LatticeTuiBackend *self, LatticeCall *call, LatticeCallIntent intent, gboolean accept, gboolean late);

/* A join in flight: what to ask again with if the library asks late. */
typedef struct
{
	LatticeTuiBackend *self;     /* ref */
	LatticeCallIntent  intent;
	gboolean           accept;
} JoinRun;

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JoinRun *run;
	g_autoptr(GError) error = NULL;

	run = user_data;
	if (!lattice_call_join_finish(LATTICE_CALL(source), result, &error))
	{
		/* whose call server the call uses was learned only now (nothing
		 * was sent, the call is still idle): the question box */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			join(run->self, LATTICE_CALL(source), run->intent, run->accept, TRUE);
		else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_tui_set_status(run->self, error->message);
	}
	lattice_tui_queue_redraw(run->self);
	g_object_unref(run->self);
	g_free(run);
}

/*
 * join:
 *
 * Joins (or answers), asking first when liblattice says it must.  @late:
 * the question comes by itself, after a join began, so the user may be
 * typing by now: then only the status line says what to do.
 */
static void
join(
	LatticeTuiBackend *self,
	LatticeCall       *call,
	LatticeCallIntent  intent,
	gboolean           accept,
	gboolean           late
){
	g_autoptr(GError) error = NULL;
	CallState *s;
	JoinRun *run;

	follow(self, call);
	if (!lattice_call_check_join(call, &error))
	{
		if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			status_later(self, error->message);
			return;
		}
		if (late && (self->overlay != TUI_OVERLAY_NONE || !lattice_tui_can_interrupt(self)))
		{
			g_autofree gchar *text = g_strdup_printf("The call waits for an answer: %s asks again",
			                                         accept ? "/answer" : intent == LATTICE_CALL_INTENT_VIDEO
			                                         ? "/videocall" : "/call");

			status_later(self, text);
			return;
		}
		state_clear(self);
		s = state_of(self);
		s->call = g_object_ref(call);
		/* the order liblattice asks in */
		s->box = lattice_call_get_foreign_call_server(call) != NULL ? CALL_BOX_CALL_SERVER
		         : lattice_call_get_asks_direct_media(call) ? CALL_BOX_DIRECT_MEDIA : CALL_BOX_UNENCRYPTED;
		s->shown_at = late ? g_get_monotonic_time() : 0;
		s->intent = accept ? lattice_call_get_ring_intent(call) : intent;
		s->question = g_strdup(error->message);
		lattice_tui_overlay_open(self, TUI_OVERLAY_CALL);
		return;
	}
	run = g_new0(JoinRun, 1);
	run->self = g_object_ref(self);
	run->intent = intent;
	run->accept = accept;
	if (accept)
		lattice_call_accept_async(call, NULL, on_joined, run);
	else
		lattice_call_join_async(call, intent, NULL, on_joined, run);
	if (intent == LATTICE_CALL_INTENT_VIDEO && lattice_call_get_camera_enabled(call))
		status_later(self, "Video call: your camera is on (the others see you; video shows as names here)");
	else
		status_later(self, "Joining the call\xe2\x80\xa6");
}

/*
 * lattice_tui_call_command:
 *
 * The call commands from the composer; FALSE for any other command.
 */
gboolean
lattice_tui_call_command(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *command,
	const gchar       *argument
){
	LatticeCall *call;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;

	if (!lattice_call_is_command(command))
		return FALSE;
	call = lattice_app_get_call(self->app, room_id);
	if (call == NULL)
	{
		status_later(self, "There is no call in this room");
		return TRUE;
	}
	follow(self, call);
	if ((g_strcmp0(command, "call") == 0 || g_strcmp0(command, "videocall") == 0) && !lattice_call_get_joined(call))
	{
		join(self, call, g_strcmp0(command, "videocall") == 0 ? LATTICE_CALL_INTENT_VIDEO
		                                                      : LATTICE_CALL_INTENT_AUDIO, FALSE, FALSE);
		return TRUE;
	}
	if (g_strcmp0(command, "answer") == 0 && lattice_call_get_ringing(call))
	{
		join(self, call, LATTICE_CALL_INTENT_AUDIO, TRUE, FALSE);
		return TRUE;
	}
	if (g_strcmp0(command, "screenshare") == 0)
	{
		share_screen(self, call, argument);
		return TRUE;
	}
	if (!lattice_call_run_command(call, command, argument, &feedback, &error))
		status_later(self, error->message);
	else if (feedback != NULL)
		status_later(self, feedback);
	return TRUE;
}

/* ── ringing ─────────────────────────────────────────────────────────── */

static void
on_ringing(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	CallState *s;

	(void)pspec;
	self = user_data;
	s = state_of(self);
	if (lattice_call_get_ringing(LATTICE_CALL(object)) || s->call != LATTICE_CALL(object) || s->box != CALL_BOX_RING)
		return;
	/* answered elsewhere, declined, missed or hung up */
	state_clear(self);
	lattice_tui_overlay_dismiss(self, TUI_OVERLAY_CALL);
	lattice_tui_queue_redraw(self);
}

/* The box for @call's ring, which nobody pressed a key for. */
static void
ring_show(
	LatticeTuiBackend *self,
	LatticeCall       *call
){
	CallState *s;

	state_clear(self);
	s = state_of(self);
	s->call = g_object_ref(call);
	s->box = CALL_BOX_RING;
	s->shown_at = g_get_monotonic_time();
	g_signal_connect(call, "notify::ringing", G_CALLBACK(on_ringing), self);
	lattice_tui_overlay_open(self, TUI_OVERLAY_CALL);
}

/* LatticeApp::incoming-call: the box, unless the user is busy. */
static void
on_incoming_call(
	LatticeApp  *app,
	LatticeCall *call,
	gpointer     user_data
){
	LatticeTuiBackend *self;
	g_autofree gchar *text = NULL;

	(void)app;
	self = user_data;
	follow(self, call);
	beep();
	if (self->overlay != TUI_OVERLAY_NONE || !lattice_tui_can_interrupt(self))
	{
		/* typing, or something else is open: the status line says it, and
		 * the box opens when that is done */
		text = lattice_call_dup_summary(call);
		lattice_tui_set_status(self, text);
		g_set_object(&state_of(self)->waiting, call);
		return;
	}
	ring_show(self, call);
}

/**
 * lattice_tui_call_poll:
 * @self: the backend
 *
 * After every batch of keys: opens the box of a call that rang while the
 * user was busy, once they no longer are.  A ring that ended meanwhile is
 * dropped.
 */
void
lattice_tui_call_poll(
	LatticeTuiBackend *self
){
	CallState *s;
	g_autoptr(LatticeCall) call = NULL;

	s = state_of(self);
	if (s->waiting == NULL)
		return;
	if (!lattice_call_get_ringing(s->waiting))
	{
		g_clear_object(&s->waiting);
		return;
	}
	if (self->overlay != TUI_OVERLAY_NONE || !lattice_tui_can_interrupt(self))
		return;
	call = g_steal_pointer(&s->waiting);
	ring_show(self, call);
}

/*
 * lattice_tui_call_start:
 *
 * Listens for incoming calls (once the app is set).
 */
void
lattice_tui_call_start(
	LatticeTuiBackend *self
){
	g_signal_connect(self->app, "incoming-call", G_CALLBACK(on_incoming_call), self);
}

/*
 * lattice_tui_call_stop:
 *
 * At the end of run(): leave the call (unless another client of the
 * daemon may show it) and let go.
 */
void
lattice_tui_call_stop(
	LatticeTuiBackend *self
){
	if (self->app != NULL)
	{
		g_signal_handlers_disconnect_by_func(self->app, on_incoming_call, self);
		lattice_app_leave_calls(self->app);
	}
	state_clear(self);
	g_clear_object(&state_of(self)->waiting);
	g_free(g_object_steal_data(G_OBJECT(self), "lattice-tui-call"));
}

static void
on_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;

	self = user_data;
	if (!lattice_call_set_screen_share_enabled_finish(LATTICE_CALL(source), result, &error))
		lattice_tui_set_status(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)
		                             ? "Screen sharing cancelled" : error->message);
	else
		lattice_tui_set_status(self, lattice_call_get_screen_sharing(LATTICE_CALL(source))
		                             ? "You are sharing your screen: everyone in the call can see it"
		                             : "Stopped sharing your screen");
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

/* /screenshare [on|off]: liblattice checks, the desktop asks which screen. */
static void
share_screen(
	LatticeTuiBackend *self,
	LatticeCall       *call,
	const gchar       *argument
){
	g_autofree gchar *arg = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	g_autoptr(GError) error = NULL;
	gboolean on;

	if (*arg == '\0')
		on = !lattice_call_get_screen_sharing(call);
	else if (g_ascii_strcasecmp(arg, "on") == 0 || g_ascii_strcasecmp(arg, "off") == 0)
		on = g_ascii_strcasecmp(arg, "on") == 0;
	else
	{
		status_later(self, "/screenshare: expected on, off or nothing");
		return;
	}
	if (on && !lattice_call_check_screen_share(call, &error))
	{
		status_later(self, error->message);
		return;
	}
	if (on)
		status_later(self, "Choose a screen or window to share\xe2\x80\xa6");
	lattice_call_set_screen_share_enabled_async(call, on, NULL, NULL, on_shared, g_object_ref(self));
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/*
 * lattice_tui_call_line:
 *
 * The conversation pane's call line, or NULL for none: the joined call
 * (wherever it is), else the open room's call in progress.  @joined says
 * whether this session is in a call (drawn in the accent colour).
 */
gchar *
lattice_tui_call_line(
	LatticeTuiBackend *self,
	gboolean          *joined
){
	LatticeCall *active;
	LatticeCall *here;
	g_autofree gchar *line = NULL;
	g_autofree gchar *notice = NULL;
	g_autofree gchar *sharing = NULL;

	*joined = FALSE;
	active = lattice_app_get_active_call(self->app);
	if (active != NULL)
	{
		LatticeRoomListItem *room;

		follow(self, active);
		*joined = TRUE;
		line = lattice_call_dup_status_line(active);
		/* who shares a screen: a terminal cannot draw it, so it says so */
		notice = lattice_call_dup_screen_share_notice(active);
		if (notice != NULL)
			sharing = g_strdup_printf(" \xc2\xb7 \xe2\x96\xa3 %s%s", notice,
			                          lattice_call_get_screen_sharing(active) &&
			                          lattice_call_participant_get_is_local(lattice_call_get_presenter(active))
			                          ? "" : " (not shown in a terminal)");
		room = lattice_room_list_model_lookup(self->rooms, lattice_call_get_room_id(active));
		if (room != NULL && g_strcmp0(self->room_id, lattice_call_get_room_id(active)) != 0)
			return g_strdup_printf("\xe2\x98\x8e %s%s \xe2\x80\x94 %s \xc2\xb7 /hangup /mute", line,
			                       sharing != NULL ? sharing : "", lattice_room_list_item_get_name(room));
		return g_strdup_printf("\xe2\x98\x8e %s%s \xc2\xb7 /hangup /mute%s /screenshare", line,
		                       sharing != NULL ? sharing : "",
		                       lattice_call_get_intent(active) == LATTICE_CALL_INTENT_VIDEO ? " /camera" : "");
	}
	here = (self->room_id != NULL) ? lattice_app_get_call(self->app, self->room_id) : NULL;
	if (here == NULL || !lattice_call_get_available(here))
		return NULL;
	follow(self, here);
	if (lattice_call_get_ringing(here))
	{
		line = lattice_call_dup_summary(here);
		return g_strdup_printf("\xe2\x98\x8e %s \xc2\xb7 /answer /decline", line);
	}
	if (!lattice_call_get_ongoing(here))
		return NULL;
	line = lattice_call_dup_summary(here);
	return g_strdup_printf("\xe2\x98\x8e %s \xc2\xb7 /call or /videocall to join", line);
}

/*
 * lattice_tui_call_draw:
 *
 * The call box: an incoming ring, or a question liblattice asks before a
 * join (another call server, or a call that cannot be encrypted).
 */
void
lattice_tui_call_draw(
	LatticeTuiBackend *self
){
	CallState *s;
	g_autofree gchar *summary = NULL;
	gint y;
	gint x;
	gint h;
	gint w;

	s = state_of(self);
	if (s->call == NULL)
		return;
	w = 64;
	h = 9;
	if (s->box == CALL_BOX_RING)
	{
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, lattice_call_get_room_id(s->call));

		lattice_tui_draw_box(self, &y, &x, &h, &w, "\xe2\x98\x8e Incoming call");
		summary = lattice_call_dup_summary(s->call);
		lattice_tui_draw_text(y + 2, x + 3, w - 6, summary, A_BOLD, PAIR_POPUP);
		lattice_tui_draw_text(y + 3, x + 3, w - 6, room != NULL ? lattice_room_list_item_get_name(room) : "",
		                      A_NORMAL, PAIR_POPUP_DIM);
		lattice_tui_draw_text(y + 4, x + 3, w - 6, lattice_call_get_encryption_label(s->call), A_NORMAL,
		                      PAIR_POPUP_DIM);
		lattice_tui_draw_text(y + h - 2, x + 3, w - 6, "a answer \xc2\xb7 d decline \xc2\xb7 Esc later (/answer)",
		                      A_BOLD, PAIR_SUCCESS);
		return;
	}
	{
		static const gchar *const titles[] = {
			[CALL_BOX_RING] = "",
			[CALL_BOX_UNENCRYPTED] = "\xe2\x9a\xa0 Join without encryption?",
			[CALL_BOX_CALL_SERVER] = "\xe2\x9a\xa0 Join through another call server?",
			[CALL_BOX_DIRECT_MEDIA] = "\xe2\x9a\xa0 Connect without your proxy?"
		};
		g_autoptr(GPtrArray) wrapped = g_ptr_array_new_with_free_func(lattice_tui_line_free);
		g_autoptr(GPtrArray) segs = g_ptr_array_new();
		TuiSeg seg;
		guint i;

		seg.text = s->question != NULL ? s->question : "";
		seg.attr = A_NORMAL;
		seg.pair = PAIR_POPUP;
		g_ptr_array_add(segs, &seg);
		/* the whole question: what is asked is at its end */
		lattice_tui_wrap(wrapped, segs, MAX(MIN(w, self->cols - 2) - 6, 8), 0, 0);
		h = MAX(h, (gint)MIN(wrapped->len, (guint)QUESTION_ROWS) + 5);
		lattice_tui_draw_box(self, &y, &x, &h, &w, titles[s->box]);
		for (i = 0; i < wrapped->len && (gint)i < h - 4; i++)
			lattice_tui_draw_line(g_ptr_array_index(wrapped, i), y + 2 + (gint)i, x + 3, w - 6);
	}
	lattice_tui_draw_text(y + h - 2, x + 3, w - 6,
	                      s->box == CALL_BOX_CALL_SERVER
	                      ? "y join through it \xc2\xb7 o use my server \xc2\xb7 Enter, Esc cancel"
	                      : s->box == CALL_BOX_DIRECT_MEDIA
	                      ? "y connect without it \xc2\xb7 Enter, Esc cancel"
	                      : "y join unencrypted \xc2\xb7 Enter, Esc cancel", A_BOLD, PAIR_WARNING);
}

/*
 * lattice_tui_call_key:
 *
 * The call box's keys.  Returns TRUE (the box takes every key).
 */
gboolean
lattice_tui_call_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	CallState *s;
	g_autoptr(LatticeCall) call = NULL;
	g_autoptr(GError) error = NULL;

	s = state_of(self);
	/* a box that opened by itself: a key meant for something else neither
	 * answers nor declines */
	if (s->shown_at != 0)
	{
		if (g_get_monotonic_time() - s->shown_at < TUI_GRACE_USEC)
			return TRUE;
		s->shown_at = 0;
	}
	/* Enter on the keypad says no too, as Enter does below */
	if (function_key && ch == KEY_ENTER)
	{
		function_key = FALSE;
		ch = '\r';
	}
	if (function_key || s->call == NULL)
	{
		if (s->call == NULL)
			lattice_tui_overlay_close(self);
		return TRUE;
	}
	call = g_object_ref(s->call);
	if (s->box == CALL_BOX_RING)
	{
		if (ch == 'a' || ch == 'A')
		{
			state_clear(self);
			lattice_tui_overlay_close(self);
			lattice_tui_open_room(self, lattice_call_get_room_id(call));
			join(self, call, LATTICE_CALL_INTENT_AUDIO, TRUE, FALSE);
		}
		else if (ch == 'd' || ch == 'D')
		{
			state_clear(self);
			lattice_tui_overlay_close(self);
			if (!lattice_call_decline(call, &error))
				lattice_tui_set_status(self, error->message);
			else
				lattice_tui_set_status(self, "Call declined");
		}
		else if (ch == 27 || ch == 'q')
		{
			/* keep ringing in the background: /answer still works */
			state_clear(self);
			lattice_tui_overlay_close(self);
		}
		return TRUE;
	}
	if (ch == 'y' || ch == 'Y')
	{
		LatticeCallIntent intent = s->intent;
		gboolean accept = lattice_call_get_ringing(call);
		CallBox box = s->box;

		state_clear(self);
		lattice_tui_overlay_close(self);
		if (box == CALL_BOX_CALL_SERVER)
			lattice_call_confirm_call_server(call);
		else if (box == CALL_BOX_DIRECT_MEDIA)
			lattice_call_confirm_direct_media(call);
		else
			lattice_call_confirm_unencrypted(call);
		/* checks again: the next question may follow */
		join(self, call, intent, accept, FALSE);
	}
	else if (s->box == CALL_BOX_CALL_SERVER && (ch == 'o' || ch == 'O'))
	{
		LatticeCallIntent intent = s->intent;
		gboolean accept = lattice_call_get_ringing(call);

		state_clear(self);
		lattice_tui_overlay_close(self);
		lattice_call_use_own_call_server(call);
		join(self, call, intent, accept, FALSE);
	}
	else if (ch == 27 || ch == 'n' || ch == 'N' || ch == 'q' || ch == '\r' || ch == '\n')
	{
		state_clear(self);
		lattice_tui_overlay_close(self);
		lattice_tui_set_status(self, "Call cancelled");
	}
	return TRUE;
}

/*
 * lattice_tui_call_screenshot:
 *
 * LATTICE_TUI_CALL_RING=1 (captures of the demo only): the demo's direct
 * chat with Alice rings once the frontend is up.
 */
void
lattice_tui_call_screenshot(
	LatticeTuiBackend *self
){
	if (g_strcmp0(g_getenv("LATTICE_TUI_CALL_RING"), "1") == 0)
		lattice_app_demo_ring(self->app, "!dm-alice:lattice.demo");
}
