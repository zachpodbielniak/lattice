/* lattice-lrg-call.c - calls: the tiles, the strip, the ringing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeCall decides who may join, what has to be asked first and what is
 * encrypted; the daemon has the microphone, the camera and the media.  Here
 * the frames it hands over become textures, and there are the buttons:
 *
 *   the header   a voice and a video call, where there can be one
 *   the strip    under every pane's header: a call going on in the room, or
 *                the one the user is in elsewhere, with its picture
 *   the view     in place of the transcript while the user is in the room's
 *                call: tiles, or somebody's screen with the tiles under it
 *   the card     over the window: somebody rings; and while the app lock is
 *                closed, that the microphone is open, and the way out
 *
 * A microphone is never open with nothing on screen that says so: a pane
 * without the call has the strip, a window without a pane has the rail's
 * mark, the lock and what is as large as the window have the card, a window
 * in the tray has a notification, and one that closes hangs up.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define STRIP    (60.0f)
#define STATUS   (40.0f)
#define CONTROLS (76.0f)
#define PAD      (16.0f)
#define ROW      (120.0f)
#define ROUND    (52.0f)      /* a round button, at most */

enum
{
	HIT_VOICE = 1,
	HIT_VIDEO,
	HIT_RETURN,
	HIT_MIC,
	HIT_CAMERA,
	HIT_SHARE,
	HIT_DEVICES,
	HIT_CHAT,
	HIT_HANG_UP,
	HIT_ACCEPT,
	HIT_DECLINE
};

/* ── joining, after what has to be asked ──────────────────────────────── */

typedef struct
{
	LatticeLrgBackend *self;
	LatticeCall       *call;
	LatticeCallIntent  intent;
	gboolean           accept;
	gboolean           standalone;   /* no daemon: this process is in the call */
} Join;

static void
join_free(
	gpointer data
){
	Join *j = data;

	g_object_unref(j->call);
	g_object_unref(j->self);
	g_free(j);
}

static void ask_or_join(Join *j);

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Join *j = user_data;
	LatticeLrgBackend *self = j->self;
	g_autoptr(GError) error = NULL;
	gboolean ok = j->accept ? lattice_call_accept_finish(LATTICE_CALL(source), result, &error)
	              : lattice_call_join_finish(LATTICE_CALL(source), result, &error);

	if (self->call_joining == j->call)
		self->call_joining = NULL;
	/* what is said here is not said again when the call is seen to be over */
	if (!ok && self->active_call == j->call)
		self->call_end_told = TRUE;
	if (!ok && self->app != NULL)
	{
		/* only now the library learned whose call server it is; nothing was sent */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			ask_or_join(j);
			return;
		}
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_lrg_set_status(self, error->message);
	}
	/* the window closed while it was joining: nobody would see the call
	 * (behind a daemon it knows who still does) */
	if (ok && self->app == NULL && j->standalone)
		lattice_call_hang_up(LATTICE_CALL(source));
	join_free(j);
}

static void
on_unencrypted(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Join *j = user_data;

	(void)self;
	(void)yes;
	lattice_call_confirm_unencrypted(j->call);
	ask_or_join(j);
}

static void
server_fill(
	LatticeLrgForm *form
){
	Join *j = *(Join **)form->data;
	const gchar *host = j != NULL ? lattice_call_get_foreign_call_server(j->call) : NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *through = NULL;

	if (host == NULL)
		return;
	text = g_strdup_printf("The people in this call use a call server at %s. Joining through it sends that server a token proving your "
	                       "Matrix ID. Your own server keeps it private, but the others may not hear or see you there.", host);
	through = g_strdup_printf("Join through %s", host);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, text, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "own", "Use my own server", NULL, "Join");
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "through", through, NULL, "Join");
}

static void
server_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Join *j = g_steal_pointer((Join **)form->data);

	if (j == NULL)
		return;
	if (strcmp(id, "through") == 0)
		lattice_call_confirm_call_server(j->call);
	else
		lattice_call_use_own_call_server(j->call);
	lattice_lrg_close_form(form);
	/* the next question may follow */
	ask_or_join(j);
}

/* Closed without an answer: not joined. */
static void
server_free(
	gpointer data
){
	Join **j = data;

	g_clear_pointer(j, join_free);
	g_free(j);
}

static const LatticeLrgFormFuncs server_funcs = { .name = "call-server", .fill = server_fill, .act = server_act };

/* Yes: around the proxy; the question about encryption may follow. */
static void
on_direct_media(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Join *j = user_data;

	(void)self;
	if (!yes)
	{
		join_free(j);
		return;
	}
	lattice_call_confirm_direct_media(j->call);
	ask_or_join(j);
}

static void
ask_or_join(
	Join *j
){
	LatticeLrgBackend *self = j->self;
	g_autoptr(GError) error = NULL;

	if (self->app == NULL || lattice_lrg_is_locked(self))
	{
		join_free(j);
		return;
	}
	if (lattice_call_check_join(j->call, &error))
	{
		/* before the call takes the place of what says that it records */
		lattice_lrg_voice_covered(self, lattice_call_get_room_id(j->call));
		self->call_joining = j->call;
		if (j->accept)
			lattice_call_accept_async(j->call, NULL, on_joined, j);
		else
			lattice_call_join_async(j->call, j->intent, NULL, on_joined, j);
		return;
	}
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		lattice_lrg_set_status(self, error->message);
		join_free(j);
		return;
	}
	if (lattice_call_get_foreign_call_server(j->call) != NULL)
	{
		Join **held = g_new0(Join *, 1);
		LatticeLrgForm *form;

		*held = j;
		form = lattice_lrg_open_form(self, &server_funcs, "Whose call server?", held, server_free);
		if (form != NULL)
			form->small = TRUE;
		return;
	}
	/* matrix.proxy is set, and calls do not go through it */
	if (lattice_call_get_asks_direct_media(j->call))
	{
		lattice_lrg_ask_text(self, "Connect without your proxy?", error->message, "Connect directly", on_direct_media, j,
		                     join_free);
		return;
	}
	lattice_lrg_ask_text(self, "Join without encryption?",
	                     "This room is end-to-end encrypted, but this session cannot encrypt calls (encryption is not set up yet). Your voice "
	                     "and video would reach the call server unencrypted, and the others could not tell it was really you.",
	                     "Join unencrypted", on_unencrypted, j, join_free);
}

