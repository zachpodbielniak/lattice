/* lattice-gtk-call.c - calls in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the GTK frontend draws of a LatticeCall (every decision is
 * liblattice's: src/call/):
 *
 *   header buttons   voice and video call buttons in the room header,
 *                    shown when lattice_call_get_available()
 *   the banner       over the transcript: "Alice and Carol are in the
 *                    call" with Join / Join with video, or "You are in a
 *                    call in <room>" with Return
 *   the call view    the chat's "call" page while the open room's call is
 *                    joined: the encryption line, a grid of rounded
 *                    participant tiles (video from the participant's RGBA
 *                    frames as a GdkMemoryTexture, else the avatar; a
 *                    name pill with a muted mark; a ring while speaking;
 *                    a shield on a remote device that is not verified)
 *                    and the controls (microphone, camera, screen share,
 *                    devices, hang up); while someone shares a screen
 *                    (lattice_call_get_presenter()), the shared screen
 *                    fills a large "stage" tile and the participants
 *                    shrink to a strip under it
 *   incoming         a card over the window: caller, accept, decline
 *
 * The camera never starts by itself (liblattice decides; a video join is
 * the user asking for it); turning it on shows a privacy toast.  Joining
 * an encrypted room's call that this session cannot encrypt asks first
 * (LATTICE_ERROR_NEEDS_CONFIRMATION) and is refused outright with
 * calls.allow_unencrypted off.  An older-style call that runs on another
 * server's call service asks first too (Join through <host> / Use my
 * server / Cancel); each answer checks again, so both questions can
 * follow one another.
 *
 * Screen sharing asks the desktop's ScreenCast portal through liblattice,
 * with this window as the picker's parent (an exported xdg-foreign handle
 * on Wayland); the frontend never captures anything itself.
 *
 * Screenshots (headless only): LATTICE_SCREENSHOT_CALL=video joins the
 * demo's call with video (Carol Diaz presents a test pattern),
 * =screenshare also shares this session's screen (the demo's test
 * pattern: no portal), =incoming makes the demo's direct chat ring; the
 * banner needs nothing but opening the demo's call room.
 */

#include "lattice-gtk-private.h"

#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif
#ifdef __ANDROID__
#include <libredroid-call.h>
#include <libredroid-screen.h>
#endif

/* a window less high than this has small tiles */
#define LOW_WINDOW (480)

/* One tile of the grid. */
typedef struct
{
	LatticeGtkCallView     *view;         /* owner */
	LatticeCallParticipant *participant;  /* ref */
	GtkWidget              *root;         /* GtkOverlay, the grid child */
	GtkWidget              *picture;
	GtkWidget              *avatar;
	GtkWidget              *ring;
	GtkWidget              *muted;
	GtkWidget              *name;
	GtkWidget              *shield;
	gulong                  notify_id;
	gulong                  frame_id;
} Tile;

struct _LatticeGtkCallView
{
	LatticeGtkChat *chat;
	GtkWidget      *root;
	GtkWidget      *status_icon;
	GtkWidget      *status_label;
	GtkWidget      *state_label;
	GtkWidget      *stage;                /* the presenter's screen, large */
	GtkWidget      *stage_picture;
	GtkWidget      *stage_caption;
	GtkWidget      *strip;                /* AdwClamp around the grid */
	GtkWidget      *grid;
	GtkWidget      *mic;
	GtkWidget      *camera;
	GtkWidget      *share;
	GtkWidget      *devices;
	GtkWidget      *devices_box;
	GPtrArray      *tiles;                /* Tile */
	LatticeCall    *call;                 /* ref, while bound */
	gboolean        upright;       /* the window is taller than wide */
	gboolean        low;           /* the window is a phone's on its side */
	gboolean        laid_narrow;   /* the tiles stand as in a narrow window */
	guint           relayout_id;   /* idle: they stand for the other shape */
	gulong          items_id;
	gulong          notify_id;
	LatticeCallParticipant *presenter;    /* ref: whose screen the stage shows */
	gulong          presenter_frame_id;
	gboolean        presenting;           /* the grid is a strip */
	gboolean        share_pending;        /* the desktop's picker is up */
};

static void update_stage(LatticeGtkCallView *view);

/* ── joining ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	LatticeCall       *call;     /* ref */
	LatticeCallIntent  intent;
	gboolean           accept;
} JoinRequest;

static void
join_request_free(
	JoinRequest *r
){
	g_object_unref(r->call);
	g_free(r);
}

static void ask_or_join(JoinRequest *r);

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JoinRequest *r;
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	r = user_data;
	self = r->self;
	if (!lattice_call_join_finish(LATTICE_CALL(source), result, &error) && self->window != NULL)
	{
		/* the library learned whose call server the call uses only now
		 * (nothing was sent, the call is still idle): ask */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			ask_or_join(r);
			return;
		}
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_gtk_toast(self, error->message);
	}
	join_request_free(r);
}

/* Starts the join; @r goes to its callback. */
static void
join_now(
	JoinRequest *r
){
	LatticeGtkBackend *self;

	self = r->self;
	lattice_gtk_call_track(self, r->call);
	if (r->accept)
		lattice_call_accept_async(r->call, NULL, on_joined, r);
	else
		lattice_call_join_async(r->call, r->intent, NULL, on_joined, r);
	lattice_gtk_tiles_foreach(self, lattice_gtk_call_update);
}

#ifdef __ANDROID__
/* Android's answers, one question after the other.  Without the
 * notification the call goes on, only its way back is not in the shade. */
static void
on_notifications_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JoinRequest *r = user_data;

	(void)libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL);
	if (r->self->window == NULL)
	{
		join_request_free(r);
		return;
	}
	join_now(r);
}

static void
on_camera_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JoinRequest *r = user_data;

	if (!libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL))
	{
		/* a call without a picture is still a call; an answer that the
		 * caller expects with video starts with the camera off */
		r->intent = LATTICE_CALL_INTENT_AUDIO;
		r->accept = FALSE;
		if (r->self->window != NULL)
			lattice_gtk_toast(r->self, "lattice may not use the camera: joining with voice only");
	}
	libredroid_request_permission_async(GTK_WINDOW(source), "notifications", NULL, on_notifications_answer, r);
}

static void
on_microphone_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	JoinRequest *r = user_data;
	LatticeCallIntent intent = r->accept ? lattice_call_get_ring_intent(r->call) : r->intent;

	if (!libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL))
	{
		if (r->self->window != NULL)
			lattice_gtk_toast(r->self, "A call needs the microphone: allow it in Android's settings for lattice");
		join_request_free(r);
		return;
	}
	if (intent == LATTICE_CALL_INTENT_VIDEO)
		libredroid_request_permission_async(GTK_WINDOW(source), "camera", NULL, on_camera_answer, r);
	else
		libredroid_request_permission_async(GTK_WINDOW(source), "notifications", NULL, on_notifications_answer, r);
}

/* Android says that a call runs (it keeps the microphone when the screen
 * goes off), and the library how the phone is held. */
static void
sync_phone(
	LatticeGtkBackend *self,
	LatticeCall       *call
){
	if (self->window == NULL)
		return;
	if (call == NULL || !lattice_call_get_joined(call))
	{
		libredroid_call_stop(GTK_WINDOW(self->window));
		return;
	}
	lattice_call_set_display_rotation(libredroid_display_rotation(GTK_WINDOW(self->window)));
	/* the device menu is filled before it opens: one that changes its size
	 * while Android puts it on the screen is closed again at once */
	(void)lattice_call_get_microphones(call);
	(void)lattice_call_get_cameras(call);
	libredroid_call_start(GTK_WINDOW(self->window), "In a call", lattice_call_get_camera_enabled(call));
}

static void
on_phone_turned(
	GdkSurface *surface,
	gint        width,
	gint        height,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)surface;
	(void)width;
	(void)height;
	if (self->window != NULL && self->active_call != NULL && lattice_call_get_joined(self->active_call))
		lattice_call_set_display_rotation(libredroid_display_rotation(GTK_WINDOW(self->window)));
}
#endif

/* Asks for what the phone's owner has to allow, then joins.  Takes @r. */
static void
start_join(
	JoinRequest *r
){
#ifdef __ANDROID__
	if (!lattice_app_get_demo(r->self->app) && r->self->window != NULL)
	{
		libredroid_request_permission_async(GTK_WINDOW(r->self->window), "microphone", NULL, on_microphone_answer, r);
		return;
	}
#endif
	join_now(r);
}

static void
on_unencrypted_answer(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	JoinRequest *r;

	(void)dialog;
	r = user_data;
	if (g_strcmp0(response, "join") == 0)
	{
		lattice_call_confirm_unencrypted(r->call);
		ask_or_join(r);
		return;
	}
	join_request_free(r);
}

static void
on_call_server_answer(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	JoinRequest *r;

	(void)dialog;
	r = user_data;
	if (g_strcmp0(response, "through") == 0)
		lattice_call_confirm_call_server(r->call);
	else if (g_strcmp0(response, "own") == 0)
		lattice_call_use_own_call_server(r->call);
	else
	{
		join_request_free(r);
		return;
	}
	/* the next question (encryption) may follow */
	ask_or_join(r);
}

/* The call server question: the host comes from a room event, so it is
 * shown as plain text (the dialog's body is not markup) and its
 * underscores are doubled in the button's mnemonic label. */
static void
ask_call_server(
	JoinRequest *r,
	const gchar *host
){
	LatticeGtkBackend *self;
	AdwDialog *dialog;
	g_autofree gchar *heading = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *label = NULL;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *escaped = NULL;

	self = r->self;
	parts = g_strsplit(host, "_", -1);
	escaped = g_strjoinv("__", parts);
	heading = g_strdup_printf("Join through %s?", host);
	body = g_strdup_printf("The people in this call use a call server at %s. Joining through it sends that "
	                       "server a token proving your Matrix ID. Your own server keeps it private, but the "
	                       "others may not hear or see you there.", host);
	label = g_strdup_printf("_Join Through %s", escaped);
	dialog = adw_alert_dialog_new(heading, body);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "_Cancel", "own", "_Use My Server",
	                               "through", label, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "through", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_call_server_answer), r);
	adw_dialog_present(dialog, self->window);
}

static void
on_direct_media_answer(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	JoinRequest *r = user_data;

	(void)dialog;
	if (g_strcmp0(response, "direct") != 0)
	{
		join_request_free(r);
		return;
	}
	lattice_call_confirm_direct_media(r->call);
	/* the next question (encryption) may follow */
	ask_or_join(r);
}

