/* lattice-gtk-animation.c - animated images (GIF, WebP, APNG) as a GdkPaintable
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeGtkAnimation draws a LatticeAnimation (decoded by the library on
 * a worker thread, every frame already at the size it is drawn) and steps
 * through its frames on a timeout.  It never decodes anything itself: each
 * frame's RGBA becomes a GdkMemoryTexture once, without a copy.
 *
 * One paintable may be shown by several pictures (the media cache shares
 * it), and it plays only while at least one of them wants it to: a
 * picture's *watch* (lattice_gtk_animation_watch()) votes "play" when
 *
 *   - the picture is mapped (GtkListView unmaps recycled rows),
 *   - some of it is inside its scrolled window's viewport (a row the list
 *     keeps but that is scrolled out of view does not count), and
 *   - its mode says so: `always`; `hover` while the pointer is over it;
 *     `click` after its play badge was clicked (a second click stops it);
 *     `never` not at all.
 *
 * With no votes the timeout is removed: an image nobody sees costs no CPU.
 * The picture's accessible description says whether it plays ("Animated
 * image, playing" / "..., paused"), for screen readers and for
 * make gui-drive.  The mode comes from lattice_media_gif_autoplay_effective()
 * (ui.gif_autoplay, ui.animations, the desktop's animations), never from
 * here; the viewer always passes LATTICE_GIF_AUTOPLAY_ALWAYS.
 */

#include "lattice-gtk-private.h"

struct _LatticeGtkAnimation
{
	GObject           parent_instance;

	LatticeAnimation *animation;
	GPtrArray        *textures;   /* GdkTexture per frame */
	guint             frame;      /* the frame drawn now */
	guint             votes;      /* watches that want it to play */
	guint             timeout_id; /* the next frame, while playing */
};

static void lattice_gtk_animation_paintable_init(GdkPaintableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkAnimation, lattice_gtk_animation, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, lattice_gtk_animation_paintable_init))

/* ── the paintable ───────────────────────────────────────────────────── */

static void
animation_snapshot(
	GdkPaintable *paintable,
	GdkSnapshot  *snapshot,
	gdouble       width,
	gdouble       height
){
	LatticeGtkAnimation *self = LATTICE_GTK_ANIMATION(paintable);

	gdk_paintable_snapshot(GDK_PAINTABLE(g_ptr_array_index(self->textures, self->frame)), snapshot, width, height);
}

static gint
animation_get_intrinsic_width(
	GdkPaintable *paintable
){
	return (gint)lattice_animation_get_width(LATTICE_GTK_ANIMATION(paintable)->animation);
}

static gint
animation_get_intrinsic_height(
	GdkPaintable *paintable
){
	return (gint)lattice_animation_get_height(LATTICE_GTK_ANIMATION(paintable)->animation);
}

/* the size never changes, only the contents */
static GdkPaintableFlags
animation_get_flags(
	GdkPaintable *paintable
){
	(void)paintable;
	return GDK_PAINTABLE_STATIC_SIZE;
}

static GdkPaintable *
animation_get_current_image(
	GdkPaintable *paintable
){
	LatticeGtkAnimation *self = LATTICE_GTK_ANIMATION(paintable);

	return g_object_ref(GDK_PAINTABLE(g_ptr_array_index(self->textures, self->frame)));
}

static void
lattice_gtk_animation_paintable_init(
	GdkPaintableInterface *iface
){
	iface->snapshot = animation_snapshot;
	iface->get_intrinsic_width = animation_get_intrinsic_width;
	iface->get_intrinsic_height = animation_get_intrinsic_height;
	iface->get_flags = animation_get_flags;
	iface->get_current_image = animation_get_current_image;
}

static void
lattice_gtk_animation_dispose(
	GObject *object
){
	LatticeGtkAnimation *self = LATTICE_GTK_ANIMATION(object);

	g_clear_handle_id(&self->timeout_id, g_source_remove);
	G_OBJECT_CLASS(lattice_gtk_animation_parent_class)->dispose(object);
}