/* Joins @call, or answers it, and shows its room. */
void
lattice_lrg_call_join(
	LatticeLrgBackend *self,
	LatticeCall       *call,
	LatticeCallIntent  intent,
	gboolean           accept
){
	Join *j;

	if (call == NULL || lattice_lrg_is_locked(self))
		return;
	/* in sight, whatever was over the room */
	lattice_lrg_close_theatre(self);
	lattice_lrg_open_room(self, lattice_call_get_room_id(call));
	j = g_new0(Join, 1);
	j->self = g_object_ref(self);
	j->call = g_object_ref(call);
	j->intent = intent;
	j->accept = accept;
	j->standalone = lattice_app_get_daemon_client(self->app) == NULL;
	self->pane->call_aside = FALSE;
	ask_or_join(j);
}

static void
on_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_call_set_screen_share_enabled_finish(LATTICE_CALL(source), result, &error);

	self->share_pending = FALSE;
	if (self->app == NULL)
		return;
	if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_lrg_set_status(self, error->message);
	else if (ok && lattice_call_get_screen_sharing(LATTICE_CALL(source)))
		lattice_lrg_set_status(self, "You are sharing your screen: everyone in the call can see it");
	lattice_lrg_wake(self);
}

/* The desktop asks which screen, every time; only ever after the user's own click or command. */
static void
share_screen(
	LatticeLrgBackend *self,
	LatticeCall       *call,
	gboolean           on
){
	g_autoptr(GError) error = NULL;

	if (on && (self->share_pending || !lattice_call_check_screen_share(call, &error)))
	{
		lattice_lrg_set_status(self, error != NULL ? error->message : "The desktop is asking which screen");
		return;
	}
	self->share_pending = on;
	lattice_call_set_screen_share_enabled_async(call, on, NULL, NULL, on_shared, g_object_ref(self));
}

static void
turn_camera(
	LatticeLrgBackend *self,
	LatticeCall       *call
){
	gboolean on = !lattice_call_get_camera_enabled(call);

	lattice_call_set_camera_enabled(call, on);
	if (on && lattice_call_get_camera_enabled(call))
		lattice_lrg_set_status(self, "Your camera is on: everyone in the call can see you");
}

/* ── the devices ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeCall *call;
	gulong       ids[2];
} Devices;

static GListModel *
devices_of(
	LatticeCall *call,
	guint        which
){
	return which == 0 ? lattice_call_get_microphones(call) : lattice_call_get_cameras(call);
}

static void
devices_fill(
	LatticeLrgForm *form
){
	static const gchar *titles[] = { "Microphone", "Camera" };
	Devices *d = form->data;
	guint which;
	guint i;

	for (which = 0; which < 2; which++)
	{
		GListModel *list = devices_of(d->call, which);

		if (which == 1 && lattice_call_get_intent(d->call) != LATTICE_CALL_INTENT_VIDEO)
			break;
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, titles[which], NULL);
		if (g_list_model_get_n_items(list) == 0)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "None found: the system's own is used.", NULL);
		for (i = 0; i < g_list_model_get_n_items(list); i++)
		{
			g_autoptr(LatticeCallDevice) device = g_list_model_get_item(list, i);
			g_autofree gchar *id = g_strdup_printf("%u:%u", which, i);

			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_call_device_get_name(device), NULL,
			                           lattice_call_device_get_selected(device) ? "used" : NULL);
		}
	}
}

static void
devices_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Devices *d = form->data;
	guint which = id[0] == '1' ? 1 : 0;
	g_autoptr(LatticeCallDevice) device = g_list_model_get_item(devices_of(d->call, which), (guint)atoi(id + 2));
	g_autoptr(GError) error = NULL;

	if (device == NULL || lattice_call_device_get_selected(device))
		return;
	if (!lattice_call_select_device(d->call, device, &error) ||
	    !lattice_config_set_string(form->self->config, which == 1 ? "calls.video_device" : "calls.audio_device",
	                               lattice_call_device_get_name(device), &error))
	{
		lattice_lrg_form_say(form, error->message);
		return;
	}
	lattice_config_save_in_background(form->self->config);
	lattice_lrg_form_say(form, "It is used from the next call on");
	lattice_lrg_form_update(form);
}

static void
devices_closed(
	LatticeLrgForm *form
){
	Devices *d = form->data;
	guint which;

	for (which = 0; which < 2; which++)
		g_clear_signal_handler(&d->ids[which], devices_of(d->call, which));
}

static void
devices_free(
	gpointer data
){
	g_object_unref(((Devices *)data)->call);
	g_free(data);
}

static const LatticeLrgFormFuncs devices_funcs = {
	.name = "call-devices", .fill = devices_fill, .act = devices_act, .closed = devices_closed
};

static void
open_devices(
	LatticeLrgBackend *self,
	LatticeCall       *call
){
	Devices *d = g_new0(Devices, 1);
	LatticeLrgForm *form;
	guint which;

	d->call = g_object_ref(call);
	form = lattice_lrg_open_form(self, &devices_funcs, "Microphone and camera", d, devices_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	/* they are looked for on a worker and come later */
	for (which = 0; which < 2; which++)
		d->ids[which] = g_signal_connect_swapped(devices_of(call, which), "items-changed", G_CALLBACK(lattice_lrg_form_update), form);
}

/* ── drawing ──────────────────────────────────────────────────────────── */

/* A frame that fills its place, its middle; FALSE when there is none to draw. */
static gboolean
paint_frame(
	LatticeLrgBackend      *self,
	LrgPaintList           *list,
	LatticeCallParticipant *participant,
	gboolean                screen,
	gboolean                whole,
	gfloat                  x,
	gfloat                  y,
	gfloat                  width,
	gfloat                  height,
	gfloat                  radius
){
	g_autofree gchar *key = g_strdup_printf("call:%s:%p", screen ? "screen" : "camera", (gpointer)participant);
	guint w = 0;
	guint h = 0;
	guint stride = 0;
	g_autoptr(GBytes) frame = screen ? lattice_call_participant_get_screen_frame(participant, &w, &h, &stride)
	                          : lattice_call_participant_get_frame(participant, &w, &h, &stride);
	GrlTexture *texture = frame != NULL ? lattice_lrg_media_frame(self, key, frame, w, h, stride) : NULL;

	if (texture == NULL)
		return FALSE;
	if (whole)
	{
		gfloat fit = MIN(width / (gfloat)w, height / (gfloat)h);
		gfloat fw = (gfloat)w * fit;
		gfloat fh = (gfloat)h * fit;

		lrg_paint_list_image(list, texture, NULL, x + (width - fw) * 0.5f, y + (height - fh) * 0.5f, fw, fh, radius, NULL);
	}
	else
	{
		LatticeLrgTile part = lattice_lrg_picture_cover((gdouble)w, (gdouble)h, (gdouble)width, (gdouble)height);
		GrlRectangle source;

		source.x = (gfloat)part.x;
		source.y = (gfloat)part.y;
		source.width = (gfloat)part.width;
		source.height = (gfloat)part.height;
		lrg_paint_list_image(list, texture, &source, x, y, width, height, radius, NULL);
	}
	return TRUE;
}