/* matrix.proxy is set, and calls do not go through it: @message says what
 * the others and the call server then see. */
static void
ask_direct_media(
	JoinRequest *r,
	const gchar *message
){
	AdwDialog *dialog = adw_alert_dialog_new("Connect without your proxy?", message);

	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "_Cancel", "direct", "Connect _Directly", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "direct", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_direct_media_answer), r);
	adw_dialog_present(dialog, r->self->window);
}

/*
 * ask_or_join:
 *
 * Asks liblattice whether the join may go ahead; each question it asks
 * (the call server first, then going around the proxy, then encryption)
 * is put to the user, and the
 * answer leads back here.  Takes @r.
 */
static void
ask_or_join(
	JoinRequest *r
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;
	AdwDialog *dialog;

	self = r->self;
	if (lattice_call_check_join(r->call, &error))
	{
		start_join(r);
		return;
	}
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		join_request_free(r);
		lattice_gtk_toast(self, error->message);
		return;
	}
	if (lattice_call_get_foreign_call_server(r->call) != NULL)
	{
		ask_call_server(r, lattice_call_get_foreign_call_server(r->call));
		return;
	}
	if (lattice_call_get_asks_direct_media(r->call))
	{
		ask_direct_media(r, error->message);
		return;
	}
	dialog = adw_alert_dialog_new("Join without encryption?",
	                              "This room is end-to-end encrypted, but this session cannot encrypt calls "
	                              "(encryption is not set up yet). Your voice and video would reach the call "
	                              "server unencrypted, and the others could not tell it was really you.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "_Cancel", "join",
	                               "_Join Unencrypted", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "join", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_unencrypted_answer), r);
	adw_dialog_present(dialog, self->window);
}

/*
 * lattice_gtk_call_join:
 *
 * Joins @call (or answers it with @accept), asking first whatever
 * liblattice says must be asked (another call server, a call that
 * cannot be encrypted), and opening its room.
 */
void
lattice_gtk_call_join(
	LatticeGtkBackend *self,
	LatticeCall       *call,
	LatticeCallIntent  intent,
	gboolean           accept
){
	JoinRequest *r;

	if (call == NULL)
		return;
	/* the call's room comes to the front: its pane, else the focused one */
	if (lattice_gtk_tiles_find(self, lattice_call_get_room_id(call)) != NULL)
		lattice_gtk_tiles_focus(self, lattice_gtk_tiles_find(self, lattice_call_get_room_id(call)));
	else if (self->chat != NULL && g_strcmp0(self->chat->room_id, lattice_call_get_room_id(call)) != 0)
		lattice_gtk_sidebar_select_room(self, lattice_call_get_room_id(call));
	r = g_new0(JoinRequest, 1);
	r->self = self;
	r->call = g_object_ref(call);
	r->intent = intent;
	r->accept = accept;
	ask_or_join(r);
}

/* ── tiles ───────────────────────────────────────────────────────────── */

static void
tile_free(
	gpointer data
){
	Tile *t;

	t = data;
	g_clear_signal_handler(&t->notify_id, t->participant);
	g_clear_signal_handler(&t->frame_id, t->participant);
	g_object_unref(t->participant);
	g_free(t);
}

/* The newest frame as a texture; the avatar when there is none. */
static void
tile_frame(
	Tile *t
){
	g_autoptr(GBytes) frame = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	guint width;
	guint height;
	guint stride;
	gboolean video;

	frame = lattice_call_participant_get_frame(t->participant, &width, &height, &stride);
	video = frame != NULL && !lattice_call_participant_get_video_muted(t->participant);
	if (video)
	{
		texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, frame, stride);
		gtk_picture_set_paintable(GTK_PICTURE(t->picture), GDK_PAINTABLE(texture));
	}
	else
		gtk_picture_set_paintable(GTK_PICTURE(t->picture), NULL);
	gtk_widget_set_visible(t->picture, video);
	gtk_widget_set_visible(t->avatar, !video);
}

/* Name, mute mark, speaking ring and shield from the participant. */
static void
tile_update(
	Tile *t
){
	LatticeCallParticipant *p;
	LatticeTrustLevel trust;
	g_autofree gchar *status = NULL;
	const gchar *name;

	p = t->participant;
	name = lattice_call_participant_get_is_local(p) ? "You" : lattice_call_participant_get_display_name(p);
	gtk_label_set_text(GTK_LABEL(t->name), name);
	adw_avatar_set_text(ADW_AVATAR(t->avatar), lattice_call_participant_get_display_name(p));
	gtk_widget_set_visible(t->muted, lattice_call_participant_get_audio_muted(p));
	if (lattice_call_participant_get_speaking(p) && !lattice_call_participant_get_audio_muted(p))
		gtk_widget_add_css_class(t->ring, "speaking");
	else
		gtk_widget_remove_css_class(t->ring, "speaking");
	trust = lattice_call_participant_get_trust(p);
	gtk_widget_set_visible(t->shield, !lattice_call_participant_get_is_local(p) &&
	                                  lattice_call_participant_get_encrypted(p));
	gtk_image_set_from_icon_name(GTK_IMAGE(t->shield), trust == LATTICE_TRUST_LEVEL_VERIFIED
	                                                   ? "security-high-symbolic" : "dialog-warning-symbolic");
	if (trust == LATTICE_TRUST_LEVEL_VERIFIED)
		gtk_widget_remove_css_class(t->shield, "unverified");
	else
		gtk_widget_add_css_class(t->shield, "unverified");
	gtk_widget_set_tooltip_text(t->shield, trust == LATTICE_TRUST_LEVEL_VERIFIED
	                                       ? "Encrypted, verified session" : "Encrypted, unverified session");
	status = lattice_call_participant_dup_status(p);
	gtk_widget_set_tooltip_text(t->root, *status != '\0' ? status : NULL);
	tile_frame(t);
}

static void
on_tile_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	Tile *t;

	(void)object;
	t = user_data;
	tile_update(t);
	/* someone started or stopped sharing: who presents may change */
	if (g_strcmp0(g_param_spec_get_name(pspec), "has-screen-share") == 0)
		update_stage(t->view);
}

static void
on_tile_frame(
	LatticeCallParticipant *participant,
	gpointer                user_data
){
	(void)participant;
	tile_frame(user_data);
}

static Tile *
tile_new(
	LatticeGtkCallView     *view,
	LatticeCallParticipant *participant
){
	Tile *t;
	GtkWidget *pill;

	t = g_new0(Tile, 1);
	t->view = view;
	t->participant = g_object_ref(participant);
	t->root = gtk_overlay_new();
	gtk_widget_add_css_class(t->root, "lattice-call-tile");
	if (lattice_call_participant_get_is_local(participant))
		gtk_widget_add_css_class(t->root, "local");
	gtk_widget_set_overflow(t->root, GTK_OVERFLOW_HIDDEN);
	gtk_widget_set_hexpand(t->root, TRUE);
	gtk_widget_set_vexpand(t->root, TRUE);
	gtk_widget_set_size_request(t->root, 160, 110);

	/* the video fills the tile (cropped); the avatar sits in the middle */
	t->picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(t->picture), GTK_CONTENT_FIT_COVER);
	gtk_picture_set_can_shrink(GTK_PICTURE(t->picture), TRUE);
	gtk_overlay_set_child(GTK_OVERLAY(t->root), t->picture);
	t->avatar = adw_avatar_new(96, lattice_call_participant_get_display_name(participant), TRUE);
	gtk_widget_set_halign(t->avatar, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(t->avatar, GTK_ALIGN_CENTER);
	gtk_overlay_add_overlay(GTK_OVERLAY(t->root), t->avatar);
	lattice_gtk_media_load_avatar(view->chat->backend, t->avatar,
	                              lattice_call_participant_get_avatar_mxc(participant));

	/* the speaking ring, over everything, never taking clicks */
	t->ring = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(t->ring, "lattice-call-ring");
	gtk_widget_set_can_target(t->ring, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(t->root), t->ring);

	/* the name pill, bottom left */
	pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
	gtk_widget_add_css_class(pill, "lattice-call-name");
	gtk_widget_set_halign(pill, GTK_ALIGN_START);
	gtk_widget_set_valign(pill, GTK_ALIGN_END);
	gtk_widget_set_margin_start(pill, 10);
	gtk_widget_set_margin_bottom(pill, 10);
	t->muted = gtk_image_new_from_icon_name("microphone-disabled-symbolic");
	gtk_widget_add_css_class(t->muted, "lattice-call-muted");
	gtk_box_append(GTK_BOX(pill), t->muted);
	t->name = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(t->name), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(t->name), 24);
	gtk_box_append(GTK_BOX(pill), t->name);
	gtk_overlay_add_overlay(GTK_OVERLAY(t->root), pill);

	/* the encryption shield, top right */
	t->shield = gtk_image_new_from_icon_name("security-high-symbolic");
	gtk_widget_add_css_class(t->shield, "lattice-call-shield");
	gtk_widget_set_halign(t->shield, GTK_ALIGN_END);
	gtk_widget_set_valign(t->shield, GTK_ALIGN_START);
	gtk_widget_set_margin_end(t->shield, 10);
	gtk_widget_set_margin_top(t->shield, 10);
	gtk_overlay_add_overlay(GTK_OVERLAY(t->root), t->shield);

	t->notify_id = g_signal_connect(participant, "notify", G_CALLBACK(on_tile_notify), t);
	t->frame_id = g_signal_connect(participant, "frame", G_CALLBACK(on_tile_frame), t);
	tile_update(t);
	return t;
}

/*
 * tile_columns:
 *
 * How many tiles stand beside each other: the smallest square that holds
 * everyone (1, 2x2, 3x3, ...; two side by side), or one row of up to six
 * while someone presents (more would push the window's buttons out).  A phone has room for less: two people one above the other
 * when it is held upright, never more than two in a row (three in the
 * strip of a presentation).
 */
static guint
tile_columns(
	LatticeGtkCallView *view,
	guint               n
){
	guint columns = 1;

	while (columns * columns < n)
		columns++;
	if (view->presenting)
		columns = CLAMP(n, 1u, 6u);
	if (!view->chat->narrow)
		return columns;
	if (view->presenting)
		return MIN(columns, 3u);
	if (n == 2 && view->upright)
		return 1;
	return MIN(columns, 2u);
}

/*
 * layout_tiles:
 *
 * A near-square grid, ourselves first; while someone presents, one row
 * (a strip under the stage, its height capped by the clamp; none in a low
 * window).  Tiles are moved, never rebuilt.
 */
