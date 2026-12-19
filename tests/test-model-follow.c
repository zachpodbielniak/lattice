/* test-model-follow.c - "stick to the bottom" without a widget
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>

#include <math.h>

static void
count_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(*(guint *)user_data)++;
}

static void
test_is_at_bottom(void)
{
	/* shorter than the viewport: always at the bottom */
	g_assert_true(lattice_follow_is_at_bottom(0, 500, 300, 32));
	g_assert_true(lattice_follow_is_at_bottom(500, 500, 1000, 32));
	g_assert_true(lattice_follow_is_at_bottom(468, 500, 1000, 32));
	g_assert_false(lattice_follow_is_at_bottom(467, 500, 1000, 32));
	g_assert_false(lattice_follow_is_at_bottom(0, 500, 1000, 0));
	/* negative threshold: the default */
	g_assert_true(lattice_follow_is_at_bottom(500 - LATTICE_FOLLOW_THRESHOLD, 500, 1000, -1));
}

static void
test_follow_flow(void)
{
	g_autoptr(LatticeFollow) f = lattice_follow_new();
	guint pill_notifies;
	gboolean pill;

	pill_notifies = 0;
	g_signal_connect(f, "notify::pill-visible", G_CALLBACK(count_notify), &pill_notifies);
	g_assert_true(lattice_follow_get_following(f));
	g_assert_false(lattice_follow_get_pill_visible(f));
	g_assert_cmpfloat(lattice_follow_get_threshold(f), ==, LATTICE_FOLLOW_THRESHOLD);

	/* armed: new items scroll */
	g_assert_true(lattice_follow_items_added(f, 1, FALSE));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 0);

	/* content grew under a reader at the bottom: follow, never disarm */
	g_assert_true(lattice_follow_layout_changed(f, 500, 500, 1100));
	g_assert_true(lattice_follow_get_following(f));
	g_assert_false(lattice_follow_layout_changed(f, 600, 500, 1100));

	/* the reader scrolls up: disarmed, arrivals counted */
	lattice_follow_user_scrolled(f, 100, 500, 1100);
	g_assert_false(lattice_follow_get_following(f));
	g_assert_true(lattice_follow_get_pill_visible(f));
	g_assert_cmpuint(pill_notifies, ==, 1);
	g_assert_false(lattice_follow_items_added(f, 2, FALSE));
	g_assert_false(lattice_follow_items_added(f, 3, FALSE));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 5);
	g_assert_false(lattice_follow_layout_changed(f, 100, 500, 2000));
	g_object_get(f, "pill-visible", &pill, NULL);
	g_assert_true(pill);

	/* scrolling back to the end re-arms and clears */
	lattice_follow_user_scrolled(f, 1490, 500, 2000);
	g_assert_true(lattice_follow_get_following(f));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 0);
	g_assert_cmpuint(pill_notifies, ==, 2);

	/* sending always shows what was sent */
	lattice_follow_user_scrolled(f, 0, 500, 2000);
	g_assert_true(lattice_follow_items_added(f, 1, TRUE));
	g_assert_true(lattice_follow_get_following(f));

	/* the pill */
	lattice_follow_user_scrolled(f, 0, 500, 2000);
	lattice_follow_items_added(f, 4, FALSE);
	lattice_follow_jump_to_bottom(f);
	g_assert_true(lattice_follow_get_following(f));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 0);

	/* the unseen count saturates */
	lattice_follow_user_scrolled(f, 0, 500, 2000);
	lattice_follow_items_added(f, G_MAXUINT, FALSE);
	lattice_follow_items_added(f, 10, FALSE);
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, G_MAXUINT);

	/* a terminal passes rows */
	lattice_follow_set_threshold(f, 1);
	g_assert_cmpfloat(lattice_follow_get_threshold(f), ==, 1);
	lattice_follow_user_scrolled(f, 78, 20, 100);
	g_assert_false(lattice_follow_get_following(f));
	lattice_follow_user_scrolled(f, 79, 20, 100);
	g_assert_true(lattice_follow_get_following(f));
	lattice_follow_set_threshold(f, -5);
	g_assert_cmpfloat(lattice_follow_get_threshold(f), ==, 0);
}

/* A jump to a message: measuring rows on the way does not pull it back. */
static void
test_leave_bottom(void)
{
	g_autoptr(LatticeFollow) f = lattice_follow_new();

	lattice_follow_leave_bottom(f);
	g_assert_false(lattice_follow_get_following(f));
	g_assert_true(lattice_follow_get_pill_visible(f));
	g_assert_false(lattice_follow_layout_changed(f, 500, 500, 4000));
	g_assert_false(lattice_follow_items_added(f, 2, FALSE));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 2);
	/* it came to rest away from the end, or at it */
	lattice_follow_user_scrolled(f, 800, 500, 4000);
	g_assert_false(lattice_follow_get_following(f));
	lattice_follow_user_scrolled(f, 3500, 500, 4000);
	g_assert_true(lattice_follow_get_following(f));
	g_assert_cmpuint(lattice_follow_get_unseen(f), ==, 0);
}