/* Rings that run outwards from a point: somebody calls, or is being reached. */
static void
paint_waves(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             cx,
	gfloat             cy,
	gfloat             radius
){
	guint i;

	if (!self->effects.animations)
		return;
	for (i = 0; i < 3; i++)
	{
		gdouble t = fmod(self->clock * 0.55 + (gdouble)i / 3.0, 1.0);
		gfloat r = radius * (1.0f + 1.1f * (gfloat)t);
		GrlColor c = lattice_lrg_color(self->palette.highlight, 0.5 * (1.0 - t));

		lrg_paint_list_border(list, cx - r, cy - r, r * 2.0f, r * 2.0f, r, 2.0f, &c);
	}
}

static void
paint_tile(
	LatticeLrgView         *view,
	LrgPaintList           *list,
	LatticeCall            *call,
	LatticeCallParticipant *p,
	gfloat                  x,
	gfloat                  y,
	gfloat                  width,
	gfloat                  height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *c = &self->palette;
	const gchar *shown = lattice_call_participant_get_display_name(p);
	const gchar *name = lattice_call_participant_get_is_local(p) ? "You" : shown;
	gboolean muted = lattice_call_participant_get_audio_muted(p);
	gboolean speaking = lattice_call_participant_get_speaking(p) && !muted;
	gboolean video;
	GrlColor bg = lattice_lrg_color(lattice_lrg_mix(c->panel, c->accent, 0.10), 0.92);
	GrlColor line = lattice_lrg_color(speaking ? c->highlight : c->dim, speaking ? 1.0 : 0.22);
	GrlColor pill = lattice_lrg_color(c->background[0], 0.72);
	GrlColor fg = lattice_lrg_color(c->text, 1.0);
	gfloat radius = MIN(18.0f, height * 0.15f);
	gfloat label;
	gfloat at;

	/* who speaks glows, a little more and less as a voice does */
	if (speaking && self->effects.bloom)
	{
		GrlColor glow = lattice_lrg_color(c->highlight, self->effects.animations ? 0.45 + 0.2 * sin(self->clock * 7.0) : 0.5);

		lrg_paint_list_shadow(list, x, y, width, height, radius, 22.0f, 1.0f, 0.0f, 0.0f, &glow);
	}
	lrg_paint_list_rect(list, x, y, width, height, radius, &bg);
	video = !lattice_call_participant_get_video_muted(p) &&
	        paint_frame(self, list, p, FALSE, FALSE, x, y, width, height, radius);
	if (!video)
	{
		gfloat size = CLAMP(MIN(width, height) * 0.42f, 28.0f, 120.0f);

		if (lattice_call_get_state(call) == LATTICE_CALL_STATE_CONNECTING)
			paint_waves(self, list, x + width * 0.5f, y + height * 0.5f, size * 0.5f);
		lattice_lrg_paint_avatar(self, list, lattice_call_participant_get_user_id(p), shown,
		                         lattice_call_participant_get_avatar_mxc(p), x + (width - size) * 0.5f, y + (height - size) * 0.5f, size);
	}
	lrg_paint_list_border(list, x, y, width, height, radius, speaking ? 2.5f : 1.0f, &line);
	/* the name, and whether they are heard */
	label = MIN(lattice_lrg_label_width(self, name, 12.5f, LRG_FACE_BOLD), MAX(20.0f, width - 60.0f));
	at = x + 10.0f;
	lrg_paint_list_rect(list, at, y + height - 34.0f, label + 18.0f + (muted ? 20.0f : 0.0f), 24.0f, 12.0f, &pill);
	at += 9.0f;
	if (muted)
	{
		GrlColor off = lattice_lrg_color(c->error, 1.0);

		lattice_lrg_paint_glyph(list, LATTICE_LRG_GLYPH_MICROPHONE_OFF, at + 6.0f, y + height - 22.0f, 0.75f, &off);
		at += 20.0f;
	}
	lattice_lrg_paint_label(self, list, name, at, y + height - 31.0f, label + 1.0f, 12.5f, LRG_FACE_BOLD, &fg);
	/* never more than the library verified */
	if (!lattice_call_participant_get_is_local(p) && lattice_call_participant_get_encrypted(p))
	{
		gboolean verified = lattice_call_participant_get_trust(p) == LATTICE_TRUST_LEVEL_VERIFIED;
		GrlColor shield = lattice_lrg_color(verified ? c->success : c->warning, 1.0);

		lrg_paint_list_circle(list, x + width - 22.0f, y + 22.0f, 12.0f, &pill);
		lrg_paint_list_icon(list, verified ? LRG_ICON_LOCK : LRG_ICON_WARNING, x + width - 29.0f, y + 15.0f, 14.0f, 1.7f, &shield);
	}
}

/* One of the round buttons; @on is lit, @bad is red. */
static void
paint_control(
	LatticeLrgView  *view,
	LrgPaintList    *list,
	LatticeLrgGlyph  glyph,
	LrgIcon          icon,
	gfloat           x,
	gfloat           y,
	gboolean         on,
	gboolean         bad,
	gfloat           size,
	gint             id
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	gboolean over = lattice_lrg_view_hit(view, x, y, size, size, id, NULL);
	LatticeLrgRgb base = bad ? p->error : on ? p->accent : p->text;
	GrlColor bg = lattice_lrg_color(base, bad || on ? (over ? 1.0 : 0.88) : over ? 0.22 : 0.12);
	GrlColor fg = lattice_lrg_color(bad ? (LatticeLrgRgb){ 255, 255, 255 } : on ? p->on_accent : p->text, 1.0);

	if ((bad || on) && self->effects.bloom)
	{
		GrlColor glow = lattice_lrg_color(base, over ? 0.7 : 0.4);

		lrg_paint_list_shadow(list, x, y, size, size, size * 0.5f, over ? 20.0f : 12.0f, 0.0f, 0.0f, 0.0f, &glow);
	}
	lrg_paint_list_rect(list, x, y, size, size, size * 0.5f, &bg);
	if (icon != LRG_ICON_NONE)
		lrg_paint_list_icon(list, icon, x + size * 0.5f - 10.0f, y + size * 0.5f - 10.0f, 20.0f, 2.0f, &fg);
	else
		lattice_lrg_paint_glyph(list, glyph, x + size * 0.5f, y + size * 0.5f, size / 43.0f, &fg);
}

