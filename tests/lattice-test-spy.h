/* lattice-test-spy.h - an items-changed spy for GListModel tests
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Keeps a shadow copy of a model's items and applies every items-changed
 * to it exactly as a list widget would.  If the model ever reports a
 * range that does not fit the shadow, or the shadow ends up different
 * from the model, the signals were not precise.
 */

#ifndef LATTICE_TEST_SPY_H
#define LATTICE_TEST_SPY_H

#include <gio/gio.h>

typedef struct
{
	GListModel *model;
	GPtrArray  *shadow;
	guint       calls;
	guint       last_position;
	guint       last_removed;
	guint       last_added;
	gulong      handler;
} Spy;

static void
spy_on_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	Spy *spy;
	guint i;

	spy = user_data;
	g_assert_cmpuint(position + removed, <=, spy->shadow->len);
	g_ptr_array_remove_range(spy->shadow, position, removed);
	for (i = 0; i < added; i++)
		g_ptr_array_insert(spy->shadow, (gint)(position + i), g_list_model_get_item(model, position + i));
	g_assert_cmpuint(spy->shadow->len, ==, g_list_model_get_n_items(model));
	spy->calls++;
	spy->last_position = position;
	spy->last_removed = removed;
	spy->last_added = added;
}

static void
spy_init(
	Spy        *spy,
	GListModel *model
){
	guint i;

	spy->model = model;
	spy->shadow = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
		g_ptr_array_add(spy->shadow, g_list_model_get_item(model, i));
	spy->calls = 0;
	spy->handler = g_signal_connect(model, "items-changed", G_CALLBACK(spy_on_items_changed), spy);
}

/* The shadow matches the model item for item. */
static void
spy_check(
	Spy *spy
){
	guint i;

	g_assert_cmpuint(spy->shadow->len, ==, g_list_model_get_n_items(spy->model));
	for (i = 0; i < spy->shadow->len; i++)
	{
		gpointer item;

		item = g_list_model_get_item(spy->model, i);
		g_assert_true(item == spy->shadow->pdata[i]);
		g_object_unref(item);
	}
}

static void
spy_expect(
	Spy   *spy,
	guint  position,
	guint  removed,
	guint  added
){
	spy_check(spy);
	g_assert_cmpuint(spy->last_position, ==, position);
	g_assert_cmpuint(spy->last_removed, ==, removed);
	g_assert_cmpuint(spy->last_added, ==, added);
}

static void
spy_clear(
	Spy *spy
){
	g_signal_handler_disconnect(spy->model, spy->handler);
	g_ptr_array_unref(spy->shadow);
}

#endif /* LATTICE_TEST_SPY_H */