static void
layout_tiles(
	LatticeGtkCallView *view
){
	GtkLayoutManager *layout;
	guint columns;
	guint n;
	guint i;

	n = view->tiles->len;
	columns = tile_columns(view, n);
	view->laid_narrow = view->chat->narrow;
	layout = gtk_widget_get_layout_manager(view->grid);
	for (i = 0; i < n; i++)
	{
		Tile *t = g_ptr_array_index(view->tiles, i);
		GtkGridLayoutChild *child;

		/* a request is a floor: a phone's tiles go below a window's, and a
		 * phone on its side has little height for everything */
		gtk_widget_set_size_request(t->root, view->presenting ? 88 : view->chat->narrow ? 120 : 160,
		                            view->low ? 48 : view->chat->narrow ? 80 : 110);
		child = GTK_GRID_LAYOUT_CHILD(gtk_layout_manager_get_layout_child(layout, t->root));
		gtk_grid_layout_child_set_column(child, (gint)(i % columns));
		gtk_grid_layout_child_set_row(child, (gint)(i / columns));
	}
	adw_clamp_set_maximum_size(ADW_CLAMP(view->strip), view->presenting ? 150 : 100000);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(view->strip), view->presenting ? 150 : 100000);
	gtk_widget_set_vexpand(view->strip, !view->presenting);
	/* a phone on its side has the height for one: the screen someone shows
	 * would be a line above the tiles */
	gtk_widget_set_visible(view->strip, !(view->presenting && view->low));
	gtk_widget_set_visible(view->stage, view->presenting);
}

/* Lays the participants out in a near-square grid, ourselves first. */
static void
rebuild_grid(
	LatticeGtkCallView *view
){
	GtkWidget *child;
	GListModel *list;
	guint n;
	guint i;

	while ((child = gtk_widget_get_first_child(view->grid)) != NULL)
		gtk_grid_remove(GTK_GRID(view->grid), child);
	g_ptr_array_set_size(view->tiles, 0);
	if (view->call == NULL)
	{
		/* an empty stage: nothing of this call shows in the next one */
		update_stage(view);
		return;
	}
	list = lattice_call_get_participants(view->call);
	n = g_list_model_get_n_items(list);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallParticipant) p = g_list_model_get_item(list, i);
		Tile *t = tile_new(view, p);

		g_ptr_array_add(view->tiles, t);
		gtk_grid_attach(GTK_GRID(view->grid), t->root, 0, (gint)i, 1, 1);
	}
	update_stage(view);
	layout_tiles(view);
}

/* ── the stage: a shared screen, large ───────────────────────────────── */

/* The presenter's newest screen frame on the stage. */
static void
stage_frame(
	LatticeGtkCallView *view
){
	g_autoptr(GBytes) frame = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	guint width;
	guint height;
	guint stride;

	frame = view->presenter != NULL
	        ? lattice_call_participant_get_screen_frame(view->presenter, &width, &height, &stride) : NULL;
	if (frame != NULL)
		texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, frame, stride);
	gtk_picture_set_paintable(GTK_PICTURE(view->stage_picture), texture != NULL ? GDK_PAINTABLE(texture) : NULL);
}

static void
on_stage_frame(
	LatticeCallParticipant *participant,
	gpointer                user_data
){
	(void)participant;
	stage_frame(user_data);
}

/*
 * update_stage:
 *
 * Follows liblattice's presenter (another participant's share before our
 * own): its frames on the stage, its notice as the caption, and the grid
 * a strip while anyone presents.
 */
static void
update_stage(
	LatticeGtkCallView *view
){
	LatticeCallParticipant *presenter;
	g_autofree gchar *notice = NULL;
	gboolean presenting;

	presenter = view->call != NULL ? lattice_call_get_presenter(view->call) : NULL;
	if (presenter != view->presenter)
	{
		if (view->presenter != NULL)
		{
			g_clear_signal_handler(&view->presenter_frame_id, view->presenter);
			g_clear_object(&view->presenter);
		}
		if (presenter != NULL)
		{
			view->presenter = g_object_ref(presenter);
			view->presenter_frame_id = g_signal_connect(presenter, "screen-frame", G_CALLBACK(on_stage_frame),
			                                            view);
		}
	}
	notice = view->call != NULL ? lattice_call_dup_screen_share_notice(view->call) : NULL;
	gtk_label_set_text(GTK_LABEL(view->stage_caption), notice != NULL ? notice : "");
	stage_frame(view);
	presenting = view->presenter != NULL;
	if (presenting != view->presenting)
	{
		view->presenting = presenting;
		layout_tiles(view);
	}
}

static void update_controls(LatticeGtkCallView *view);

static gboolean
on_relayout(
	gpointer user_data
){
	LatticeGtkCallView *view = user_data;

	view->relayout_id = 0;
	layout_tiles(view);
	return G_SOURCE_REMOVE;
}

/* The window's size changed: a phone was turned or unfolded.  The tiles
 * move when the frame is done, not in the middle of its layout. */
static void
on_window_shape(
	GdkSurface *surface,
	gint        width,
	gint        height,
	gpointer    user_data
){
	LatticeGtkCallView *view = user_data;
	gboolean upright = height > width;
	gboolean low = height < LOW_WINDOW;

	(void)surface;
	if (view->upright == upright && view->low == low)
		return;
	view->upright = upright;
	view->low = low;
	if (view->relayout_id == 0)
		view->relayout_id = g_idle_add(on_relayout, view);
}

static void
on_view_map(
	GtkWidget *root,
	gpointer   user_data
){
	LatticeGtkCallView *view = user_data;
	GdkSurface *surface = gtk_native_get_surface(gtk_widget_get_native(root));

	g_signal_connect(surface, "layout", G_CALLBACK(on_window_shape), view);
	on_window_shape(surface, gdk_surface_get_width(surface), gdk_surface_get_height(surface), view);
	/* before the first frame, which would be laid out for another shape */
	if (view->relayout_id != 0)
	{
		g_clear_handle_id(&view->relayout_id, g_source_remove);
		layout_tiles(view);
	}
}

static void
on_view_unmap(
	GtkWidget *root,
	gpointer   user_data
){
	g_signal_handlers_disconnect_by_func(gtk_native_get_surface(gtk_widget_get_native(root)), on_window_shape,
	                                     user_data);
}

static void
on_participants_changed(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)list;
	(void)position;
	(void)removed;
	(void)added;
	rebuild_grid(user_data);
	/* "2 people" */
	update_controls(user_data);
}

/* ── the call view ───────────────────────────────────────────────────── */

static void
update_controls(
	LatticeGtkCallView *view
){
	LatticeCall *call;
	gboolean muted;
	gboolean camera;
	gboolean video;
	g_autofree gchar *state = NULL;
	guint n;

	call = view->call;
	if (call == NULL)
		return;
	muted = lattice_call_get_microphone_muted(call);
	camera = lattice_call_get_camera_enabled(call);
	video = lattice_call_get_intent(call) == LATTICE_CALL_INTENT_VIDEO;
	gtk_button_set_icon_name(GTK_BUTTON(view->mic), muted ? "microphone-disabled-symbolic"
	                                                       : "audio-input-microphone-symbolic");
	gtk_widget_set_tooltip_text(view->mic, muted ? "Unmute" : "Mute");
	if (muted)
		gtk_widget_add_css_class(view->mic, "off");
	else
		gtk_widget_remove_css_class(view->mic, "off");
	gtk_widget_set_visible(view->camera, video);
	gtk_button_set_icon_name(GTK_BUTTON(view->camera), camera ? "camera-video-symbolic"
	                                                           : "camera-disabled-symbolic");
	gtk_widget_set_tooltip_text(view->camera, camera ? "Turn the camera off" : "Turn the camera on");
	if (camera)
		gtk_widget_remove_css_class(view->camera, "off");
	else
		gtk_widget_add_css_class(view->camera, "off");
	/* sharing: highlighted; greyed out when liblattice says it cannot start */
	if (lattice_call_get_screen_sharing(call))
	{
		gtk_widget_add_css_class(view->share, "on");
		gtk_widget_set_tooltip_text(view->share, "Stop sharing your screen");
		gtk_widget_set_sensitive(view->share, TRUE);
	}
	else
	{
		g_autoptr(GError) why = NULL;
		gboolean can;

		gtk_widget_remove_css_class(view->share, "on");
		can = lattice_call_check_screen_share(call, &why) && !view->share_pending;
		gtk_widget_set_sensitive(view->share, can);
		gtk_widget_set_tooltip_text(view->share, can ? "Share your screen" : why != NULL ? why->message
		                                                                              : "Choosing a screen\xe2\x80\xa6");
	}

	/* the encryption line, then the state */
	/* recording for AI notes: said plainly, for as long as it lasts */
	if (lattice_call_get_recording(call))
	{
		g_autofree gchar *line = g_strdup_printf("%s \xc2\xb7 \xe2\x97\x8f Recording for AI notes",
		                                         lattice_call_get_encryption_label(call));

		gtk_label_set_text(GTK_LABEL(view->status_label), line);
	}
	else
		gtk_label_set_text(GTK_LABEL(view->status_label), lattice_call_get_encryption_label(call));
	gtk_image_set_from_icon_name(GTK_IMAGE(view->status_icon), lattice_call_get_encrypted(call)
	                                                           ? "channel-secure-symbolic"
	                                                           : "channel-insecure-symbolic");
	gtk_widget_remove_css_class(view->status_label, "encrypted");
	gtk_widget_remove_css_class(view->status_label, "unencrypted");
	gtk_widget_remove_css_class(view->status_icon, "encrypted");
	gtk_widget_remove_css_class(view->status_icon, "unencrypted");
	gtk_widget_add_css_class(view->status_label, lattice_call_get_encrypted(call) ? "encrypted" : "unencrypted");
	gtk_widget_add_css_class(view->status_icon, lattice_call_get_encrypted(call) ? "encrypted" : "unencrypted");
	n = g_list_model_get_n_items(lattice_call_get_participants(call));
	switch (lattice_call_get_state(call))
	{
	case LATTICE_CALL_STATE_CONNECTING:   state = g_strdup("Connecting\xe2\x80\xa6"); break;
	case LATTICE_CALL_STATE_RECONNECTING: state = g_strdup("Reconnecting\xe2\x80\xa6"); break;
	case LATTICE_CALL_STATE_CONNECTED:
		state = g_strdup_printf("%s call \xc2\xb7 %u %s", video ? "Video" : "Voice", n, n == 1 ? "person" : "people");
		break;
	case LATTICE_CALL_STATE_IDLE:
	case LATTICE_CALL_STATE_ENDED:
	case LATTICE_CALL_STATE_FAILED:
	default:
		state = g_strdup("");
		break;
	}
	gtk_label_set_text(GTK_LABEL(view->state_label), state);
}