static void
view_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	LatticeCall *call = view->pane->call;
	const LatticeLrgPalette *p = &self->palette;
	GListModel *people;
	LatticeCallParticipant *presenter;
	g_autofree gchar *line = NULL;
	gboolean video;
	gboolean encrypted;
	GrlColor state;
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	gfloat area = y + STATUS;
	gfloat room = height - STATUS - CONTROLS;
	gfloat inner = width - PAD * 2.0f;
	gfloat w;
	gfloat at;
	gfloat round;
	gfloat step;
	guint n;
	guint i;

	if (call == NULL)
		return;
	people = lattice_call_get_participants(call);
	n = g_list_model_get_n_items(people);
	video = lattice_call_get_intent(call) == LATTICE_CALL_INTENT_VIDEO;
	encrypted = lattice_call_get_encrypted(call);
	state = lattice_lrg_color(encrypted ? p->success : p->error, 1.0);

	/* "End-to-end encrypted · Video call · 4 people", and a recording for as long as it lasts */
	line = lattice_lrg_call_describe(call);
	w = MIN(inner - 24.0f, lattice_lrg_label_width(self, line, 13.0f, LRG_FACE_REGULAR));
	at = x + (width - w - 22.0f) * 0.5f;
	lrg_paint_list_icon(list, encrypted ? LRG_ICON_LOCK : LRG_ICON_WARNING, at, y + 13.0f, 14.0f, 1.7f, &state);
	lattice_lrg_paint_label(self, list, line, at + 22.0f, y + 12.0f, w + 1.0f, 13.0f, LRG_FACE_REGULAR, &dim);

	presenter = lattice_call_get_presenter(call);
	if (presenter != NULL && room > ROW + 80.0f)
	{
		g_autofree gchar *notice = lattice_call_dup_screen_share_notice(call);
		GrlColor black = lattice_lrg_color((LatticeLrgRgb){ 0, 0, 0 }, 0.55);
		GrlColor fg = lattice_lrg_color(p->text, 1.0);
		gfloat stage = room - ROW - 12.0f;

		lrg_paint_list_rect(list, x + PAD, area, inner, stage, 14.0f, &black);
		(void)paint_frame(self, list, presenter, TRUE, TRUE, x + PAD, area, inner, stage, 4.0f);
		if (notice != NULL)
		{
			GrlColor pill = lattice_lrg_color(p->background[0], 0.78);
			gfloat l = MIN(inner - 40.0f, lattice_lrg_label_width(self, notice, 12.5f, LRG_FACE_BOLD));

			lrg_paint_list_rect(list, x + PAD + 12.0f, area + stage - 38.0f, l + 20.0f, 26.0f, 13.0f, &pill);
			lattice_lrg_paint_label(self, list, notice, x + PAD + 22.0f, area + stage - 34.0f, l + 1.0f, 12.5f, LRG_FACE_BOLD, &fg);
		}
		area += stage + 12.0f;
		room = ROW;
	}
	else
		presenter = NULL;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) who = g_list_model_get_item(people, i);
		LatticeLrgTile t = lattice_lrg_call_place(n, i, presenter != NULL, (gdouble)inner, (gdouble)room, 12.0);

		if (t.width > 4.0 && t.height > 4.0)
			paint_tile(view, list, call, who, x + PAD + (gfloat)t.x, area + (gfloat)t.y, (gfloat)t.width, (gfloat)t.height);
	}

	/* what one can do */
	i = video ? 6 : 5;
	/* all of them, however narrow the pane is */
	round = MIN(ROUND, (width - 16.0f) / ((gfloat)i * 1.23f));
	step = round * 1.23f;
	at = x + (width - (gfloat)i * step + step - round) * 0.5f;
	y += height - CONTROLS + 12.0f;
	paint_control(view, list, lattice_call_get_microphone_muted(call) ? LATTICE_LRG_GLYPH_MICROPHONE_OFF : LATTICE_LRG_GLYPH_MICROPHONE,
	              LRG_ICON_NONE, at, y, !lattice_call_get_microphone_muted(call), FALSE, round, HIT_MIC);
	at += step;
	if (video)
	{
		paint_control(view, list, lattice_call_get_camera_enabled(call) ? LATTICE_LRG_GLYPH_CAMERA : LATTICE_LRG_GLYPH_CAMERA_OFF,
		              LRG_ICON_NONE, at, y, lattice_call_get_camera_enabled(call), FALSE, round, HIT_CAMERA);
		at += step;
	}
	paint_control(view, list, LATTICE_LRG_GLYPH_SCREEN, LRG_ICON_NONE, at, y, lattice_call_get_screen_sharing(call), FALSE, round, HIT_SHARE);
	at += step;
	paint_control(view, list, LATTICE_LRG_GLYPH_SMILE, LRG_ICON_GEAR, at, y, FALSE, FALSE, round, HIT_DEVICES);
	at += step;
	paint_control(view, list, LATTICE_LRG_GLYPH_SMILE, LRG_ICON_MENU, at, y, FALSE, FALSE, round, HIT_CHAT);
	at += step;
	paint_control(view, list, LATTICE_LRG_GLYPH_HANG_UP, LRG_ICON_NONE, at, y, FALSE, TRUE, round, HIT_HANG_UP);
}

/* What the status line says; also for tests. */
gchar *
lattice_lrg_call_describe(
	LatticeCall *call
){
	GString *s = g_string_new(lattice_call_get_encryption_label(call));
	guint n = g_list_model_get_n_items(lattice_call_get_participants(call));

	if (lattice_call_get_recording(call))
		g_string_append(s, " \xc2\xb7 \xe2\x97\x8f Recording for AI notes");
	switch (lattice_call_get_state(call))
	{
	case LATTICE_CALL_STATE_CONNECTING:
		g_string_append(s, " \xc2\xb7 Connecting\xe2\x80\xa6");
		break;
	case LATTICE_CALL_STATE_RECONNECTING:
		g_string_append(s, " \xc2\xb7 Reconnecting\xe2\x80\xa6");
		break;
	case LATTICE_CALL_STATE_CONNECTED:
		g_string_append_printf(s, " \xc2\xb7 %s call \xc2\xb7 %u %s",
		                       lattice_call_get_intent(call) == LATTICE_CALL_INTENT_VIDEO ? "Video" : "Voice", n,
		                       n == 1 ? "person" : "people");
		break;
	case LATTICE_CALL_STATE_IDLE:
	case LATTICE_CALL_STATE_ENDED:
	case LATTICE_CALL_STATE_FAILED:
	default:
		break;
	}
	return g_string_free(s, FALSE);
}