static void
lattice_gtk_animation_finalize(
	GObject *object
){
	LatticeGtkAnimation *self = LATTICE_GTK_ANIMATION(object);

	g_clear_pointer(&self->textures, g_ptr_array_unref);
	g_clear_object(&self->animation);
	G_OBJECT_CLASS(lattice_gtk_animation_parent_class)->finalize(object);
}

static void
lattice_gtk_animation_class_init(
	LatticeGtkAnimationClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_animation_dispose;
	G_OBJECT_CLASS(klass)->finalize = lattice_gtk_animation_finalize;
}

static void
lattice_gtk_animation_init(
	LatticeGtkAnimation *self
){
	self->textures = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * lattice_gtk_animation_new:
 * @animation: decoded frames (lattice_media_decode_animation_async())
 *
 * Returns: (transfer full): a paintable showing the first frame, paused
 *   until a watch wants it to play
 */
LatticeGtkAnimation *
lattice_gtk_animation_new(
	LatticeAnimation *animation
){
	LatticeGtkAnimation *self;
	guint w;
	guint h;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ANIMATION(animation), NULL);
	g_return_val_if_fail(lattice_animation_get_n_frames(animation) > 0, NULL);
	self = g_object_new(LATTICE_TYPE_GTK_ANIMATION, NULL);
	self->animation = g_object_ref(animation);
	w = lattice_animation_get_width(animation);
	h = lattice_animation_get_height(animation);

	/* one texture per frame, over the library's bytes (no copy) */
	for (i = 0; i < lattice_animation_get_n_frames(animation); i++)
		g_ptr_array_add(self->textures,
		                gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8,
		                                       lattice_animation_get_frame(animation, i), (gsize)w * 4));
	return self;
}

/**
 * lattice_gtk_animation_get_current_texture:
 * @self: a #LatticeGtkAnimation
 *
 * Returns: (transfer none): the frame drawn now (Copy image copies it)
 */
GdkTexture *
lattice_gtk_animation_get_current_texture(
	LatticeGtkAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_GTK_ANIMATION(self), NULL);
	return g_ptr_array_index(self->textures, self->frame);
}

/**
 * lattice_gtk_animation_is_playing:
 * @self: a #LatticeGtkAnimation
 *
 * Returns: whether frames are advancing now
 */
gboolean
lattice_gtk_animation_is_playing(
	LatticeGtkAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_GTK_ANIMATION(self), FALSE);
	return self->timeout_id != 0;
}

/**
 * lattice_gtk_animation_is_animated:
 * @self: a #LatticeGtkAnimation
 *
 * Returns: whether it has more than one frame
 */
gboolean
lattice_gtk_animation_is_animated(
	LatticeGtkAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_GTK_ANIMATION(self), FALSE);
	return lattice_animation_is_animated(self->animation);
}

/* ── playing ─────────────────────────────────────────────────────────── */

static void schedule(LatticeGtkAnimation *self);

/* the next frame is due: draw it and wait for the one after */
static gboolean
on_frame(
	gpointer user_data
){
	LatticeGtkAnimation *self = user_data;

	self->timeout_id = 0;
	self->frame = (self->frame + 1) % self->textures->len;
	gdk_paintable_invalidate_contents(GDK_PAINTABLE(self));
	schedule(self);
	return G_SOURCE_REMOVE;
}

/* waits for the current frame's delay, if anyone wants it to play */
static void
schedule(
	LatticeGtkAnimation *self
){
	guint delay;

	if (self->votes == 0 || self->timeout_id != 0 || self->textures->len < 2)
		return;
	delay = lattice_animation_get_delay_ms(self->animation, self->frame);
	self->timeout_id = g_timeout_add(MAX(delay, LATTICE_ANIMATION_MIN_DELAY_MS), on_frame, self);
	g_source_set_name_by_id(self->timeout_id, "[lattice] animated image");
}