static void
on_mic_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkCallView *view;

	(void)button;
	view = user_data;
	if (view->call != NULL)
		lattice_call_set_microphone_muted(view->call, !lattice_call_get_microphone_muted(view->call));
}

/* Turns the camera of @call on or off, and says so when it is on. */
static void
set_camera(
	LatticeGtkBackend *self,
	LatticeCall       *call,
	gboolean           on
){
	lattice_call_set_camera_enabled(call, on);
	if (on && lattice_call_get_camera_enabled(call))
		lattice_gtk_toast(self, "Your camera is on: everyone in the call can see you");
}

#ifdef __ANDROID__
typedef struct
{
	LatticeGtkBackend *self;
	LatticeCall       *call;   /* ref */
} CameraRequest;

static void
on_camera_allowed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	CameraRequest *r = user_data;
	gboolean allowed = libredroid_request_permission_finish(GTK_WINDOW(source), result, NULL);

	if (r->self->window != NULL)
	{
		if (allowed && lattice_call_get_joined(r->call))
			set_camera(r->self, r->call, TRUE);
		else if (!allowed)
			lattice_gtk_toast(r->self, "lattice may not use the camera: allow it in Android's settings for lattice");
	}
	g_object_unref(r->call);
	g_free(r);
}
#endif

/* The other state of the camera; Android's owner is asked first. */
static void
toggle_camera(
	LatticeGtkBackend *self,
	LatticeCall       *call
){
	gboolean on = !lattice_call_get_camera_enabled(call);

#ifdef __ANDROID__
	if (on && !lattice_app_get_demo(self->app) && self->window != NULL)
	{
		CameraRequest *r = g_new0(CameraRequest, 1);

		r->self = self;
		r->call = g_object_ref(call);
		libredroid_request_permission_async(GTK_WINDOW(self->window), "camera", NULL, on_camera_allowed, r);
		return;
	}
#endif
	set_camera(self, call, on);
}

static void
on_camera_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkCallView *view;

	(void)button;
	view = user_data;
	if (view->call == NULL)
		return;
	toggle_camera(view->chat->backend, view->call);
}

/* ── screen sharing ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	LatticeCall       *call;        /* ref */
	GtkWidget         *window;      /* weak: the picker's parent */
	gchar             *handle;      /* an exported Wayland handle to drop, or NULL */
} ShareRequest;

static void
share_request_free(
	ShareRequest *r
){
#ifdef GDK_WINDOWING_WAYLAND
	if (r->handle != NULL && r->window != NULL)
	{
		GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(r->window));

		if (GDK_IS_WAYLAND_TOPLEVEL(surface))
			gdk_wayland_toplevel_drop_exported_handle(GDK_TOPLEVEL(surface), r->handle);
	}
#endif
	if (r->window != NULL)
		g_object_remove_weak_pointer(G_OBJECT(r->window), (gpointer *)&r->window);
	g_free(r->handle);
	g_object_unref(r->call);
	g_free(r);
}

static void
on_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ShareRequest *r;
	g_autoptr(GError) error = NULL;
	LatticeGtkBackend *self;
	LatticeGtkChat *pane;

	r = user_data;
	self = r->self;
	/* the pane that shows the call */
	pane = lattice_gtk_tiles_find(self, lattice_call_get_room_id(LATTICE_CALL(source)));
	if (pane != NULL && pane->call_view != NULL)
		pane->call_view->share_pending = FALSE;
	if (!lattice_call_set_screen_share_enabled_finish(LATTICE_CALL(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) && self->window != NULL)
		lattice_gtk_toast(self, error->message);
	else if (lattice_call_get_screen_sharing(LATTICE_CALL(source)) && self->window != NULL)
		lattice_gtk_toast(self, "You are sharing your screen: everyone in the call can see it");
	if (pane != NULL && pane->call_view != NULL)
		update_controls(pane->call_view);
	share_request_free(r);
}

static void
share_with_parent(
	ShareRequest *r,
	const gchar  *parent
){
	lattice_call_set_screen_share_enabled_async(r->call, TRUE, parent, NULL, on_shared, r);
}

#ifdef GDK_WINDOWING_WAYLAND
static void
on_handle_exported(
	GdkToplevel *toplevel,
	const char  *handle,
	gpointer     user_data
){
	ShareRequest *r;
	g_autofree gchar *parent = NULL;

	(void)toplevel;
	r = user_data;
	r->handle = g_strdup(handle);
	parent = g_strdup_printf("wayland:%s", handle);
	share_with_parent(r, parent);
}
#endif

#ifdef __ANDROID__
/* ── the screen of the phone (lattice_screen_cast_set_phone()) ───────── */

static void
on_phone_screen(
	LibredroidScreenEvent event,
	gint                  width,
	gint                  height,
	gpointer              user_data
){
	(void)user_data;
	lattice_screen_cast_phone_event(event == LIBREDROID_SCREEN_READY ? LATTICE_SCREEN_PHONE_READY :
	                                event == LIBREDROID_SCREEN_REFUSED ? LATTICE_SCREEN_PHONE_REFUSED :
	                                event == LIBREDROID_SCREEN_RESIZED ? LATTICE_SCREEN_PHONE_RESIZED :
	                                LATTICE_SCREEN_PHONE_ENDED, width, height);
}

static gboolean
ask_phone_screen(
	gpointer   user_data,
	GError   **error
){
	LatticeGtkBackend *self = user_data;

	if (self->window == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "lattice has no window to ask from");
		return FALSE;
	}
	return libredroid_screen_ask(GTK_WINDOW(self->window), "Sharing your screen in a call", on_phone_screen, self,
	                             error);
}

static gboolean
show_phone_screen(
	gpointer   window,
	gint       width,
	gint       height,
	gpointer   user_data,
	GError   **error
){
	(void)user_data;
	return libredroid_screen_show(window, width, height, error);
}

static void
stop_phone_screen(
	gpointer user_data
){
	(void)user_data;
	libredroid_screen_stop();
}
#endif

/*
 * share_screen:
 *
 * Starts sharing (asking the desktop which screen, with this window as
 * the picker's parent) or stops.  liblattice decides whether it may.
 */
static void
share_screen(
	LatticeGtkBackend *self,
	LatticeCall       *call,
	gboolean           enable
){
	ShareRequest *r;
	g_autoptr(GError) error = NULL;
	GdkSurface *surface;

	if (!enable)
	{
		lattice_call_set_screen_share_enabled_async(call, FALSE, NULL, NULL, NULL, NULL);
		return;
	}
	if (!lattice_call_check_screen_share(call, &error))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	{
		LatticeGtkChat *pane = lattice_gtk_tiles_find(self, lattice_call_get_room_id(call));

		if (pane != NULL && pane->call_view != NULL)
		{
			pane->call_view->share_pending = TRUE;
			update_controls(pane->call_view);
		}
	}
	r = g_new0(ShareRequest, 1);
	r->self = self;
	r->call = g_object_ref(call);
	r->window = self->window != NULL ? GTK_WIDGET(self->window) : NULL;
	if (r->window != NULL)
		g_object_add_weak_pointer(G_OBJECT(r->window), (gpointer *)&r->window);
	surface = r->window != NULL ? gtk_native_get_surface(GTK_NATIVE(r->window)) : NULL;
#ifdef GDK_WINDOWING_WAYLAND
	if (GDK_IS_WAYLAND_TOPLEVEL(surface) &&
	    gdk_wayland_toplevel_export_handle(GDK_TOPLEVEL(surface), on_handle_exported, r, NULL))
		return;
#endif
	(void)surface;
	share_with_parent(r, NULL);
}

static void
on_share_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkCallView *view;

	(void)button;
	view = user_data;
	if (view->call != NULL)
		share_screen(view->chat->backend, view->call, !lattice_call_get_screen_sharing(view->call));
}

static void
on_hangup_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkCallView *view;

	(void)button;
	view = user_data;
	if (view->call != NULL)
		lattice_call_hang_up(view->call);
}

/* A device row was chosen: use it, and keep the choice in the config. */
static void
on_device_toggled(
	GtkCheckButton *button,
	gpointer        user_data
){
	LatticeGtkCallView *view;
	LatticeCallDevice *device;
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;

	view = user_data;
	if (!gtk_check_button_get_active(button) || view->call == NULL)
		return;
	device = g_object_get_data(G_OBJECT(button), "lattice-call-device");
	if (lattice_call_device_get_selected(device))
		return;
	if (!lattice_call_select_device(view->call, device, &error))
	{
		lattice_gtk_toast(view->chat->backend, error->message);
		return;
	}
	config = lattice_app_get_config(view->chat->backend->app);
	if (!lattice_config_set_string(config, lattice_call_device_get_kind(device) == LATTICE_CALL_DEVICE_KIND_CAMERA
	                                       ? "calls.video_device" : "calls.audio_device",
	                               lattice_call_device_get_name(device), &error))
		lattice_gtk_toast(view->chat->backend, error->message);
	else
		lattice_gtk_save_config(view->chat->backend, "The device is used from the next call on");
}

/* One section of the devices popover: a heading and a radio per device. */
static void
add_device_section(
	LatticeGtkCallView *view,
	const gchar        *title,
	GListModel         *devices
){
	GtkWidget *heading;
	GtkCheckButton *group;
	guint i;
	guint n;

	heading = gtk_label_new(title);
	gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
	gtk_widget_add_css_class(heading, "heading");
	gtk_box_append(GTK_BOX(view->devices_box), heading);
	n = g_list_model_get_n_items(devices);
	if (n == 0)
	{
		GtkWidget *none = gtk_label_new("None found (the system default is used)");

		gtk_widget_add_css_class(none, "dim-label");
		gtk_label_set_xalign(GTK_LABEL(none), 0.0f);
		gtk_box_append(GTK_BOX(view->devices_box), none);
	}
	group = NULL;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCallDevice) device = g_list_model_get_item(devices, i);
		GtkWidget *radio;

		/* device names come from drivers: plain text only */
		radio = gtk_check_button_new_with_label(lattice_call_device_get_name(device));
		if (group != NULL)
			gtk_check_button_set_group(GTK_CHECK_BUTTON(radio), group);
		else
			group = GTK_CHECK_BUTTON(radio);
		gtk_check_button_set_active(GTK_CHECK_BUTTON(radio), lattice_call_device_get_selected(device));
		g_object_set_data_full(G_OBJECT(radio), "lattice-call-device", g_object_ref(device), g_object_unref);
		g_signal_connect(radio, "toggled", G_CALLBACK(on_device_toggled), view);
		gtk_box_append(GTK_BOX(view->devices_box), radio);
	}
}