static gboolean
view_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	LatticeCall *call = view->pane->call;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit == NULL || call == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_MIC:
		lattice_call_set_microphone_muted(call, !lattice_call_get_microphone_muted(call));
		break;
	case HIT_CAMERA:
		turn_camera(self, call);
		break;
	case HIT_SHARE:
		share_screen(self, call, !lattice_call_get_screen_sharing(call));
		break;
	case HIT_DEVICES:
		open_devices(self, call);
		break;
	case HIT_CHAT:
		view->pane->call_aside = TRUE;
		lattice_lrg_shell_relayout(self);
		break;
	case HIT_HANG_UP:
		lattice_call_hang_up(call);
		break;
	default:
		return FALSE;
	}
	lattice_lrg_wake(self);
	return TRUE;
}

/* ── the strip under a pane's header ──────────────────────────────────── */

/* The call it is about, and whether the user is in it. */
static LatticeCall *
strip_call(
	LatticeLrgPane *pane,
	gboolean       *joined
){
	LatticeCall *active = lattice_app_get_active_call(pane->self->app);

	*joined = active != NULL;
	if (active != NULL)
		return lattice_lrg_call_is_shown(pane) ? NULL : active;
	if (pane->call != NULL && pane->thread_root == NULL && lattice_call_get_available(pane->call) &&
	    lattice_call_get_ongoing(pane->call))
		return pane->call;
	return NULL;
}

static gfloat
strip_measure(
	LatticeLrgView *view,
	gfloat          width
){
	gboolean joined;

	(void)width;
	return view->lattice->app != NULL && strip_call(view->pane, &joined) != NULL ? STRIP : 0.0f;
}

static void
strip_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	gboolean joined;
	LatticeCall *call = strip_call(view->pane, &joined);
	g_autofree gchar *title = NULL;
	g_autofree gchar *under = NULL;
	GrlColor bg = lattice_lrg_color(p->accent, 0.18);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor dot = lattice_lrg_color(p->success, self->effects.animations ? 0.65 + 0.35 * sin(self->clock * 3.0) : 1.0);
	gfloat left = x + 24.0f;
	gfloat right = x + width - 22.0f;

	if (call == NULL || height < STRIP * 0.5f)
		return;
	lrg_paint_list_rect(list, x + 12.0f, y + 6.0f, width - 24.0f, height - 10.0f, 14.0f, &bg);
	if (joined)
	{
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, lattice_call_get_room_id(call));
		LatticeCallParticipant *focus = lattice_call_get_focus(call);
		gboolean here = call == view->pane->call;

		title = here ? g_strdup("You are in this room's call")
		        : g_strdup_printf("You are in a call in %s", room != NULL ? lattice_room_list_item_get_name(room) : "another room");
		under = lattice_call_dup_summary(call);
		/* the call, small and live */
		if (focus != NULL && width > 420.0f &&
		    ((lattice_call_participant_get_has_screen_share(focus) &&
		      paint_frame(self, list, focus, TRUE, FALSE, x + 18.0f, y + 10.0f, 68.0f, height - 18.0f, 8.0f)) ||
		     (!lattice_call_participant_get_video_muted(focus) &&
		      paint_frame(self, list, focus, FALSE, FALSE, x + 18.0f, y + 10.0f, 68.0f, height - 18.0f, 8.0f))))
			left += 72.0f;
		right -= 38.0f;
		(void)lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_HANG_UP, right, y + 12.0f, 36.0f, HIT_HANG_UP);
		right -= 38.0f;
		(void)lattice_lrg_paint_tool(view, list, lattice_call_get_microphone_muted(call) ? LATTICE_LRG_GLYPH_MICROPHONE_OFF
		                             : LATTICE_LRG_GLYPH_MICROPHONE, right, y + 12.0f, 36.0f, HIT_MIC);
		right -= 84.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Return", right, y + 14.0f, 76.0f, 32.0f, TRUE, HIT_RETURN);
	}
	else
	{
		title = lattice_call_dup_summary(call);
		under = g_strdup(lattice_call_get_encryption_label(call));
		right -= 88.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, width > 420.0f ? "With video" : "Video", right, y + 14.0f, 86.0f, 32.0f, TRUE,
		                         HIT_VIDEO);
		right -= 64.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Join", right, y + 14.0f, 56.0f, 32.0f, FALSE, HIT_VOICE);
	}
	lrg_paint_list_circle(list, left + 4.0f, y + height * 0.5f, 4.0f, &dot);
	left += 18.0f;
	if (right - left > 30.0f)
	{
		lattice_lrg_paint_label(self, list, title, left, y + 14.0f, right - left - 8.0f, 13.5f, LRG_FACE_BOLD, &fg);
		lattice_lrg_paint_label(self, list, under, left, y + 33.0f, right - left - 8.0f, 12.0f, LRG_FACE_REGULAR, &dim);
	}
}

static gboolean
strip_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);
	gboolean joined;
	LatticeCall *call = strip_call(view->pane, &joined);

	if (hit == NULL || call == NULL)
		return FALSE;
	switch (hit->id)
	{
	case HIT_RETURN:
		lattice_lrg_call_return(self);
		break;
	case HIT_MIC:
		lattice_call_set_microphone_muted(call, !lattice_call_get_microphone_muted(call));
		break;
	case HIT_HANG_UP:
		lattice_call_hang_up(call);
		break;
	case HIT_VOICE:
	case HIT_VIDEO:
		lattice_lrg_call_join(self, call, hit->id == HIT_VIDEO ? LATTICE_CALL_INTENT_VIDEO : LATTICE_CALL_INTENT_AUDIO, FALSE);
		break;
	default:
		return FALSE;
	}
	lattice_lrg_wake(self);
	return TRUE;
}

/* To the call the user is in, wherever it is. */
void
lattice_lrg_call_return(
	LatticeLrgBackend *self
){
	LatticeCall *active = lattice_app_get_active_call(self->app);

	if (active == NULL)
	{
		lattice_lrg_set_status(self, "You are in no call");
		return;
	}
	lattice_lrg_close_theatre(self);
	lattice_lrg_open_room(self, lattice_call_get_room_id(active));
	self->pane->call_aside = FALSE;
	lattice_lrg_voice_covered(self, NULL);
	lattice_lrg_shell_relayout(self);
}

/* ── the card over the window ─────────────────────────────────────────── */

/* Under the lock, a large video or a picture nothing else says that there is
 * a call: only that there is one, not with whom. */
static gboolean
card_is_about_active(
	LatticeLrgBackend *self
){
	return (lattice_lrg_is_locked(self) || lattice_lrg_theatre_is_open(self) || lattice_lrg_viewer_is_open(self)) &&
	       lattice_app_get_active_call(self->app) != NULL;
}

gboolean
lattice_lrg_call_card_is_shown(
	LatticeLrgBackend *self
){
	return self->app != NULL && (card_is_about_active(self) || (self->incoming_call != NULL && !lattice_lrg_is_locked(self)));
}

