/* test-model-follow.c - "stick to the bottom" without a widget
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <lattice.h>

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

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/follow/is-at-bottom", test_is_at_bottom);
	g_test_add_func("/follow/flow", test_follow_flow);
	g_test_add_func("/follow/leave-bottom", test_leave_bottom);
	return g_test_run();
}