/* one watch more (or fewer) wants it to play */
static void
vote(
	LatticeGtkAnimation *self,
	gboolean             play
){
	if (play)
	{
		self->votes++;
		schedule(self);
		return;
	}
	g_return_if_fail(self->votes > 0);
	self->votes--;
	if (self->votes == 0)
		g_clear_handle_id(&self->timeout_id, g_source_remove);
}

/* ── watches: one per picture ────────────────────────────────────────── */

typedef struct
{
	GtkWidget           *picture;   /* not a ref: the watch lives on it */
	LatticeGtkAnimation *animation; /* ref */
	LatticeGifAutoplay   mode;
	GtkWidget           *badge;     /* click mode: the play button, or NULL */
	GtkEventController  *motion;    /* hover mode: on the picture, or NULL */
	GtkAdjustment       *vadj;      /* the viewport's, while mapped (ref) */
	gulong               vadj_value;
	gulong               vadj_changed;
	guint                settle_id; /* the tick callback waiting for a layout, or 0 */
	guint                settle_frames; /* frames it still looks at */
	gboolean             hovered;
	gboolean             clicked;
	gboolean             voting;    /* this watch's vote is counted */
	gchar               *what;      /* "Animated image" or the item's name */
} Watch;

/* whether some of the picture is inside its scrolled window's viewport */
static gboolean
in_view(
	Watch *w
){
	GtkWidget *scroller;
	graphene_rect_t bounds;

	scroller = gtk_widget_get_ancestor(w->picture, GTK_TYPE_SCROLLED_WINDOW);
	if (scroller == NULL)
		return TRUE;
	if (!gtk_widget_compute_bounds(w->picture, scroller, &bounds))
		return FALSE;
	return bounds.origin.y + bounds.size.height > 0 && bounds.origin.y < gtk_widget_get_height(scroller) &&
	       bounds.origin.x + bounds.size.width > 0 && bounds.origin.x < gtk_widget_get_width(scroller);
}

/* says whether it plays, for screen readers (and make gui-drive) */
static void
describe(
	Watch *w
){
	g_autofree gchar *text = NULL;

	text = g_strdup_printf("%s, %s", w->what,
	                       lattice_gtk_animation_is_playing(w->animation) ? "playing" : "paused");
	gtk_accessible_update_property(GTK_ACCESSIBLE(w->picture), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, text, -1);
}

/* recounts this watch's vote from what the picture shows now */
static void
update(
	Watch *w
){
	gboolean want;

	want = gtk_widget_get_mapped(w->picture) && in_view(w) && lattice_gtk_animation_is_animated(w->animation);
	switch (w->mode)
	{
	case LATTICE_GIF_AUTOPLAY_ALWAYS:
		break;
	case LATTICE_GIF_AUTOPLAY_HOVER:
		want = want && w->hovered;
		break;
	case LATTICE_GIF_AUTOPLAY_CLICK:
		want = want && w->clicked;
		break;
	case LATTICE_GIF_AUTOPLAY_NEVER:
	default:
		want = FALSE;
		break;
	}
	if (want != w->voting)
	{
		w->voting = want;
		vote(w->animation, want);
	}
	if (w->badge != NULL)
		gtk_widget_set_visible(w->badge, !w->clicked);
	describe(w);
}

/* a frame later: the picture is where the last layout put it */
static gboolean
on_settle_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	Watch *w = user_data;

	(void)widget;
	(void)clock;
	update(w);
	if (--w->settle_frames > 0)
		return G_SOURCE_CONTINUE;
	w->settle_id = 0;
	return G_SOURCE_REMOVE;
}

/*
 * settle:
 *
 * Looks again once the layout is done.  A picture is mapped, and the
 * viewport's adjustment changes, before the rows have their places (a tab
 * opened for the first time, rows arriving), so what in_view() sees then
 * may be wrong and nothing else would ask again until a scroll.  Tick
 * callbacks run ahead of a frame's layout: the second one sees it.
 */