static void
card_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor glow = lattice_lrg_color(p->highlight, self->effects.animations ? 0.45 + 0.25 * sin(self->clock * 4.0) : 0.5);
	gfloat right = x + width - 14.0f - ROUND;

	if (!lattice_lrg_call_card_is_shown(self))
		return;
	if (self->effects.bloom)
		lrg_paint_list_shadow(list, x, y, width, height, 20.0f, 26.0f, 0.0f, 0.0f, 0.0f, &glow);
	lattice_lrg_paint_sheet(self, list, x, y, width, height);
	if (card_is_about_active(self))
	{
		LatticeCall *call = lattice_app_get_active_call(self->app);
		gboolean muted = lattice_call_get_microphone_muted(call);

		paint_control(view, list, LATTICE_LRG_GLYPH_HANG_UP, LRG_ICON_NONE, right, y + (height - ROUND) * 0.5f, FALSE, TRUE, ROUND, HIT_HANG_UP);
		right -= ROUND + 10.0f;
		paint_control(view, list, muted ? LATTICE_LRG_GLYPH_MICROPHONE_OFF : LATTICE_LRG_GLYPH_MICROPHONE, LRG_ICON_NONE, right,
		              y + (height - ROUND) * 0.5f, !muted, FALSE, ROUND, HIT_MIC);
		lattice_lrg_paint_label(self, list, "You are in a call", x + 20.0f, y + 18.0f, right - x - 28.0f, 15.0f, LRG_FACE_BOLD, &fg);
		lattice_lrg_paint_label(self, list, muted ? "Your microphone is muted" : "Your microphone is open", x + 20.0f, y + 40.0f,
		                        right - x - 28.0f, 12.5f, LRG_FACE_REGULAR, &dim);
		return;
	}
	{
		LatticeCall *call = self->incoming_call;
		const gchar *room_id = lattice_call_get_room_id(call);
		LatticeRoomListItem *room = lattice_room_list_model_lookup(self->rooms, room_id);
		gboolean video = lattice_call_get_ring_intent(call) == LATTICE_CALL_INTENT_VIDEO;
		gboolean direct = room == NULL || (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_DM) != 0;
		const gchar *caller = lattice_call_get_caller_id(call);
		const gchar *mxc = NULL;
		GListModel *members = lattice_app_get_members(self->app, room_id);
		g_autofree gchar *under = g_strdup_printf("Incoming %s call%s%s", video ? "video" : "voice", direct ? "" : " \xc2\xb7 ",
		                                          direct ? "" : lattice_room_list_item_get_name(room));
		guint i;

		for (i = 0; members != NULL && mxc == NULL && i < g_list_model_get_n_items(members); i++)
		{
			g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

			if (g_strcmp0(lattice_member_get_user_id(m), caller) == 0)
			{
				mxc = lattice_member_get_avatar_mxc(m);
				break;
			}
		}
		paint_waves(self, list, x + 42.0f, y + height * 0.5f, 24.0f);
		lattice_lrg_paint_avatar(self, list, caller != NULL ? caller : room_id, lattice_call_get_caller_name(call), mxc, x + 18.0f,
		                         y + (height - 48.0f) * 0.5f, 48.0f);
		paint_control(view, list, video ? LATTICE_LRG_GLYPH_CAMERA : LATTICE_LRG_GLYPH_PHONE, LRG_ICON_NONE, right,
		              y + (height - ROUND) * 0.5f, TRUE, FALSE, ROUND, HIT_ACCEPT);
		right -= ROUND + 10.0f;
		paint_control(view, list, LATTICE_LRG_GLYPH_HANG_UP, LRG_ICON_NONE, right, y + (height - ROUND) * 0.5f, FALSE, TRUE, ROUND, HIT_DECLINE);
		lattice_lrg_paint_label(self, list, lattice_call_get_caller_name(call), x + 80.0f, y + 20.0f, right - x - 88.0f, 16.0f,
		                        LRG_FACE_BOLD, &fg);
		lattice_lrg_paint_label(self, list, under, x + 80.0f, y + 42.0f, right - x - 88.0f, 12.5f, LRG_FACE_REGULAR, &dim);
	}
}

static void on_incoming_ringing(GObject *call, GParamSpec *pspec, gpointer user_data);

static void
stop_ringing(
	LatticeLrgBackend *self
){
	if (self->incoming_call == NULL)
		return;
	g_signal_handlers_disconnect_by_func(self->incoming_call, on_incoming_ringing, self);
	g_clear_object(&self->incoming_call);
	if (self->app != NULL)
	{
		lattice_lrg_call_hidden_changed(self);
		lattice_lrg_shell_relayout(self);
	}
}

static gboolean
card_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);
	LatticeCall *active = lattice_app_get_active_call(self->app);

	if (hit == NULL)
		return lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN;
	if (hit->id == HIT_MIC && active != NULL)
		lattice_call_set_microphone_muted(active, !lattice_call_get_microphone_muted(active));
	else if (hit->id == HIT_HANG_UP && active != NULL)
		lattice_call_hang_up(active);
	else if (hit->id == HIT_ACCEPT || hit->id == HIT_DECLINE)
		lattice_lrg_call_answer(self, hit->id == HIT_ACCEPT);
	lattice_lrg_wake(self);
	return TRUE;
}

/* Answers whoever rings, or tells them no. */
void
lattice_lrg_call_answer(
	LatticeLrgBackend *self,
	gboolean           accept
){
	g_autoptr(LatticeCall) call = NULL;
	g_autoptr(GError) error = NULL;

	if (self->incoming_call == NULL || lattice_lrg_is_locked(self))
	{
		lattice_lrg_set_status(self, "Nobody is calling");
		return;
	}
	call = g_object_ref(self->incoming_call);
	stop_ringing(self);
	if (accept)
		lattice_lrg_call_join(self, call, lattice_call_get_ring_intent(call), TRUE);
	else if (!lattice_call_decline(call, &error))
		lattice_lrg_set_status(self, error->message);
}

static const LatticeLrgViewFuncs view_funcs = { NULL, NULL, view_paint, NULL, NULL, view_event };
static const LatticeLrgViewFuncs strip_funcs = { strip_measure, NULL, strip_paint, NULL, NULL, strip_event };
static const LatticeLrgViewFuncs card_funcs = { NULL, NULL, card_paint, NULL, NULL, card_event };

/* ── following the calls ──────────────────────────────────────────────── */