/* The devices popover is filled when it opens (listing opens no device). */
static void on_devices_changed(GListModel *model, guint position, guint removed, guint added, gpointer user_data);

/*
 * follow_devices:
 *
 * The device lists are probed on a worker thread and fill after the menu
 * opens: the menu is redrawn when they change.  Connected once per list,
 * and only for as long as the box exists.
 */
static void
follow_devices(
	LatticeGtkCallView *view,
	GListModel         *devices
){
	const gchar *key = "lattice-gtk-call-follows";
	GPtrArray *followed = g_object_get_data(G_OBJECT(view->devices_box), key);

	if (followed == NULL)
	{
		followed = g_ptr_array_new();
		g_object_set_data_full(G_OBJECT(view->devices_box), key, followed, (GDestroyNotify)g_ptr_array_unref);
		g_object_set_data(G_OBJECT(view->devices_box), "lattice-gtk-call-view", view);
	}
	if (g_ptr_array_find(followed, devices, NULL))
		return;
	g_ptr_array_add(followed, devices);
	g_signal_connect_object(devices, "items-changed", G_CALLBACK(on_devices_changed), view->devices_box, 0);
}

static void
on_devices_activate(
	GtkMenuButton *button,
	gpointer       user_data
){
	LatticeGtkCallView *view;
	GtkWidget *child;

	(void)button;
	view = user_data;
	while ((child = gtk_widget_get_first_child(view->devices_box)) != NULL)
		gtk_box_remove(GTK_BOX(view->devices_box), child);
	if (view->call == NULL)
		return;
	follow_devices(view, lattice_call_get_microphones(view->call));
	add_device_section(view, "Microphone", lattice_call_get_microphones(view->call));
	if (lattice_call_get_intent(view->call) == LATTICE_CALL_INTENT_VIDEO)
	{
		follow_devices(view, lattice_call_get_cameras(view->call));
		add_device_section(view, "Camera", lattice_call_get_cameras(view->call));
	}
}

/* A device list filled (or changed): the menu again. */
static void
on_devices_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeGtkCallView *view;

	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	view = g_object_get_data(G_OBJECT(user_data), "lattice-gtk-call-view");
	if (view != NULL)
		on_devices_activate(NULL, view);
}

static void
on_view_call_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	update_controls(user_data);
}

static GtkWidget *
control_button(
	const gchar *icon,
	const gchar *css
){
	GtkWidget *button;

	button = gtk_button_new_from_icon_name(icon);
	gtk_widget_add_css_class(button, css);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	return button;
}

/*
 * lattice_gtk_call_view_new:
 *
 * The chat's "call" page: the encryption line, the grid and the controls.
 */
GtkWidget *
lattice_gtk_call_view_new(
	LatticeGtkChat *chat
){
	LatticeGtkCallView *view;
	GtkWidget *status;
	GtkWidget *controls;
	GtkWidget *popover;
	GtkWidget *hangup;
	GtkWidget *spacer;

	view = g_new0(LatticeGtkCallView, 1);
	view->chat = chat;
	view->tiles = g_ptr_array_new_with_free_func(tile_free);
	chat->call_view = view;
	view->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(view->root, "lattice-call-view");
	g_signal_connect(view->root, "map", G_CALLBACK(on_view_map), view);
	g_signal_connect(view->root, "unmap", G_CALLBACK(on_view_unmap), view);

	/* "End-to-end encrypted · Video call · 4 people" */
	status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_halign(status, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start(status, 12);
	gtk_widget_set_margin_end(status, 12);
	gtk_widget_set_margin_top(status, 10);
	gtk_widget_set_margin_bottom(status, 2);
	view->status_icon = gtk_image_new_from_icon_name("channel-secure-symbolic");
	gtk_widget_add_css_class(view->status_icon, "lattice-call-status");
	gtk_box_append(GTK_BOX(status), view->status_icon);
	view->status_label = gtk_label_new(NULL);
	gtk_widget_add_css_class(view->status_label, "lattice-call-status");
	/* what it says about encryption is never cut */
	gtk_label_set_wrap(GTK_LABEL(view->status_label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(view->status_label), PANGO_WRAP_WORD_CHAR);
	gtk_box_append(GTK_BOX(status), view->status_label);
	spacer = gtk_label_new("\xc2\xb7");
	gtk_widget_add_css_class(spacer, "lattice-call-status");
	gtk_box_append(GTK_BOX(status), spacer);
	view->state_label = gtk_label_new(NULL);
	gtk_widget_add_css_class(view->state_label, "lattice-call-status");
	gtk_box_append(GTK_BOX(status), view->state_label);
	gtk_box_append(GTK_BOX(view->root), status);

	/* the stage: the presenter's screen, letterboxed, with a caption */
	view->stage = gtk_overlay_new();
	gtk_widget_add_css_class(view->stage, "lattice-call-stage");
	gtk_widget_set_overflow(view->stage, GTK_OVERFLOW_HIDDEN);
	gtk_widget_set_vexpand(view->stage, TRUE);
	gtk_widget_set_hexpand(view->stage, TRUE);
	gtk_widget_set_margin_start(view->stage, 16);
	gtk_widget_set_margin_end(view->stage, 16);
	gtk_widget_set_margin_top(view->stage, 10);
	gtk_widget_set_visible(view->stage, FALSE);
	view->stage_picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(view->stage_picture), GTK_CONTENT_FIT_CONTAIN);
	gtk_picture_set_can_shrink(GTK_PICTURE(view->stage_picture), TRUE);
	gtk_overlay_set_child(GTK_OVERLAY(view->stage), view->stage_picture);
	view->stage_caption = gtk_label_new(NULL);
	gtk_widget_add_css_class(view->stage_caption, "lattice-call-name");
	gtk_label_set_ellipsize(GTK_LABEL(view->stage_caption), PANGO_ELLIPSIZE_END);
	gtk_widget_set_halign(view->stage_caption, GTK_ALIGN_START);
	gtk_widget_set_valign(view->stage_caption, GTK_ALIGN_END);
	gtk_widget_set_margin_start(view->stage_caption, 12);
	gtk_widget_set_margin_bottom(view->stage_caption, 12);
	gtk_overlay_add_overlay(GTK_OVERLAY(view->stage), view->stage_caption);
	gtk_box_append(GTK_BOX(view->root), view->stage);

	view->grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(view->grid), 12);
	gtk_grid_set_column_spacing(GTK_GRID(view->grid), 12);
	gtk_grid_set_row_homogeneous(GTK_GRID(view->grid), TRUE);
	gtk_grid_set_column_homogeneous(GTK_GRID(view->grid), TRUE);
	gtk_widget_set_vexpand(view->grid, TRUE);
	gtk_widget_set_hexpand(view->grid, TRUE);
	gtk_widget_set_margin_start(view->grid, 16);
	gtk_widget_set_margin_end(view->grid, 16);
	gtk_widget_set_margin_top(view->grid, 10);
	gtk_widget_set_margin_bottom(view->grid, 14);
	/* caps the grid's height while it is a strip under the stage (a
	 * size request is a floor, not a cap: GtkPictures want their video's
	 * size) */
	view->strip = adw_clamp_new();
	gtk_orientable_set_orientation(GTK_ORIENTABLE(view->strip), GTK_ORIENTATION_VERTICAL);
	adw_clamp_set_maximum_size(ADW_CLAMP(view->strip), 100000);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(view->strip), 100000);
	gtk_widget_set_vexpand(view->strip, TRUE);
	adw_clamp_set_child(ADW_CLAMP(view->strip), view->grid);
	gtk_box_append(GTK_BOX(view->root), view->strip);

	/* the controls: microphone, camera, screen share, devices, hang up */
	controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(controls, "lattice-call-controls");
	gtk_widget_set_halign(controls, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_bottom(controls, 18);
	view->mic = control_button("audio-input-microphone-symbolic", "lattice-call-control");
	g_signal_connect(view->mic, "clicked", G_CALLBACK(on_mic_clicked), view);
	gtk_box_append(GTK_BOX(controls), view->mic);
	view->camera = control_button("camera-video-symbolic", "lattice-call-control");
	g_signal_connect(view->camera, "clicked", G_CALLBACK(on_camera_clicked), view);
	gtk_box_append(GTK_BOX(controls), view->camera);
	view->share = control_button("screen-shared-symbolic", "lattice-call-control");
	gtk_widget_set_tooltip_text(view->share, "Share your screen");
	g_signal_connect(view->share, "clicked", G_CALLBACK(on_share_clicked), view);
	gtk_box_append(GTK_BOX(controls), view->share);
	view->devices = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(view->devices), "emblem-system-symbolic");
	gtk_widget_add_css_class(view->devices, "lattice-call-control");
	gtk_widget_set_tooltip_text(view->devices, "Devices");
	gtk_widget_set_valign(view->devices, GTK_ALIGN_CENTER);
	view->devices_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_start(view->devices_box, 6);
	gtk_widget_set_margin_end(view->devices_box, 6);
	gtk_widget_set_margin_top(view->devices_box, 6);
	gtk_widget_set_margin_bottom(view->devices_box, 6);
	popover = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(popover), view->devices_box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(view->devices), popover);
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(view->devices), on_devices_activate, view, NULL);
	gtk_box_append(GTK_BOX(controls), view->devices);
	hangup = control_button("call-stop-symbolic", "lattice-call-hangup");
	gtk_widget_set_tooltip_text(hangup, "Hang up");
	g_signal_connect(hangup, "clicked", G_CALLBACK(on_hangup_clicked), view);
	gtk_box_append(GTK_BOX(controls), hangup);
	gtk_box_append(GTK_BOX(view->root), controls);
	return view->root;
}

static void
view_bind(
	LatticeGtkCallView *view,
	LatticeCall        *call
){
	if (view->call == call)
		return;
	if (view->call != NULL)
	{
		g_clear_signal_handler(&view->items_id, lattice_call_get_participants(view->call));
		g_clear_signal_handler(&view->notify_id, view->call);
		g_clear_object(&view->call);
		view->share_pending = FALSE;
		/* who presents in the call that goes: their screen's frames are
		 * not this view's any more, which may be about to be freed */
		if (view->presenter != NULL)
		{
			g_clear_signal_handler(&view->presenter_frame_id, view->presenter);
			g_clear_object(&view->presenter);
		}
	}
	if (call != NULL)
	{
		view->call = g_object_ref(call);
		view->items_id = g_signal_connect(lattice_call_get_participants(call), "items-changed",
		                                  G_CALLBACK(on_participants_changed), view);
		view->notify_id = g_signal_connect(call, "notify", G_CALLBACK(on_view_call_notify), view);
	}
	/* the window is destroyed: there is nothing to lay out */
	if (view->chat->widgets_gone)
	{
		g_ptr_array_set_size(view->tiles, 0);
		return;
	}
	rebuild_grid(view);
	update_controls(view);
}

