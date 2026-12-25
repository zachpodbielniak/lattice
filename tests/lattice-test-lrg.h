/* lattice-test-lrg.h - the libregnum frontend laid out in a test
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What test-lrgui.c (the offline demo) and test-lrgui-live.c (a mock
 * homeserver, alone or behind a daemon) share: the real client on a canvas
 * without a window, fed keys by name and read back from what it laid out.
 */

#ifndef LATTICE_TEST_LRG_H
#define LATTICE_TEST_LRG_H

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	LatticeConfig     *config;
	LatticeApp        *app;
	LatticeLrgBackend *self;
} Client;

/* Lays out and records @n frames of @width by @height. */
G_GNUC_UNUSED static void
frames(
	Client *c,
	gint    width,
	gint    height,
	guint   n
){
	c->self->width = width;
	c->self->height = height;
	lrg_widget_set_size(LRG_WIDGET(c->self->canvas), (gfloat)width, (gfloat)height);
	lrg_widget_set_size(LRG_WIDGET(c->self->shell), (gfloat)width, (gfloat)height);
	while (n-- > 0)
	{
		guint spins = 0;

		while (spins++ < 50 && g_main_context_iteration(NULL, FALSE))
			;
		c->self->clock += 1.0 / 60.0;
		lattice_lrg_security_poll(c->self);
		(void)lattice_lrg_scene_step(c->self, 1.0f / 60.0f);
		(void)lrg_canvas_update(c->self->canvas, 1.0f / 60.0f);
		(void)lrg_canvas_record(c->self->canvas);
	}
}

G_GNUC_UNUSED static void
client_down(
	Client *c
){
	guint spins = 0;

	lattice_lrg_teardown(c->self);
	lattice_lrg_finish(c->self);
	while (spins++ < 200 && g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&c->self);
	g_clear_object(&c->app);
	g_clear_object(&c->config);
}

G_GNUC_UNUSED static void
press(
	Client      *c,
	const gchar *keys
){
	g_auto(GStrv) all = g_strsplit(keys, " ", -1);
	guint i;

	for (i = 0; all[i] != NULL; i++)
		(void)lattice_lrg_keys_feed(c->self, all[i]);
	frames(c, 1280, 800, 2);
}

/* Whether a short text containing @part was laid out since the last clear. */
G_GNUC_UNUSED static gboolean
drew(
	Client      *c,
	const gchar *part
){
	GHashTableIter iter;
	gpointer key;

	g_hash_table_iter_init(&iter, c->self->labels);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		if (strstr(key, part) != NULL)
			return TRUE;
	return FALSE;
}

/* Skips where the machine has no font at all. */
G_GNUC_UNUSED static gboolean
no_font(void)
{
	if (lrg_paint_font_get_system_default() != NULL)
		return FALSE;
	g_test_skip("no usable system font");
	return TRUE;
}

G_GNUC_UNUSED static void
on_secret_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error));
	g_assert_no_error(error);
	*(gboolean *)user_data = TRUE;
}

/* Enter given to the entry that has the focus, as the window gives it. */
G_GNUC_UNUSED static void
press_enter(
	Client *c
){
	LrgCanvasInput input;

	lrg_canvas_input_init(&input);
	input.keys[0] = GRL_KEY_ENTER;
	input.n_keys = 1;
	lrg_canvas_process_input(c->self->canvas, &input);
}

/* Waits until @page is shown with @fields entries. */
G_GNUC_UNUSED static void
until_page(
	Client  *c,
	LrgPage  page,
	guint    fields
){
	guint spins = 0;

	while ((c->self->page != page || lattice_lrg_dialog_n_fields(c->self) != fields) && spins++ < 6000)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpint(c->self->page, ==, page);
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(c->self), ==, fields);
}

G_GNUC_UNUSED static void
fill(
	Client      *c,
	const gchar *text
){
	LrgWidget *field = lrg_canvas_get_focused_widget(c->self->canvas);

	g_assert_true(LRG_IS_TEXT_INPUT(field));
	lrg_text_input_set_text(LRG_TEXT_INPUT(field), text);
	press_enter(c);
}

#endif /* LATTICE_TEST_LRG_H */