/* Every participant's frames and state draw the window again. */
static void
watch(
	LatticeLrgBackend *self,
	LatticeCall       *call
){
	GListModel *people = lattice_call_get_participants(call);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(people); i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(people, i);

		g_signal_handlers_disconnect_by_data(p, self);
		g_signal_connect_object(p, "notify", G_CALLBACK(lattice_lrg_wake), self, G_CONNECT_SWAPPED);
		g_signal_connect_object(p, "frame", G_CALLBACK(lattice_lrg_wake), self, G_CONNECT_SWAPPED);
		g_signal_connect_object(p, "screen-frame", G_CALLBACK(lattice_lrg_wake), self, G_CONNECT_SWAPPED);
	}
}

static void
on_people(
	GListModel *people,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgPane *pane = user_data;

	(void)people;
	(void)position;
	if (added > 0)
		watch(pane->self, pane->call);
	/* somebody came: a few sparks where they will be */
	if (added > removed && lattice_lrg_call_is_shown(pane) && lattice_call_get_state(pane->call) == LATTICE_CALL_STATE_CONNECTED)
	{
		LrgWidget *view = LRG_WIDGET(pane->call_view);

		lattice_lrg_burst(pane->self, LRG_BURST_RECEIVE, lrg_widget_get_world_x(view) + lrg_widget_get_width(view) * 0.5f,
		                  lrg_widget_get_world_y(view) + lrg_widget_get_height(view) * 0.5f);
	}
	if (removed > 0)
		lattice_lrg_media_frames_clear(pane->self, "call:");
	lattice_lrg_wake(pane->self);
}

static void
on_call_notify(
	LatticeLrgPane *pane
){
	lattice_lrg_shell_relayout(pane->self);
}

/* @pane shows another room, or none, or is going. */
void
lattice_lrg_call_room_changed(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LatticeCall *call = pane->room_id != NULL && self->app != NULL ? lattice_app_get_call(self->app, pane->room_id) : NULL;

	if (pane->call != NULL)
	{
		g_signal_handlers_disconnect_by_data(pane->call, pane);
		g_signal_handlers_disconnect_by_data(lattice_call_get_participants(pane->call), pane);
	}
	if (call != pane->call)
		pane->call_aside = FALSE;
	g_set_object(&pane->call, call);
	if (call == NULL)
		return;
	g_signal_connect_swapped(call, "notify", G_CALLBACK(on_call_notify), pane);
	g_signal_connect(lattice_call_get_participants(call), "items-changed", G_CALLBACK(on_people), pane);
	watch(self, call);
}

/* Whether @pane is taken by the call the user is in. */
gboolean
lattice_lrg_call_is_shown(
	LatticeLrgPane *pane
){
	return pane->call != NULL && pane->thread_root == NULL && !pane->call_aside && lattice_call_get_joined(pane->call);
}

static void
on_incoming_ringing(
	GObject    *call,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	if (!lattice_call_get_ringing(LATTICE_CALL(call)))
		stop_ringing(user_data);
}

static void
on_incoming(
	LatticeApp  *app,
	LatticeCall *call,
	gpointer     user_data
){
	LatticeLrgBackend *self = user_data;

	(void)app;
	if (!lattice_call_get_ringing(call))
		return;
	stop_ringing(self);
	self->incoming_call = g_object_ref(call);
	g_signal_connect(call, "notify::ringing", G_CALLBACK(on_incoming_ringing), self);
	lattice_lrg_call_hidden_changed(self);
	lattice_lrg_shell_relayout(self);
}

/* Who comes and goes while no pane shows the call's room: the strip has their picture. */
static void
on_active_people(
	GListModel *people,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgBackend *self = user_data;

	(void)people;
	(void)position;
	if (added > 0 && self->active_call != NULL)
		watch(self, self->active_call);
	if (removed > 0)
		lattice_lrg_media_frames_clear(self, "call:");
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_call_hidden_changed:
 *
 * With the window in the tray a notification stands for what the window
 * would show: that a call goes on, or that somebody rings; no name.  A call
 * that cannot be told of that way ends: no microphone stays open in secret.
 */
void
lattice_lrg_call_hidden_changed(
	LatticeLrgBackend *self
){
	LatticeCall *active = self->app != NULL ? lattice_app_get_active_call(self->app) : NULL;
	LatticeCall *about = self->hidden ? (self->incoming_call != NULL ? self->incoming_call : active) : NULL;
	const gchar *room = about != NULL ? lattice_call_get_room_id(about) : NULL;
	LatticeNotifier *notifier = self->notifier != NULL ? LATTICE_NOTIFIER(self->notifier) : NULL;

	if (self->call_told != NULL && g_strcmp0(self->call_told, room) != 0)
	{
		if (notifier != NULL)
			lattice_notifier_withdraw(notifier, NULL, self->call_told);
		g_clear_pointer(&self->call_told, g_free);
	}
	if (about == NULL || self->call_told != NULL)
		return;
	{
		gboolean rings = about == self->incoming_call;
		g_autoptr(LatticeNotification) note = lattice_notification_new(NULL, room, NULL, rings ? "Somebody is calling" : "Your call goes on",
		                                                               rings ? "Open lattice to answer."
		                                                               : "lattice is in the tray, with your microphone. Open it to leave the call.",
		                                                               LATTICE_NOTIFICATION_REASON_MESSAGE);

		if (notifier != NULL && lattice_config_get_boolean(self->config, "notifications.enabled") &&
		    lattice_notifier_show(notifier, note, NULL))
			self->call_told = g_strdup(room);
		else if (!rings)
			lattice_call_hang_up(about);
	}
}

/*
 * tell_broken:
 *
 * The call the user was in broke off: its tiles go, so the status line says
 * why, and a notification that it did to who is not looking.  That one names
 * neither the room nor the reason, and the lock hides the reason too.
 */
static void
tell_broken(
	LatticeLrgBackend *self,
	LatticeCall       *call
){
	const gchar *why = lattice_call_get_error_message(call);
	g_autofree gchar *text = why != NULL && !lattice_lrg_is_locked(self) ? g_strdup_printf("The call ended: %s", why)
	                         : g_strdup("The call ended");
	g_autoptr(LatticeNotification) note = NULL;

	lattice_lrg_set_status(self, text);
	if ((!self->hidden && self->focused) || self->notifier == NULL || !lattice_config_get_boolean(self->config, "notifications.enabled"))
		return;
	note = lattice_notification_new(NULL, lattice_call_get_room_id(call), NULL, "Your call ended",
	                                "The connection was lost. Open lattice to call again.", LATTICE_NOTIFICATION_REASON_MESSAGE);
	(void)lattice_notifier_show(LATTICE_NOTIFIER(self->notifier), note, NULL);
}

/* Each turn of the loop: whether the user is in a call, for every pane to say so. */
void
lattice_lrg_call_follow(
	LatticeLrgBackend *self
){
	LatticeCall *active = self->app != NULL ? lattice_app_get_active_call(self->app) : NULL;
	g_autoptr(LatticeCall) over = NULL;

	/* a call another window joined, or a layout, may have covered a recording */
	if (active != NULL)
		lattice_lrg_voice_covered(self, NULL);
	if (active == self->active_call)
		return;
	if (self->active_call != NULL && lattice_call_get_state(self->active_call) == LATTICE_CALL_STATE_FAILED &&
	    self->call_joining != self->active_call && !self->call_end_told)
		over = g_object_ref(self->active_call);
	self->call_end_told = FALSE;
	if (self->active_call != NULL)
		g_signal_handlers_disconnect_by_func(lattice_call_get_participants(self->active_call), on_active_people, self);
	g_set_object(&self->active_call, active);
	if (active != NULL)
	{
		g_signal_connect(lattice_call_get_participants(active), "items-changed", G_CALLBACK(on_active_people), self);
		watch(self, active);
	}
	else
		lattice_lrg_media_frames_clear(self, "call:");
	/* it ended while the window is in the tray */
	lattice_lrg_call_hidden_changed(self);
	if (over != NULL && self->app != NULL)
		tell_broken(self, over);
	lattice_lrg_shell_relayout(self);
}

void
lattice_lrg_call_build_pane(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;

	pane->call_view = lattice_lrg_view_new(self, &view_funcs, NULL, NULL);
	pane->call_view->pane = pane;
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->call_view));
	g_object_unref(pane->call_view);
	pane->call_strip = lattice_lrg_view_new(self, &strip_funcs, NULL, NULL);
	pane->call_strip->pane = pane;
	lrg_container_add_child(LRG_CONTAINER(pane->chat), LRG_WIDGET(pane->call_strip));
	g_object_unref(pane->call_strip);
}