/* ── header buttons and the banner ───────────────────────────────────── */

static void
on_voice_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_call_join(chat->backend, chat->call, LATTICE_CALL_INTENT_AUDIO, FALSE);
}

static void
on_video_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_call_join(chat->backend, chat->call, LATTICE_CALL_INTENT_VIDEO, FALSE);
}

static void
on_return_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	LatticeCall *active;

	(void)button;
	chat = user_data;
	active = lattice_app_get_active_call(chat->backend->app);
	if (active != NULL)
		lattice_gtk_sidebar_select_room(chat->backend, lattice_call_get_room_id(active));
}

/*
 * lattice_gtk_call_header_buttons:
 *
 * The voice and video buttons, packed at the end of @header.
 */
void
lattice_gtk_call_header_buttons(
	LatticeGtkChat *chat,
	GtkWidget      *header
){
	chat->call_video_button = gtk_button_new_from_icon_name("camera-video-symbolic");
	gtk_widget_set_tooltip_text(chat->call_video_button, "Start a video call");
	gtk_widget_set_visible(chat->call_video_button, FALSE);
	g_signal_connect(chat->call_video_button, "clicked", G_CALLBACK(on_video_clicked), chat);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->call_video_button);
	chat->call_voice_button = gtk_button_new_from_icon_name("call-start-symbolic");
	gtk_widget_set_tooltip_text(chat->call_voice_button, "Start a voice call");
	gtk_widget_set_visible(chat->call_voice_button, FALSE);
	g_signal_connect(chat->call_voice_button, "clicked", G_CALLBACK(on_voice_clicked), chat);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->call_voice_button);
}

/* ── picture-in-picture ──────────────────────────────────────────────── */

/* how often the small picture takes a new frame, at most */
#define PIP_FRAME_US (100 * G_TIME_SPAN_MILLISECOND)

/*
 * pip_tick:
 *
 * While the banner's small picture is on screen (a tick callback only
 * runs while its widget is mapped, and goes with it), about ten times a
 * second: the joined call's focus (lattice_call_get_focus(): the
 * presenter's screen, else a speaker's or someone's camera) as a texture,
 * or nothing (the frame's background) when there is no picture to show.
 */
static gboolean
pip_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	LatticeGtkBackend *backend = user_data;
	gint64 *last = g_object_get_data(G_OBJECT(widget), "lattice-pip-last");
	gint64 now = gdk_frame_clock_get_frame_time(clock);
	LatticeCall *active;
	LatticeCallParticipant *focus;
	g_autoptr(GBytes) frame = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	guint width = 0;
	guint height = 0;
	gsize stride = 0;
	guint stride_u = 0;

	if (last != NULL && now - *last < PIP_FRAME_US)
		return G_SOURCE_CONTINUE;
	if (last != NULL)
		*last = now;
	active = (backend->app != NULL) ? lattice_app_get_active_call(backend->app) : NULL;
	focus = (active != NULL) ? lattice_call_get_focus(active) : NULL;
	if (focus != NULL && lattice_call_participant_get_has_screen_share(focus))
		frame = lattice_call_participant_get_screen_frame(focus, &width, &height, &stride_u);
	if (frame == NULL && focus != NULL && !lattice_call_participant_get_video_muted(focus))
		frame = lattice_call_participant_get_frame(focus, &width, &height, &stride_u);
	stride = stride_u;
	if (frame != NULL && width > 0 && height > 0)
		texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, frame, stride);
	gtk_picture_set_paintable(GTK_PICTURE(widget), texture != NULL ? GDK_PAINTABLE(texture) : NULL);
	if (focus != NULL)
		gtk_widget_set_tooltip_text(widget, lattice_call_participant_get_display_name(focus));
	return G_SOURCE_CONTINUE;
}

/*
 * lattice_gtk_call_banner_new:
 *
 * The strip over the transcript for a call in progress (Join, Join with
 * video) or a call elsewhere (Return).
 */
GtkWidget *
lattice_gtk_call_banner_new(
	LatticeGtkChat *chat
){
	GtkWidget *box;
	GtkWidget *icon;
	GtkWidget *text;

	chat->call_banner = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(chat->call_banner), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(box, "lattice-call-banner");
	/* picture-in-picture: the call elsewhere, small and live; a click returns */
	chat->call_pip_picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(chat->call_pip_picture), GTK_CONTENT_FIT_COVER);
	gtk_picture_set_can_shrink(GTK_PICTURE(chat->call_pip_picture), TRUE);
	gtk_widget_set_size_request(chat->call_pip_picture, 128, 72);
	g_object_set_data_full(G_OBJECT(chat->call_pip_picture), "lattice-pip-last", g_new0(gint64, 1), g_free);
	gtk_widget_add_tick_callback(chat->call_pip_picture, pip_tick, chat->backend, NULL);
	chat->call_pip = gtk_button_new();
	/* a GtkPicture asks for its frame's size and a size request is only a
	 * floor: two clamps cap it at 128 x 72 */
	{
		GtkWidget *wide = adw_clamp_new();
		GtkWidget *tall = adw_clamp_new();

		adw_clamp_set_maximum_size(ADW_CLAMP(wide), 128);
		adw_clamp_set_tightening_threshold(ADW_CLAMP(wide), 128);
		gtk_orientable_set_orientation(GTK_ORIENTABLE(tall), GTK_ORIENTATION_VERTICAL);
		adw_clamp_set_maximum_size(ADW_CLAMP(tall), 72);
		adw_clamp_set_tightening_threshold(ADW_CLAMP(tall), 72);
		adw_clamp_set_child(ADW_CLAMP(tall), chat->call_pip_picture);
		adw_clamp_set_child(ADW_CLAMP(wide), tall);
		gtk_button_set_child(GTK_BUTTON(chat->call_pip), wide);
	}
	gtk_widget_add_css_class(chat->call_pip, "lattice-call-pip");
	gtk_widget_set_overflow(chat->call_pip, GTK_OVERFLOW_HIDDEN);
	gtk_widget_set_valign(chat->call_pip, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(chat->call_pip, FALSE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(chat->call_pip), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               "Return to the call", -1);
	g_signal_connect(chat->call_pip, "clicked", G_CALLBACK(on_return_clicked), chat);
	gtk_box_append(GTK_BOX(box), chat->call_pip);
	icon = gtk_image_new_from_icon_name("call-start-symbolic");
	gtk_widget_add_css_class(icon, "lattice-call-banner-icon");
	gtk_box_append(GTK_BOX(box), icon);
	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	chat->call_banner_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->call_banner_label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->call_banner_label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(chat->call_banner_label, "heading");
	gtk_box_append(GTK_BOX(text), chat->call_banner_label);
	chat->call_banner_detail = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->call_banner_detail), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->call_banner_detail), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(chat->call_banner_detail, "lattice-call-banner-detail");
	gtk_box_append(GTK_BOX(text), chat->call_banner_detail);
	gtk_box_append(GTK_BOX(box), text);
	chat->call_banner_voice = gtk_button_new_with_label("Join");
	gtk_widget_add_css_class(chat->call_banner_voice, "pill");
	gtk_widget_set_valign(chat->call_banner_voice, GTK_ALIGN_CENTER);
	g_signal_connect(chat->call_banner_voice, "clicked", G_CALLBACK(on_voice_clicked), chat);
	gtk_box_append(GTK_BOX(box), chat->call_banner_voice);
	chat->call_banner_video = gtk_button_new_with_label("Join with video");
	gtk_widget_add_css_class(chat->call_banner_video, "pill");
	gtk_widget_add_css_class(chat->call_banner_video, "suggested-action");
	gtk_widget_set_valign(chat->call_banner_video, GTK_ALIGN_CENTER);
	g_signal_connect(chat->call_banner_video, "clicked", G_CALLBACK(on_video_clicked), chat);
	gtk_box_append(GTK_BOX(box), chat->call_banner_video);
	chat->call_banner_return = gtk_button_new_with_label("Return to call");
	gtk_widget_add_css_class(chat->call_banner_return, "pill");
	gtk_widget_add_css_class(chat->call_banner_return, "suggested-action");
	gtk_widget_set_valign(chat->call_banner_return, GTK_ALIGN_CENTER);
	g_signal_connect(chat->call_banner_return, "clicked", G_CALLBACK(on_return_clicked), chat);
	gtk_box_append(GTK_BOX(box), chat->call_banner_return);
	gtk_revealer_set_child(GTK_REVEALER(chat->call_banner), box);
	lattice_gtk_revealer_hide_closed(chat->call_banner);
	return chat->call_banner;
}

/*
 * lattice_gtk_call_update:
 *
 * Header buttons, banner and page from the open room's call and the
 * joined one.
 */