static void
settle(
	Watch *w
){
	w->settle_frames = 2;
	if (w->settle_id == 0)
		w->settle_id = gtk_widget_add_tick_callback(w->picture, on_settle_tick, w, NULL);
}

/* no more looking (unmapped, or the watch goes) */
static void
unsettle(
	Watch *w
){
	if (w->settle_id != 0)
		gtk_widget_remove_tick_callback(w->picture, w->settle_id);
	w->settle_id = 0;
}

static void
on_viewport_moved(
	GtkAdjustment *adjustment,
	gpointer       user_data
){
	(void)adjustment;
	update(user_data);
	settle(user_data);
}

/* stops following the viewport (unmapped, or the watch goes) */
static void
unfollow_viewport(
	Watch *w
){
	if (w->vadj == NULL)
		return;
	g_clear_signal_handler(&w->vadj_value, w->vadj);
	g_clear_signal_handler(&w->vadj_changed, w->vadj);
	g_clear_object(&w->vadj);
}

static void
on_map(
	GtkWidget *widget,
	gpointer   user_data
){
	Watch *w = user_data;
	GtkWidget *scroller;

	(void)widget;
	unfollow_viewport(w);
	scroller = gtk_widget_get_ancestor(w->picture, GTK_TYPE_SCROLLED_WINDOW);
	if (scroller != NULL)
	{
		w->vadj = g_object_ref(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)));
		w->vadj_value = g_signal_connect(w->vadj, "value-changed", G_CALLBACK(on_viewport_moved), w);
		w->vadj_changed = g_signal_connect(w->vadj, "changed", G_CALLBACK(on_viewport_moved), w);
	}
	update(w);
	settle(w);
}

static void
on_unmap(
	GtkWidget *widget,
	gpointer   user_data
){
	Watch *w = user_data;

	(void)widget;
	unfollow_viewport(w);
	unsettle(w);
	update(w);
}

static void
on_enter(
	GtkEventControllerMotion *motion,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	Watch *w = user_data;

	(void)motion;
	(void)x;
	(void)y;
	w->hovered = TRUE;
	update(w);
}

static void
on_leave(
	GtkEventControllerMotion *motion,
	gpointer                  user_data
){
	Watch *w = user_data;

	(void)motion;
	w->hovered = FALSE;
	update(w);
}

/* click mode: the badge starts it; a click on the playing image stops it */
static void
on_badge_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Watch *w = user_data;

	(void)button;
	w->clicked = TRUE;
	update(w);
}

/*
 * A newer watch replaces this one on a live picture: its handlers, its
 * motion controller and its badge go now; the struct goes with the data.
 */
static void
watch_detach(
	Watch *w
){
	GtkWidget *overlay;

	g_signal_handlers_disconnect_by_data(w->picture, w);
	unsettle(w);
	if (w->motion != NULL)
	{
		gtk_widget_remove_controller(w->picture, w->motion);
		w->motion = NULL;
	}
	if (w->badge != NULL)
	{
		overlay = gtk_widget_get_parent(w->badge);
		if (GTK_IS_OVERLAY(overlay))
			gtk_overlay_remove_overlay(GTK_OVERLAY(overlay), w->badge);
		w->badge = NULL;
	}
}

static void
watch_free(
	gpointer data
){
	Watch *w = data;

	unfollow_viewport(w);
	if (w->voting)
		vote(w->animation, FALSE);
	g_clear_object(&w->animation);
	g_free(w->what);
	g_free(w);
}

/**
 * lattice_gtk_animation_watch:
 * @picture: the GtkPicture showing @animation
 * @animation: the paintable
 * @mode: how it plays (lattice_media_gif_autoplay_effective(); the viewer
 *   passes LATTICE_GIF_AUTOPLAY_ALWAYS)
 * @badge_parent: (nullable): for `click`, the GtkOverlay the play badge
 *   goes on (the picture's frame); %NULL adds none
 * @what: (nullable): what the accessible description calls it
 *
 * Makes @animation play in @picture as @mode says, only while @picture is
 * mapped and in its viewport.  The watch lives as long as @picture (or
 * until the next call for it, which replaces it); its vote goes with it.
 */
