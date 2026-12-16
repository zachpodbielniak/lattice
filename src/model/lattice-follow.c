/* lattice-follow.c - "stick to the bottom" logic for a transcript
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The whole follow behaviour of a chat view, without a widget: whether
 * new messages scroll the view (armed) or pile up behind a "jump to
 * latest" pill (disarmed), and how many arrived unseen.  The frontend
 * reports three kinds of event and obeys the answers:
 *
 *   - the reader scrolled              -> lattice_follow_user_scrolled()
 *   - the content or viewport resized  -> lattice_follow_layout_changed()
 *                                         (TRUE: scroll to the end now)
 *   - items arrived at the end         -> lattice_follow_items_added()
 *                                         (TRUE: scroll to the end)
 *
 * Only the reader's own scrolling disarms.  A layout change never does:
 * content growing under a reader at the bottom leaves them a few pixels
 * short of the new end, and treating that as "they scrolled up" is the
 * classic way a chat view stops following.
 */

#include "lattice.h"

struct _LatticeFollow
{
	GObject  parent_instance;

	gboolean following;
	guint    unseen;
	gdouble  threshold;
};

G_DEFINE_FINAL_TYPE(LatticeFollow, lattice_follow, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_FOLLOWING,
	PROP_UNSEEN,
	PROP_PILL_VISIBLE,
	PROP_THRESHOLD,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_follow_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeFollow *self;

	self = LATTICE_FOLLOW(object);
	switch (prop_id)
	{
	case PROP_FOLLOWING:
		g_value_set_boolean(value, self->following);
		break;
	case PROP_UNSEEN:
		g_value_set_uint(value, self->unseen);
		break;
	case PROP_PILL_VISIBLE:
		g_value_set_boolean(value, !self->following);
		break;
	case PROP_THRESHOLD:
		g_value_set_double(value, self->threshold);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_follow_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeFollow *self;

	self = LATTICE_FOLLOW(object);
	switch (prop_id)
	{
	case PROP_THRESHOLD:
		lattice_follow_set_threshold(self, g_value_get_double(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_follow_class_init(
	LatticeFollowClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = lattice_follow_get_property;
	object_class->set_property = lattice_follow_set_property;

	/**
	 * LatticeFollow:following:
	 *
	 * Whether new items scroll the view to the end (armed).
	 */
	props[PROP_FOLLOWING] = g_param_spec_boolean("following", NULL, NULL, TRUE,
	                                             G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                             G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeFollow:unseen:
	 *
	 * Items that arrived while not following.
	 */
	props[PROP_UNSEEN] = g_param_spec_uint("unseen", NULL, NULL, 0, G_MAXUINT, 0,
	                                       G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeFollow:pill-visible:
	 *
	 * Whether the "jump to latest" affordance is shown.
	 */
	props[PROP_PILL_VISIBLE] = g_param_spec_boolean("pill-visible", NULL, NULL, FALSE,
	                                                G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                                G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeFollow:threshold:
	 *
	 * Distance from the end that still counts as the bottom.
	 */
	props[PROP_THRESHOLD] = g_param_spec_double("threshold", NULL, NULL, 0.0, G_MAXDOUBLE,
	                                            LATTICE_FOLLOW_THRESHOLD,
	                                            G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
	                                            G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_follow_init(
	LatticeFollow *self
){
	self->following = TRUE;
	self->threshold = LATTICE_FOLLOW_THRESHOLD;
}

/**
 * lattice_follow_is_at_bottom:
 * @value: the scroller's position
 * @page_size: the visible extent
 * @upper: the content's extent
 * @threshold: tolerance; negative means %LATTICE_FOLLOW_THRESHOLD
 *
 * Whether a reader at @value is at the live end of the transcript.
 * Content shorter than the viewport is always at the bottom.
 *
 * Returns: %TRUE within @threshold of the end
 */
gboolean
lattice_follow_is_at_bottom(
	gdouble value,
	gdouble page_size,
	gdouble upper,
	gdouble threshold
){
	gdouble bottom;

	if (threshold < 0.0)
		threshold = LATTICE_FOLLOW_THRESHOLD;
	bottom = upper - page_size;
	if (bottom <= 0.0)
		return TRUE;
	return (bottom - value) <= threshold;
}

/**
 * lattice_follow_new:
 *
 * Returns: (transfer full): a new follower, armed
 */
LatticeFollow *
lattice_follow_new(void)
{
	return g_object_new(LATTICE_TYPE_FOLLOW, NULL);
}

/* Sets both fields, notifying only what changed. */
static void
set_state(
	LatticeFollow *self,
	gboolean       following,
	guint          unseen
){
	g_object_freeze_notify(G_OBJECT(self));
	if (self->following != following)
	{
		self->following = following;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_FOLLOWING]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PILL_VISIBLE]);
	}
	if (self->unseen != unseen)
	{
		self->unseen = unseen;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNSEEN]);
	}
	g_object_thaw_notify(G_OBJECT(self));
}

/**
 * lattice_follow_get_following:
 * @self: a #LatticeFollow
 *
 * Returns: whether new items scroll to the end
 */
gboolean
lattice_follow_get_following(
	LatticeFollow *self
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), FALSE);
	return self->following;
}

/**
 * lattice_follow_get_unseen:
 * @self: a #LatticeFollow
 *
 * Returns: items that arrived while not following
 */
guint
lattice_follow_get_unseen(
	LatticeFollow *self
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), 0);
	return self->unseen;
}

/**
 * lattice_follow_get_pill_visible:
 * @self: a #LatticeFollow
 *
 * Returns: whether to show "jump to latest"
 */
gboolean
lattice_follow_get_pill_visible(
	LatticeFollow *self
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), FALSE);
	return !self->following;
}