void
lattice_gtk_call_update(
	LatticeGtkChat *chat
){
	LatticeCall *call;
	LatticeCall *active;
	gboolean available;
	gboolean joined_here;
	gboolean can_join;

	if (chat->widgets_gone || chat->call_banner == NULL)
		return;
	call = chat->call;
	/* the window became a phone's, or one no more */
	if (chat->call_view != NULL && chat->call_view->laid_narrow != chat->narrow)
		layout_tiles(chat->call_view);
	active = lattice_app_get_active_call(chat->backend->app);
	available = call != NULL && lattice_call_get_available(call);
	joined_here = call != NULL && lattice_call_get_joined(call);
	/* a build without calls (CALLS=0) offers none; one going on is
	 * still told, by the banner below */
	can_join = available && !joined_here && lattice_call_is_supported();
	gtk_widget_set_visible(chat->call_voice_button, can_join && !lattice_call_get_ongoing(call));
	gtk_widget_set_visible(chat->call_video_button, can_join && !lattice_call_get_ongoing(call));

	/* the banner: a call elsewhere, else one here we are not in */
	gtk_widget_set_visible(chat->call_banner_return, FALSE);
	gtk_widget_set_visible(chat->call_pip, FALSE);
	gtk_widget_set_visible(chat->call_banner_voice, FALSE);
	gtk_widget_set_visible(chat->call_banner_video, FALSE);
	if (active != NULL && active != call)
	{
		LatticeRoomListItem *room = lattice_room_list_model_lookup(lattice_app_get_rooms(chat->backend->app),
		                                                          lattice_call_get_room_id(active));
		g_autofree gchar *title = g_strdup_printf("You are in a call in %s",
		                                          room != NULL ? lattice_room_list_item_get_name(room) : "another room");
		g_autofree gchar *detail = lattice_call_dup_summary(active);

		gtk_label_set_text(GTK_LABEL(chat->call_banner_label), title);
		gtk_label_set_text(GTK_LABEL(chat->call_banner_detail), detail);
		gtk_widget_set_visible(chat->call_banner_return, TRUE);
		/* picture-in-picture while joined (not while it still connects) */
		gtk_widget_set_visible(chat->call_pip, lattice_call_get_joined(active));
		gtk_revealer_set_reveal_child(GTK_REVEALER(chat->call_banner), TRUE);
	}
	else if (available && !joined_here && lattice_call_get_ongoing(call))
	{
		g_autofree gchar *summary = lattice_call_dup_summary(call);

		gtk_label_set_text(GTK_LABEL(chat->call_banner_label), summary);
		gtk_label_set_text(GTK_LABEL(chat->call_banner_detail), lattice_call_get_encryption_label(call));
		/* both do not fit a phone with all their words */
		gtk_button_set_label(GTK_BUTTON(chat->call_banner_video), chat->narrow ? "Video" : "Join with video");
		gtk_widget_set_visible(chat->call_banner_voice, can_join);
		gtk_widget_set_visible(chat->call_banner_video, can_join);
		gtk_revealer_set_reveal_child(GTK_REVEALER(chat->call_banner), TRUE);
	}
	else
		gtk_revealer_set_reveal_child(GTK_REVEALER(chat->call_banner), FALSE);

	/* the page: the call while we are in it */
	if (chat->room_id != NULL && chat->call_view != NULL)
	{
		view_bind(chat->call_view, joined_here ? call : NULL);
		gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), joined_here ? "call" : "room");
	}
}

static void
on_chat_call_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_gtk_call_update(user_data);
}

static void
on_chat_call_items(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)list;
	(void)position;
	(void)removed;
	(void)added;
	lattice_gtk_call_update(user_data);
}

/*
 * lattice_gtk_call_bind:
 *
 * Follows @room_id's call (NULL: none) for the header, banner and page.
 */
void
lattice_gtk_call_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
){
	LatticeCall *call;

	if (chat->call != NULL)
	{
		g_signal_handlers_disconnect_by_data(chat->call, chat);
		g_signal_handlers_disconnect_by_data(lattice_call_get_participants(chat->call), chat);
		g_clear_object(&chat->call);
	}
	call = (room_id != NULL) ? lattice_app_get_call(chat->backend->app, room_id) : NULL;
	if (call != NULL)
	{
		chat->call = g_object_ref(call);
		g_signal_connect(call, "notify", G_CALLBACK(on_chat_call_notify), chat);
		g_signal_connect(lattice_call_get_participants(call), "items-changed", G_CALLBACK(on_chat_call_items), chat);
	}
	if (chat->widgets_gone || chat->call_view == NULL)
		return;
	if (room_id == NULL)
	{
		view_bind(chat->call_view, NULL);
		gtk_widget_set_visible(chat->call_voice_button, FALSE);
		gtk_widget_set_visible(chat->call_video_button, FALSE);
		gtk_revealer_set_reveal_child(GTK_REVEALER(chat->call_banner), FALSE);
		return;
	}
	lattice_gtk_call_update(chat);
}

/* ── incoming calls ──────────────────────────────────────────────────── */

static void
hide_incoming(
	LatticeGtkBackend *self
){
	if (self->incoming_call != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->incoming_call, self);
		g_clear_object(&self->incoming_call);
		lattice_gtk_tray_call_rings(self, FALSE);
	}
	if (self->incoming != NULL)
		gtk_revealer_set_reveal_child(GTK_REVEALER(self->incoming), FALSE);
}

static void
on_incoming_ringing(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	if (!lattice_call_get_ringing(LATTICE_CALL(object)))
		hide_incoming(user_data);
}

static void
on_accept_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self;
	g_autoptr(LatticeCall) call = NULL;

	(void)button;
	self = user_data;
	if (self->incoming_call == NULL)
		return;
	call = g_object_ref(self->incoming_call);
	hide_incoming(self);
	lattice_gtk_call_join(self, call, lattice_call_get_ring_intent(call), TRUE);
}

static void
on_decline_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	(void)button;
	self = user_data;
	if (self->incoming_call != NULL && !lattice_call_decline(self->incoming_call, &error))
		lattice_gtk_toast(self, error->message);
	hide_incoming(self);
}

/* LatticeApp::incoming-call: the card, until it stops ringing. */
static void
on_incoming_call(
	LatticeApp  *app,
	LatticeCall *call,
	gpointer     user_data
){
	LatticeGtkBackend *self;
	LatticeRoomListItem *room;
	g_autofree gchar *detail = NULL;
	GListModel *members;
	const gchar *avatar;
	guint i;

	self = user_data;
	if (self->incoming == NULL || !lattice_call_get_ringing(call))
		return;
	hide_incoming(self);
	self->incoming_call = g_object_ref(call);
	g_signal_connect(call, "notify::ringing", G_CALLBACK(on_incoming_ringing), self);
	room = lattice_room_list_model_lookup(lattice_app_get_rooms(app), lattice_call_get_room_id(call));
	gtk_label_set_text(GTK_LABEL(self->incoming_title), lattice_call_get_caller_name(call));
	detail = g_strdup_printf("Incoming %s call%s%s",
	                         lattice_call_get_ring_intent(call) == LATTICE_CALL_INTENT_VIDEO ? "video" : "voice",
	                         room != NULL && (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_DM) == 0
	                         ? " \xc2\xb7 " : "",
	                         room != NULL && (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_DM) == 0
	                         ? lattice_room_list_item_get_name(room) : "");
	gtk_label_set_text(GTK_LABEL(self->incoming_detail), detail);
	adw_avatar_set_text(ADW_AVATAR(self->incoming_avatar), lattice_call_get_caller_name(call));
	adw_avatar_set_custom_image(ADW_AVATAR(self->incoming_avatar), NULL);
	g_object_set_data(G_OBJECT(self->incoming_avatar), "lattice-media-key", NULL);
	avatar = NULL;
	members = lattice_app_get_members(app, lattice_call_get_room_id(call));
	for (i = 0; members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(m), lattice_call_get_caller_id(call)) == 0)
		{
			avatar = lattice_member_get_avatar_mxc(m);
			lattice_gtk_media_load_avatar(self, self->incoming_avatar, avatar);
			break;
		}
	}
	gtk_button_set_icon_name(GTK_BUTTON(self->incoming_accept),
	                         lattice_call_get_ring_intent(call) == LATTICE_CALL_INTENT_VIDEO
	                         ? "camera-video-symbolic" : "call-start-symbolic");
	gtk_revealer_set_reveal_child(GTK_REVEALER(self->incoming), TRUE);
	lattice_gtk_tray_call_rings(self, TRUE);
}

/*
 * lattice_gtk_call_incoming_new:
 *
 * The incoming-call card, top centre over the window (an overlay child).
 */
GtkWidget *
lattice_gtk_call_incoming_new(
	LatticeGtkBackend *self
){
	GtkWidget *card;
	GtkWidget *text;
	GtkWidget *decline;

	self->incoming = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(self->incoming), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
	gtk_widget_set_halign(self->incoming, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(self->incoming, GTK_ALIGN_START);
	card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
	gtk_widget_add_css_class(card, "lattice-call-incoming");
	self->incoming_avatar = adw_avatar_new(48, NULL, TRUE);
	gtk_box_append(GTK_BOX(card), self->incoming_avatar);
	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	gtk_widget_set_size_request(text, 200, -1);
	self->incoming_title = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->incoming_title), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(self->incoming_title), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(self->incoming_title, "title-4");
	gtk_box_append(GTK_BOX(text), self->incoming_title);
	self->incoming_detail = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->incoming_detail), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(self->incoming_detail), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(self->incoming_detail, "lattice-call-incoming-detail");
	gtk_box_append(GTK_BOX(text), self->incoming_detail);
	gtk_box_append(GTK_BOX(card), text);
	decline = gtk_button_new_from_icon_name("call-stop-symbolic");
	gtk_widget_add_css_class(decline, "lattice-call-decline");
	gtk_widget_set_tooltip_text(decline, "Decline");
	gtk_widget_set_valign(decline, GTK_ALIGN_CENTER);
	g_signal_connect(decline, "clicked", G_CALLBACK(on_decline_clicked), self);
	gtk_box_append(GTK_BOX(card), decline);
	self->incoming_accept = gtk_button_new_from_icon_name("call-start-symbolic");
	gtk_widget_add_css_class(self->incoming_accept, "lattice-call-accept");
	gtk_widget_set_tooltip_text(self->incoming_accept, "Accept");
	gtk_widget_set_valign(self->incoming_accept, GTK_ALIGN_CENTER);
	g_signal_connect(self->incoming_accept, "clicked", G_CALLBACK(on_accept_clicked), self);
	gtk_box_append(GTK_BOX(card), self->incoming_accept);
	gtk_revealer_set_child(GTK_REVEALER(self->incoming), card);
	g_signal_connect(self->app, "incoming-call", G_CALLBACK(on_incoming_call), self);
	return self->incoming;
}

static void
on_active_joined(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self;

	(void)object;
	(void)pspec;
	self = user_data;
	lattice_gtk_tiles_foreach(self, lattice_gtk_call_update);
#ifdef __ANDROID__
	if (!lattice_app_get_demo(self->app))
		sync_phone(self, self->active_call);
#endif
}

/*
 * lattice_gtk_call_view_free:
 *
 * A pane's call view goes, with the window or with its pane alone: while the
 * widgets are there when it is the pane, for the view follows the window's
 * surface and a call that goes on without it.  The second time does nothing.
 */