/* Over everything else, the lock's page too. */
void
lattice_lrg_call_build(
	LatticeLrgBackend *self
){
	self->call_card = lattice_lrg_view_new(self, &card_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->call_card));
	g_object_unref(self->call_card);
	g_signal_connect(self->app, "incoming-call", G_CALLBACK(on_incoming), self);
}

/* A page was put on top: the card goes above it again. */
void
lattice_lrg_call_raise_card(
	LatticeLrgBackend *self
){
	LatticeLrgView *card = self->call_card;

	if (card == NULL)
		return;
	g_object_ref(card);
	self->call_card = NULL;
	lrg_container_remove_child(LRG_CONTAINER(self->shell), LRG_WIDGET(card));
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(card));
	self->call_card = card;
	g_object_unref(card);
}

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;

	(void)lattice_call_leave_finish(LATTICE_CALL(source), result, NULL);
	self->leaving--;
}

/*
 * lattice_lrg_call_stop:
 *
 * The window goes: a call that nobody sees ends.  lattice_lrg_finish() gives
 * the leave a moment, or the others would see the user in the call until the
 * server notices.  Behind a daemon the call is the daemon's: another window
 * may show it, and it hangs up when the last one that does is gone.
 */
void
lattice_lrg_call_stop(
	LatticeLrgBackend *self
){
	LatticeCall *active = lattice_app_get_active_call(self->app);

	g_signal_handlers_disconnect_by_func(self->app, on_incoming, self);
	stop_ringing(self);
	if (self->active_call != NULL)
		g_signal_handlers_disconnect_by_func(lattice_call_get_participants(self->active_call), on_active_people, self);
	if (active != NULL && lattice_app_get_daemon_client(self->app) == NULL)
	{
		self->leaving++;
		lattice_call_leave_async(active, NULL, on_left, g_object_ref(self));
	}
	g_clear_object(&self->active_call);
	self->hidden = FALSE;
	lattice_lrg_call_hidden_changed(self);
}

/* ── the header's buttons, and what is typed ──────────────────────────── */

/* Draws them, to the left of @right; returns what is left. */
gfloat
lattice_lrg_call_paint_header(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          right,
	gfloat          y,
	gint            voice_id,
	gint            video_id
){
	LatticeCall *call = view->pane->call;

	if (call == NULL || view->pane->thread_root != NULL || !lattice_call_get_available(call) || lattice_call_get_joined(call) ||
	    lattice_call_get_ongoing(call))
		return right;
	(void)lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_CAMERA, right - 32.0f, y, 32.0f, video_id);
	(void)lattice_lrg_paint_tool(view, list, LATTICE_LRG_GLYPH_PHONE, right - 68.0f, y, 32.0f, voice_id);
	return right - 72.0f;
}

/*
 * lattice_lrg_call_command:
 *
 * /call, /videocall, /hangup, /mute, /camera, /answer, /decline and
 * /screenshare.  FALSE for any other command.
 */
gboolean
lattice_lrg_call_command(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *command,
	const gchar       *argument
){
	LatticeCall *call;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *word = g_strstrip(g_strdup(argument != NULL ? argument : ""));

	if (!lattice_call_is_command(command))
		return FALSE;
	call = room_id != NULL ? lattice_app_get_call(self->app, room_id) : NULL;
	/* the one the user is in, from wherever they say it */
	if (lattice_app_get_active_call(self->app) != NULL && strcmp(command, "call") != 0 && strcmp(command, "videocall") != 0 &&
	    strcmp(command, "answer") != 0 && strcmp(command, "decline") != 0)
		call = lattice_app_get_active_call(self->app);
	if (call == NULL)
		lattice_lrg_set_status(self, "There is no call in this room");
	else if (strcmp(command, "call") == 0 || strcmp(command, "videocall") == 0)
		lattice_lrg_call_join(self, call, strcmp(command, "videocall") == 0 ? LATTICE_CALL_INTENT_VIDEO : LATTICE_CALL_INTENT_AUDIO,
		                      FALSE);
	else if (strcmp(command, "answer") == 0 && lattice_call_get_ringing(call))
		lattice_lrg_call_join(self, call, lattice_call_get_ring_intent(call), TRUE);
	else if (strcmp(command, "screenshare") == 0)
	{
		if (*word != '\0' && g_ascii_strcasecmp(word, "on") != 0 && g_ascii_strcasecmp(word, "off") != 0)
			lattice_lrg_set_status(self, "/screenshare: expected on, off or nothing");
		else
			share_screen(self, call, *word == '\0' ? !lattice_call_get_screen_sharing(call) : g_ascii_strcasecmp(word, "on") == 0);
	}
	else if (!lattice_call_run_command(call, command, argument, &feedback, &error))
		lattice_lrg_set_status(self, error->message);
	else if (feedback != NULL)
		lattice_lrg_set_status(self, feedback);
	return TRUE;
}