/* The wheel: a notch's distance, quick turns, the easing, terminal lines. */
static void
test_wheel(void)
{
	gdouble step;
	gdouble a;
	gdouble left;
	gint frames;

	/* further than GTK's own page^(2/3), scaled by the speed */
	step = lattice_follow_wheel_step(900, 100);
	g_assert_cmpfloat(step, >, pow(900, 2.0 / 3.0));
	g_assert_cmpfloat(step, <, 900 * 0.9);
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_step(900, 200), step * 2, 1e-9);
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_step(900, 50), step / 2, 1e-9);
	/* a small view: at least 48 px, never more than 90 % of the page */
	g_assert_cmpfloat(lattice_follow_wheel_step(20, 100), ==, 18);
	g_assert_cmpfloat(lattice_follow_wheel_step(100, 100), ==, 48);
	g_assert_cmpfloat(lattice_follow_wheel_step(400, 1000000), ==, 360);
	/* nothing to scroll; out-of-range speeds are clamped, never negative */
	g_assert_cmpfloat(lattice_follow_wheel_step(0, 100), ==, 0);
	g_assert_cmpfloat(lattice_follow_wheel_step(-5, 100), ==, 0);
	g_assert_cmpfloat(lattice_follow_wheel_step(900, -50), >, 0);
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_step(900, -50), lattice_follow_wheel_step(900, 10), 1e-9);

	/* quick turns build up to the cap; a pause or no turn before starts at 1 */
	g_assert_cmpfloat(lattice_follow_wheel_acceleration(1.0, -1, 1), ==, 1.0);
	g_assert_cmpfloat(lattice_follow_wheel_acceleration(2.0, 500000, 1), ==, 1.0);
	g_assert_cmpfloat(lattice_follow_wheel_acceleration(0.0, 1000, 1), ==, 1.0);
	a = lattice_follow_wheel_acceleration(1.0, 50000, 1);
	g_assert_cmpfloat(a, >, 1.0);
	/* a high-resolution wheel's quarter notches add a quarter as much */
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_acceleration(1.0, 5000, 0.25) - 1.0, (a - 1.0) / 4, 1e-9);
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_acceleration(1.0, 5000, -1), a, 1e-9);
	for (frames = 0; frames < 100; frames++)
		a = lattice_follow_wheel_acceleration(a, 30000, 1);
	g_assert_cmpfloat(a, ==, LATTICE_FOLLOW_WHEEL_MAX_ACCELERATION);

	/* the easing: same sign, part of the way, always ends */
	g_assert_cmpfloat(lattice_follow_wheel_ease(100, 0), ==, 0);
	g_assert_cmpfloat(lattice_follow_wheel_ease(100, -5), ==, 0);
	g_assert_cmpfloat(lattice_follow_wheel_ease(100, 16667), >, 0);
	g_assert_cmpfloat(lattice_follow_wheel_ease(100, 16667), <, 100);
	g_assert_cmpfloat(lattice_follow_wheel_ease(-100, 16667), <, 0);
	g_assert_cmpfloat(lattice_follow_wheel_ease(0.3, 16667), ==, 0.3);
	/* a stalled frame clock counts as 100 ms, never a jump past the end */
	g_assert_cmpfloat(lattice_follow_wheel_ease(100, G_MAXINT64), <, 100);
	g_assert_cmpfloat_with_epsilon(lattice_follow_wheel_ease(100, G_MAXINT64), lattice_follow_wheel_ease(100, 100000),
	                               1e-9);
	left = 300;
	for (frames = 0; frames < 1000 && left != 0.0; frames++)
		left -= lattice_follow_wheel_ease(left, 16667);
	g_assert_cmpfloat(left, ==, 0.0);
	/* done in well under half a second at 60 frames a second */
	g_assert_cmpint(frames, <, 30);

	/* terminal lines */
	g_assert_cmpuint(lattice_follow_wheel_lines(100), ==, LATTICE_FOLLOW_WHEEL_LINES);
	g_assert_cmpuint(lattice_follow_wheel_lines(200), ==, 6);
	g_assert_cmpuint(lattice_follow_wheel_lines(25), ==, 1);
	g_assert_cmpuint(lattice_follow_wheel_lines(-7), ==, 1);
	g_assert_cmpuint(lattice_follow_wheel_lines(G_MAXINT), ==, 30);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/follow/is-at-bottom", test_is_at_bottom);
	g_test_add_func("/follow/flow", test_follow_flow);
	g_test_add_func("/follow/leave-bottom", test_leave_bottom);
	g_test_add_func("/follow/wheel", test_wheel);
	return g_test_run();
}