/**
 * lattice_follow_get_threshold:
 * @self: a #LatticeFollow
 *
 * Returns: the bottom tolerance
 */
gdouble
lattice_follow_get_threshold(
	LatticeFollow *self
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), LATTICE_FOLLOW_THRESHOLD);
	return self->threshold;
}

/**
 * lattice_follow_set_threshold:
 * @self: a #LatticeFollow
 * @threshold: the bottom tolerance (a terminal passes rows, GTK pixels)
 *
 * Sets #LatticeFollow:threshold; negative values are clamped to 0.
 */
void
lattice_follow_set_threshold(
	LatticeFollow *self,
	gdouble        threshold
){
	g_return_if_fail(LATTICE_IS_FOLLOW(self));
	threshold = MAX(threshold, 0.0);
	if (self->threshold == threshold)
		return;
	self->threshold = threshold;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_THRESHOLD]);
}

/**
 * lattice_follow_user_scrolled:
 * @self: a #LatticeFollow
 * @value: the scroller's position after the reader moved it
 * @page_size: the visible extent
 * @upper: the content's extent
 *
 * The reader scrolled.  At the bottom this arms the follower and clears
 * the unseen count; anywhere else it disarms it.
 */
void
lattice_follow_user_scrolled(
	LatticeFollow *self,
	gdouble        value,
	gdouble        page_size,
	gdouble        upper
){
	g_return_if_fail(LATTICE_IS_FOLLOW(self));
	if (lattice_follow_is_at_bottom(value, page_size, upper, self->threshold))
		set_state(self, TRUE, 0);
	else
		set_state(self, FALSE, self->unseen);
}

/**
 * lattice_follow_leave_bottom:
 * @self: a #LatticeFollow
 *
 * The view goes somewhere else on purpose (to a message that was searched
 * for): following stops, so that rows being measured on the way do not
 * pull it back to the end.  Tell lattice_follow_user_scrolled() where it
 * came to rest, which follows again if that is the bottom after all.
 */
void
lattice_follow_leave_bottom(
	LatticeFollow *self
){
	g_return_if_fail(LATTICE_IS_FOLLOW(self));
	set_state(self, FALSE, self->unseen);
}

/**
 * lattice_follow_layout_changed:
 * @self: a #LatticeFollow
 * @value: the scroller's position
 * @page_size: the visible extent
 * @upper: the content's extent
 *
 * The content or the viewport changed size (GTK: `notify::upper` and
 * `notify::page-size`).  Never disarms.
 *
 * Returns: %TRUE if the frontend should scroll to the end now
 */
gboolean
lattice_follow_layout_changed(
	LatticeFollow *self,
	gdouble        value,
	gdouble        page_size,
	gdouble        upper
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), FALSE);
	if (!self->following)
		return FALSE;
	return !lattice_follow_is_at_bottom(value, page_size, upper, 0.0);
}

/**
 * lattice_follow_items_added:
 * @self: a #LatticeFollow
 * @n_items: items that arrived at the end
 * @own: whether the user sent one of them
 *
 * New items arrived at the live end.  Sending re-arms the follower (you
 * always see what you sent); otherwise a disarmed follower counts them
 * as unseen.
 *
 * Returns: %TRUE if the frontend should scroll to the end
 */
gboolean
lattice_follow_items_added(
	LatticeFollow *self,
	guint          n_items,
	gboolean       own
){
	g_return_val_if_fail(LATTICE_IS_FOLLOW(self), FALSE);
	if (own)
	{
		set_state(self, TRUE, 0);
		return TRUE;
	}
	if (self->following)
		return n_items > 0;
	set_state(self, FALSE, (self->unseen > G_MAXUINT - n_items) ? G_MAXUINT : self->unseen + n_items);
	return FALSE;
}

/**
 * lattice_follow_jump_to_bottom:
 * @self: a #LatticeFollow
 *
 * The reader asked for the latest (the pill, End): arms the follower and
 * clears the unseen count.  The frontend then scrolls.
 */
void
lattice_follow_jump_to_bottom(
	LatticeFollow *self
){
	g_return_if_fail(LATTICE_IS_FOLLOW(self));
	set_state(self, TRUE, 0);
}