void
lattice_gtk_animation_watch(
	GtkWidget           *picture,
	LatticeGtkAnimation *animation,
	LatticeGifAutoplay   mode,
	GtkWidget           *badge_parent,
	const gchar         *what
){
	GtkEventController *motion;
	Watch *old;
	Watch *w;

	g_return_if_fail(GTK_IS_PICTURE(picture));
	g_return_if_fail(LATTICE_IS_GTK_ANIMATION(animation));

	/* an earlier watch on this picture goes, with its vote and handlers */
	old = g_object_get_data(G_OBJECT(picture), "lattice-animation-watch");
	if (old != NULL)
		watch_detach(old);

	/* no pointer to hover with: the badge, as where nothing hovers */
	if (mode == LATTICE_GIF_AUTOPLAY_HOVER && lattice_gtk_is_touch())
		mode = LATTICE_GIF_AUTOPLAY_CLICK;
	w = g_new0(Watch, 1);
	w->picture = picture;
	w->animation = g_object_ref(animation);
	w->mode = mode;
	w->what = g_strdup(what != NULL ? what : "Animated image");
	g_object_set_data_full(G_OBJECT(picture), "lattice-animation-watch", w, watch_free);
	g_signal_connect(picture, "map", G_CALLBACK(on_map), w);
	g_signal_connect(picture, "unmap", G_CALLBACK(on_unmap), w);

	if (mode == LATTICE_GIF_AUTOPLAY_HOVER)
	{
		motion = gtk_event_controller_motion_new();
		g_signal_connect(motion, "enter", G_CALLBACK(on_enter), w);
		g_signal_connect(motion, "leave", G_CALLBACK(on_leave), w);
		gtk_widget_add_controller(picture, motion);
		w->motion = motion;
	}
	if (mode == LATTICE_GIF_AUTOPLAY_CLICK && badge_parent != NULL && GTK_IS_OVERLAY(badge_parent) &&
	    lattice_gtk_animation_is_animated(animation))
	{
		w->badge = gtk_button_new_from_icon_name("media-playback-start-symbolic");
		gtk_widget_set_tooltip_text(w->badge, "Play the animation");
		gtk_accessible_update_property(GTK_ACCESSIBLE(w->badge), GTK_ACCESSIBLE_PROPERTY_LABEL,
		                               "Play the animation", -1);
		gtk_widget_add_css_class(w->badge, "lattice-media-badge");
		gtk_widget_add_css_class(w->badge, "circular");
		gtk_widget_add_css_class(w->badge, "osd");
		gtk_widget_set_halign(w->badge, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(w->badge, GTK_ALIGN_CENTER);
		g_signal_connect(w->badge, "clicked", G_CALLBACK(on_badge_clicked), w);
		gtk_overlay_add_overlay(GTK_OVERLAY(badge_parent), w->badge);
	}
	if (gtk_widget_get_mapped(picture))
		on_map(picture, w);
	else
		describe(w);
}

/**
 * lattice_gtk_animation_watch_stop:
 * @picture: a GtkPicture with a watch
 *
 * Click mode: stops a playing animation (the badge comes back).  Returns
 * whether it was playing, so a click on the image can stop it rather than
 * open the viewer.
 *
 * Returns: %TRUE when it stopped one
 */
gboolean
lattice_gtk_animation_watch_stop(
	GtkWidget *picture
){
	Watch *w;

	w = g_object_get_data(G_OBJECT(picture), "lattice-animation-watch");
	if (w == NULL || w->mode != LATTICE_GIF_AUTOPLAY_CLICK || !w->clicked)
		return FALSE;
	w->clicked = FALSE;
	update(w);
	return TRUE;
}