void
lattice_gtk_call_view_free(
	LatticeGtkChat *chat
){
	LatticeGtkCallView *view = chat->call_view;

	if (view == NULL)
		return;
	view_bind(view, NULL);
	g_clear_handle_id(&view->relayout_id, g_source_remove);
	if (!chat->widgets_gone)
	{
		/* its surface is watched only while it is on the screen */
		if (gtk_widget_get_mapped(view->root))
			on_view_unmap(view->root, view);
		g_signal_handlers_disconnect_by_data(view->root, view);
	}
	/* a device list that fills later finds no view */
	if (view->devices_box != NULL && !chat->widgets_gone)
		g_object_set_data(G_OBJECT(view->devices_box), "lattice-gtk-call-view", NULL);
	g_ptr_array_unref(view->tiles);
	g_free(view);
	chat->call_view = NULL;
}

/*
 * lattice_gtk_call_stop:
 *
 * The window is going: leave the call (unless another client of the
 * daemon may show it), let go of every one.
 */
void
lattice_gtk_call_stop(
	LatticeGtkBackend *self
){
	if (self->app != NULL)
	{
		g_signal_handlers_disconnect_by_func(self->app, on_incoming_call, self);
		lattice_app_leave_calls(self->app);
	}
	/* the window is destroyed by now, and this card with it */
	self->incoming = NULL;
	hide_incoming(self);
	if (self->active_call != NULL)
	{
		g_signal_handlers_disconnect_by_func(self->active_call, on_active_joined, self);
		g_clear_object(&self->active_call);
	}
	self->phone_turns = FALSE;
	/* every pane's call view */
	lattice_gtk_tiles_foreach(self, lattice_gtk_call_view_free);
}

/*
 * lattice_gtk_call_track:
 *
 * Follows the joined call so the banner in other rooms says "Return".
 */
void
lattice_gtk_call_track(
	LatticeGtkBackend *self,
	LatticeCall       *call
){
	if (self->active_call == call)
		return;
	if (self->active_call != NULL)
		g_signal_handlers_disconnect_by_func(self->active_call, on_active_joined, self);
	g_set_object(&self->active_call, call);
	if (call != NULL)
		g_signal_connect(call, "notify::joined", G_CALLBACK(on_active_joined), self);
#ifdef __ANDROID__
	lattice_screen_cast_set_phone(ask_phone_screen, show_phone_screen, stop_phone_screen, self);
	if (call != NULL)
		g_signal_connect(call, "notify::camera-enabled", G_CALLBACK(on_active_joined), self);
	if (self->window != NULL && !self->phone_turns)
	{
		lattice_gtk_window_follow_surface(self->window, "layout", G_CALLBACK(on_phone_turned), self);
		self->phone_turns = TRUE;
	}
#endif
}

/*
 * lattice_gtk_call_command:
 *
 * /call, /videocall, /hangup, /mute, /camera, /answer, /decline from the
 * composer; liblattice says what they do.
 */
gboolean
lattice_gtk_call_command(
	LatticeGtkBackend *self,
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
		lattice_gtk_toast(self, "There is no call in this room");
		return TRUE;
	}
	if (g_strcmp0(command, "call") == 0 || g_strcmp0(command, "videocall") == 0)
	{
		lattice_gtk_call_join(self, call, g_strcmp0(command, "videocall") == 0 ? LATTICE_CALL_INTENT_VIDEO
		                                                                       : LATTICE_CALL_INTENT_AUDIO, FALSE);
		return TRUE;
	}
	if (g_strcmp0(command, "answer") == 0 && lattice_call_get_ringing(call))
	{
		lattice_gtk_call_join(self, call, lattice_call_get_ring_intent(call), TRUE);
		return TRUE;
	}
	/* /screenshare: the picker gets this window as its parent */
	if (g_strcmp0(command, "screenshare") == 0)
	{
		g_autofree gchar *arg = g_strstrip(g_strdup(argument != NULL ? argument : ""));
		gboolean on;

		if (*arg == '\0')
			on = !lattice_call_get_screen_sharing(call);
		else if (g_ascii_strcasecmp(arg, "on") == 0 || g_ascii_strcasecmp(arg, "off") == 0)
			on = g_ascii_strcasecmp(arg, "on") == 0;
		else
		{
			lattice_gtk_toast(self, "/screenshare: expected on, off or nothing");
			return TRUE;
		}
		share_screen(self, call, on);
		return TRUE;
	}
	if (!lattice_call_run_command(call, command, argument, &feedback, &error))
		lattice_gtk_toast(self, error->message);
	else if (feedback != NULL)
		lattice_gtk_toast(self, feedback);
	return TRUE;
}

/* LATTICE_SCREENSHOT_CALL=screenshare: once the demo call connects, share
 * (the demo shares a test pattern; no portal is asked). */
static void
on_screenshot_joined(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeCall *call;

	(void)pspec;
	call = LATTICE_CALL(object);
	if (lattice_call_get_state(call) != LATTICE_CALL_STATE_CONNECTED)
		return;
	g_signal_handlers_disconnect_by_func(call, on_screenshot_joined, user_data);
	share_screen(user_data, call, TRUE);
}

/* LATTICE_SCREENSHOT_CALL=pip: once the demo call connects, open another
 * room: the banner's picture-in-picture shows the call. */
static void
on_screenshot_pip(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeCall *call;

	(void)pspec;
	call = LATTICE_CALL(object);
	if (lattice_call_get_state(call) != LATTICE_CALL_STATE_CONNECTED)
		return;
	g_signal_handlers_disconnect_by_func(call, on_screenshot_pip, user_data);
	lattice_gtk_sidebar_select_room(user_data, LATTICE_DEMO_ROOM_ID);
}

/*
 * lattice_gtk_call_screenshot:
 *
 * LATTICE_SCREENSHOT_CALL (headless screenshots of the demo only):
 * "video" joins the open room's call with video, "screenshare" also
 * shares this session's screen once connected, "pip" opens another room
 * once connected (picture-in-picture in the banner), "incoming" makes the
 * demo's direct chat with Alice ring, "proxy" shows the question before a
 * call goes around matrix.proxy (a demo call never asks it; an example of
 * the library's words).
 */
void
lattice_gtk_call_screenshot(
	LatticeGtkBackend *self,
	const gchar       *what
){
	if ((g_strcmp0(what, "video") == 0 || g_strcmp0(what, "screenshare") == 0 || g_strcmp0(what, "pip") == 0) &&
	    self->chat != NULL && self->chat->call != NULL)
	{
		LatticeCall *call = self->chat->call;

		lattice_gtk_call_join(self, call, LATTICE_CALL_INTENT_VIDEO, FALSE);
		if (g_strcmp0(what, "screenshare") == 0)
			g_signal_connect(call, "notify::state", G_CALLBACK(on_screenshot_joined), self);
		else if (g_strcmp0(what, "pip") == 0)
			g_signal_connect(call, "notify::state", G_CALLBACK(on_screenshot_pip), self);
	}
	else if (g_strcmp0(what, "incoming") == 0)
		lattice_app_demo_ring(self->app, "!dm-alice:lattice.demo");
	else if (g_strcmp0(what, "proxy") == 0 && lattice_app_get_demo(self->app) && self->chat != NULL && self->chat->call != NULL)
	{
		JoinRequest *r = g_new0(JoinRequest, 1);

		r->self = self;
		r->call = g_object_ref(self->chat->call);
		r->intent = LATTICE_CALL_INTENT_AUDIO;
		ask_direct_media(r, "A proxy is set (matrix.proxy), but the sound and pictures of a call cannot go through it: "
		                 "the call server will see this computer's own IP address. Join and connect directly?");
	}
}

/*
 * lattice_gtk_call_smoke_ready:
 * @self: the backend
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_CALL=1, headless): whether the call
 * view already shows what lattice_gtk_call_report() is checked for, so
 * the screenshot waits for the demo's frames instead of sampling after a
 * fixed delay.  With GStreamer built in: picture-in-picture with a picture
 * (LATTICE_SCREENSHOT_CALL=pip), else the stage drawing the presenter's
 * screen and at least two tiles playing video.  Without it: the stage (or
 * picture-in-picture) shown.  Always TRUE outside the call smoke run.
 *
 * Returns: TRUE when the report can be taken
 */
gboolean
lattice_gtk_call_smoke_ready(
	LatticeGtkBackend *self
){
	LatticeGtkCallView *view;
	gboolean media;
	guint i;
	guint video;

	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_CALL"), "1") != 0 || self->chat == NULL)
		return TRUE;
	media = lattice_call_is_supported();
	/* picture-in-picture: only once another room is open */
	if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_CALL"), "pip") == 0)
		return self->chat->call_pip != NULL && gtk_widget_get_visible(self->chat->call_pip) &&
		       (!media || gtk_picture_get_paintable(GTK_PICTURE(self->chat->call_pip_picture)) != NULL);
	view = self->chat->call_view;
	if (view == NULL || !gtk_widget_get_visible(view->stage))
		return FALSE;
	if (!media)
		return TRUE;
	if (gtk_picture_get_paintable(GTK_PICTURE(view->stage_picture)) == NULL)
		return FALSE;
	video = 0;
	for (i = 0; i < view->tiles->len; i++)
		if (gtk_widget_get_visible(((Tile *)g_ptr_array_index(view->tiles, i))->picture))
			video++;
	return video >= 2;
}

/*
 * lattice_gtk_call_report:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_CALL=1, headless): what the call view
 * draws, for the script to check.
 */
void
lattice_gtk_call_report(
	LatticeGtkBackend *self
){
	LatticeGtkCallView *view;
	guint i;
	guint video;

	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_CALL"), "1") != 0 || self->chat == NULL ||
	    self->chat->call_view == NULL)
		return;
	/* picture-in-picture, while the call is elsewhere */
	if (self->chat->call_pip != NULL && gtk_widget_get_visible(self->chat->call_pip))
	{
		g_print("gui-smoke: picture-in-picture shown, %s\n",
		        gtk_picture_get_paintable(GTK_PICTURE(self->chat->call_pip_picture)) != NULL ? "with a picture"
		                                                                                    : "no picture");
		return;
	}
	view = self->chat->call_view;
	video = 0;
	for (i = 0; i < view->tiles->len; i++)
		if (gtk_widget_get_visible(((Tile *)g_ptr_array_index(view->tiles, i))->picture))
			video++;
	g_print("gui-smoke: call view with %u tiles, %u showing video, %s (%s)\n", view->tiles->len, video,
	        view->call != NULL ? lattice_call_get_encryption_label(view->call) : "no call",
	        lattice_call_is_supported() ? "calls built in" : "no calls in this build");
	g_print("gui-smoke: screen share stage %s, %s\n", gtk_widget_get_visible(view->stage) ? "shown" : "hidden",
	        gtk_picture_get_paintable(GTK_PICTURE(view->stage_picture)) != NULL ? "drawing a shared screen"
	                                                                             : "no shared screen drawn");
}
