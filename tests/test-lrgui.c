/* test-lrgui.c - the libregnum frontend itself, laid out without a window
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The real client on the offline demo account: every widget, the real
 * key maps, the real lock.  Input goes in by key name, frames are recorded
 * instead of drawn.  What reaches the screen as text is read back from the
 * layouts the frontend made.
 */

#include "lattice-lrg-private.h"

#include <glib/gstdio.h>
#include <string.h>

#define DEV   "!lattice-dev:lattice.demo"
#define ALICE "!dm-alice:lattice.demo"
#define PLAIN "!weekend:lattice.demo"

typedef struct
{
	LatticeConfig     *config;
	LatticeApp        *app;
	LatticeLrgBackend *self;
} Client;

/* Lays out and records @n frames of @width by @height. */
static void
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
		(void)lattice_lrg_scene_step(c->self, 1.0f / 60.0f);
		(void)lrg_canvas_update(c->self->canvas, 1.0f / 60.0f);
		(void)lrg_canvas_record(c->self->canvas);
	}
}

static void
client_up(
	Client      *c,
	const gchar *keymap,
	const gchar *effects
){
	memset(c, 0, sizeof(*c));
	c->config = lattice_config_new();
	g_assert_true(lattice_config_set_string(c->config, "ui.keymap", keymap, NULL));
	g_assert_true(lattice_config_set_string(c->config, "lrg.effects", effects, NULL));
	c->app = lattice_app_new(c->config);
	lattice_app_activate_demo(c->app);
	c->self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c->self, c->app);
	frames(c, 1280, 800, 3);
}

static void
client_down(
	Client *c
){
	guint spins = 0;

	lattice_lrg_teardown(c->self);
	while (spins++ < 200 && g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&c->self);
	g_clear_object(&c->app);
	g_clear_object(&c->config);
}

static void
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
static gboolean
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
static gboolean
no_font(void)
{
	if (lrg_paint_font_get_system_default() != NULL)
		return FALSE;
	g_test_skip("no usable system font");
	return TRUE;
}

/* ── tests ────────────────────────────────────────────────────────────── */

static void
test_start(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	g_assert_cmpstr(c.self->room_id, !=, NULL);
	g_assert_true(drew(&c, "Lattice Dev"));
	g_assert_cmpuint(lrg_flow_list_get_n_rows(c.self->timeline_list), >, 3);
	g_assert_true(lrg_flow_list_get_at_end(c.self->timeline_list));
	client_down(&c);
}

/* Every room of the demo opens and draws, at every size and zoom. */
static void
test_rooms_and_sizes(void)
{
	static const struct { gint w; gint h; } sizes[] = {
		{ LRG_MIN_WIDTH, LRG_MIN_HEIGHT }, { 213, 140 }, { 819, 600 }, { 1360, 860 }, { 3840, 2160 }
	};
	Client c;
	guint i;
	guint k;

	if (no_font())
		return;
	client_up(&c, "none", "full");
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(c.self->rooms)); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(c.self->rooms), i);
		g_autofree gchar *id = g_strdup(lattice_room_list_item_get_room_id(room));

		lattice_lrg_open_room(c.self, id);
		for (k = 0; k < G_N_ELEMENTS(sizes); k++)
		{
			guint first = 0;
			guint last = 0;
			guint r;

			frames(&c, sizes[k].w, sizes[k].h, 2);
			if (!lrg_flow_list_get_visible_range(c.self->timeline_list, &first, &last))
				continue;
			/* no row is wider than the conversation */
			for (r = first; r <= last; r++)
			{
				LrgWidget *w = lrg_flow_list_get_row(c.self->timeline_list, r);

				if (w != NULL)
					g_assert_cmpfloat(lrg_widget_get_width(w), <=, (gfloat)sizes[k].w);
			}
		}
	}
	client_down(&c);
}

static void
test_send(void)
{
	Client c;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "full");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline));
	lrg_text_area_insert(c.self->entry, "hello from the test");
	lattice_lrg_composer_send(c.self);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)), >, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "");
	/* and it is celebrated, within bounds */
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), >, 0);
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), <=, 200);
	frames(&c, 1280, 800, 300);
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), ==, 0);

	/* an empty message is not sent */
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline));
	lattice_lrg_composer_send(c.self);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)), ==, before);
	client_down(&c);
}

/* A room with unverified devices asks first and keeps the text. */
static void
test_unverified(void)
{
	Client c;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	frames(&c, 1280, 800, 2);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline));
	lrg_text_area_insert(c.self->entry, "is this you?");
	lattice_lrg_composer_send(c.self);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "is this you?");
	/* waved away: still not sent, still there */
	press(&c, "ESC");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "is this you?");
	client_down(&c);
}

static void
test_drafts(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_insert(c.self->entry, "half a thought");
	lattice_lrg_open_room(c.self, ALICE);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), !=, "half a thought");
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "half a thought");
	client_down(&c);
}

static void
test_completion(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, DEV);
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->entry));
	lrg_text_area_insert(c.self->entry, "\xc3\xa4h @al");
	g_assert_nonnull(c.self->matches);
	press(&c, "TAB");
	g_assert_null(c.self->matches);
	g_test_message("%s", lrg_text_area_get_text(c.self->entry));
	g_assert_nonnull(strstr(lrg_text_area_get_text(c.self->entry), "lice"));
	g_assert_true(g_str_has_prefix(lrg_text_area_get_text(c.self->entry), "\xc3\xa4h "));
	client_down(&c);
}

/* Each profile: a command by name, a chord, and quitting half way. */
static void
test_minibuffer(void)
{
	static const gchar *profiles[] = { "doom", "emacs", "vim", "none" };
	guint i;

	if (no_font())
		return;
	for (i = 0; i < G_N_ELEMENTS(profiles); i++)
	{
		Client c;

		g_test_message("%s", profiles[i]);
		client_up(&c, profiles[i], "balanced");
		(void)lattice_commands_run(c.self->commands, "execute-command");
		frames(&c, 1280, 800, 2);
		g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), ==, LATTICE_MINIBUFFER_PROMPT);
		g_assert_cmpuint(lattice_minibuffer_get_n_matches(c.self->minibuffer), >, 20);
		press(&c, "n e x t - s c e n e");
		g_assert_cmpstr(lattice_minibuffer_get_input(c.self->minibuffer), ==, "next-scene");
		press(&c, "RET");
		g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), !=, LATTICE_MINIBUFFER_PROMPT);
		g_assert_cmpstr(lattice_scene_get_nick(c.self->scene), ==, "holographic");

		(void)lattice_commands_run(c.self->commands, "switch-scene");
		frames(&c, 640, 420, 2);
		g_assert_cmpuint(lattice_minibuffer_get_n_matches(c.self->minibuffer), ==, 4);
		press(&c, "C-g");
		g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), !=, LATTICE_MINIBUFFER_PROMPT);
		client_down(&c);
	}
}

/* Every key of every profile leads to a command there is. */
static void
test_bindings(void)
{
	static const gchar *profiles[] = { "doom", "emacs", "vim", "none" };
	guint missing = 0;
	guint i;
	guint k;

	if (no_font())
		return;
	for (i = 0; i < G_N_ELEMENTS(profiles); i++)
	{
		Client c;
		g_autoptr(GPtrArray) all = NULL;

		client_up(&c, profiles[i], "off");
		all = lattice_keymap_list_bindings(c.self->keymap);
		for (k = 0; k < all->len; k++)
		{
			g_autofree gchar *command = g_strdup(lattice_key_hint_get_description(g_ptr_array_index(all, k)));

			g_strdelimit(command, " ", '\0');
			if (*command != '\0' && !lattice_commands_has(c.self->commands, command))
			{
				missing++;
				g_printerr("ERROR %s: %s runs %s, which does not exist\n", profiles[i],
				           lattice_key_hint_get_key(g_ptr_array_index(all, k)), command);
			}
		}
		client_down(&c);
	}
	g_assert_cmpuint(missing, ==, 0);
}

static void
test_modes(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "doom", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	press(&c, "i");
	g_assert_true(lattice_lrg_keys_typing(c.self));
	/* typing: a letter belongs to the message */
	g_assert_false(lattice_lrg_keys_feed(c.self, "J"));
	press(&c, "ESC");
	g_assert_false(lattice_lrg_keys_typing(c.self));
	g_assert_true(lattice_lrg_keys_feed(c.self, "J"));
	g_assert_cmpstr(c.self->room_id, !=, PLAIN);
	client_down(&c);
}

static void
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

/*
 * Locked: nothing of the rooms is laid out, keys and clicks reach only the
 * lock page, pictures and particles are gone.
 */
static void
test_lock(void)
{
	Client c;
	LatticeAppLock *lock;
	g_autoptr(GError) error = NULL;
	gboolean set = FALSE;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "full");
	lock = lattice_app_get_app_lock(c.app);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(c.app));
	lattice_app_lock_set_secret_async(lock, "1234-secret", NULL, on_secret_set, &set);
	while (!set)
		g_main_context_iteration(NULL, TRUE);
	lattice_lrg_open_room(c.self, ALICE);
	frames(&c, 1280, 800, 3);
	g_assert_true(drew(&c, "Alice Chen"));
	g_assert_true(lattice_app_lock_lock(lock, &error));
	g_assert_no_error(error);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_LOCK);
	g_hash_table_remove_all(c.self->labels);
	frames(&c, 1280, 800, 5);
	g_assert_false(drew(&c, "Alice"));
	g_assert_false(drew(&c, "Lattice Dev"));
	g_assert_true(drew(&c, "locked"));
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->chat)));
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->side)));
	g_assert_cmpuint(g_hash_table_size(c.self->textures), ==, 0);
	g_assert_null(lattice_lrg_media_get(c.self, "mxc://lattice.demo/alice", 96));

	/* nothing gets past the page */
	g_assert_false(lattice_lrg_keys_feed(c.self, "C-k"));
	g_assert_false(lattice_lrg_keys_feed(c.self, "ESC"));
	lattice_lrg_close_page(c.self);
	lattice_lrg_show_text(c.self, "title", "text");
	lattice_lrg_ask(c.self, "title", "text", "yes", NULL, NULL);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_LOCK);
	lrg_text_area_insert(c.self->entry, "typed while locked");
	lattice_lrg_composer_send(c.self);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), !=, "");

	/* and no burst tells that something arrived */
	lattice_lrg_burst(c.self, LRG_BURST_MENTION, 10.0f, 10.0f);
	for (i = LRG_BURST_SEND; i < LRG_N_BURSTS; i++)
		g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[i]), ==, 0);

	/* the right PIN, typed into the page, brings everything back */
	{
		LrgWidget *field = lrg_canvas_get_focused_widget(c.self->canvas);
		guint spins = 0;

		g_assert_true(LRG_IS_TEXT_INPUT(field));
		lrg_text_input_set_text(LRG_TEXT_INPUT(field), "1234-secret");
		g_signal_emit_by_name(field, "submitted");
		g_main_context_iteration(NULL, FALSE);
		g_assert_cmpstr(lrg_text_input_get_text(LRG_TEXT_INPUT(field)), ==, "");
		while (lattice_app_lock_get_locked(lock) && spins++ < 2000)
		{
			g_main_context_iteration(NULL, FALSE);
			g_usleep(5000);
		}
		g_assert_false(lattice_app_lock_get_locked(lock));
		frames(&c, 1280, 800, 2);
		g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
		g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->chat)));
	}
	client_down(&c);
}

/* Enter given to the entry that has the focus, as the window gives it. */
static void
press_enter(
	Client *c
){
	LrgCanvasInput input;

	lrg_canvas_input_init(&input);
	input.keys[0] = GRL_KEY_ENTER;
	input.n_keys = 1;
	lrg_canvas_process_input(c->self->canvas, &input);
}

/* Enter on the sign-in page takes the entry away it was pressed in. */
static void
test_sign_in_page(void)
{
	Client c;
	guint spins = 0;

	if (no_font())
		return;
	memset(&c, 0, sizeof(c));
	c.config = lattice_config_new();
	c.app = lattice_app_new(c.config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(c.app));
	c.self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c.self, c.app);
	while (c.self->page != LRG_PAGE_LOGIN && spins++ < 2000)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_LOGIN);
	frames(&c, 1280, 800, 2);
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(c.self), ==, 1);

	/* nothing listens there: refused, and the page asks again */
	lrg_text_input_set_text(LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas)), "https://127.0.0.1:1");
	press_enter(&c);
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(c.self), ==, 1);
	g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(c.self), ==, 0);
	for (spins = 0; lattice_lrg_dialog_n_fields(c.self) == 0 && spins < 4000; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(5000);
	}
	g_assert_cmpuint(lattice_lrg_dialog_n_fields(c.self), ==, 1);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_LOGIN);
	client_down(&c);
}

/* An answer to a question about one conversation does nothing in another. */
static void
test_unverified_other_room(void)
{
	Client c;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->entry, "for the hikers only");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	lrg_text_area_set_text(c.self->entry, "is this you?");
	lattice_lrg_composer_send(c.self);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	/* a room joined earlier arrives and opens under the question */
	lattice_lrg_open_room(c.self, PLAIN);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline));
	press(&c, "y");
	frames(&c, 1280, 800, 3);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "for the hikers only");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "is this you?");
	client_down(&c);
}

/* A message by somebody else arrives in a room, unread. */
static void
arrive(
	Client      *c,
	const gchar *room,
	const gchar *id
){
	LatticeRoomData *data = lattice_room_data_new(room, "Weekend plans");
	LatticeEventData *event = lattice_event_data_new(id, "@dana:lattice.demo", g_get_real_time() / 1000,
	                                                 LATTICE_TIMELINE_ITEM_KIND_TEXT);

	lattice_room_data_set_counts(data, 1, 0);
	lattice_room_list_model_update_room(c->self->rooms, data);
	lattice_event_data_set_body(event, "one more thing", NULL);
	lattice_timeline_model_append_event(lattice_app_get_timeline(c->app, room), event);
	lattice_event_data_free(event);
	lattice_room_data_free(data);
	frames(c, 1280, 800, 3);
}

static guint
unread(
	Client      *c,
	const gchar *room
){
	return lattice_room_list_item_get_unread_count(lattice_room_list_model_lookup(c->self->rooms, room));
}

/* What arrives at the end of a room somebody looks at is read at once; not
 * without the focus, under a page, or scrolled away from. */
static void
test_seen(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 3);
	g_assert_true(lrg_flow_list_get_at_end(c.self->timeline_list));

	c.self->focused = FALSE;
	arrive(&c, PLAIN, "$seen-1");
	g_assert_cmpuint(unread(&c, PLAIN), ==, 1);
	c.self->focused = TRUE;
	lattice_lrg_timeline_seen(c.self);
	g_assert_cmpuint(unread(&c, PLAIN), ==, 0);

	arrive(&c, PLAIN, "$seen-2");
	g_assert_cmpuint(unread(&c, PLAIN), ==, 0);

	lattice_lrg_show_text(c.self, "title", "text");
	arrive(&c, PLAIN, "$seen-3");
	g_assert_cmpuint(unread(&c, PLAIN), ==, 1);
	press(&c, "ESC");
	g_assert_cmpuint(unread(&c, PLAIN), ==, 0);
	client_down(&c);
}

/* A reply in a thread leaves the room's draft alone. */
static void
test_thread_keeps_draft(void)
{
	Client c;
	guint i;
	g_autofree gchar *root = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, DEV);
	for (i = 0; root == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(c.self->timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(c.self->timeline), i);

		if (lattice_timeline_item_get_thread(item) != NULL)
			root = g_strdup(lattice_timeline_item_get_event_id(item));
	}
	g_assert_nonnull(root);
	lrg_text_area_set_text(c.self->entry, "still thinking");
	lattice_lrg_open_thread(c.self, DEV, root);
	g_assert_nonnull(c.self->thread_root);
	lrg_text_area_set_text(c.self->entry, "in the thread");
	lattice_lrg_composer_send(c.self);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "");
	lattice_lrg_open_room(c.self, DEV);
	g_assert_null(c.self->thread_root);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "still thinking");
	client_down(&c);
}

/* An edit that is given up takes the old text along. */
static void
test_edit_cancelled(void)
{
	Client c;
	guint spins;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->entry, "see you at eight");
	lattice_lrg_composer_send(c.self);
	frames(&c, 1280, 800, 2);
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->entry));
	/* once the server has it */
	for (spins = 0; lattice_chat_controller_get_editing(c.self->controller) == NULL && spins < 600; spins++)
	{
		g_usleep(5000);
		press(&c, "Up");
	}
	g_assert_nonnull(lattice_chat_controller_get_editing(c.self->controller));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "see you at eight");
	press(&c, "ESC");
	g_assert_null(lattice_chat_controller_get_editing(c.self->controller));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "");
	client_down(&c);
}

/* media.auto_download_max_mb: 0 fetches nothing until it is asked for. */
static void
test_pictures_on_request(void)
{
	Client c;
	GHashTableIter iter;
	gpointer key;
	guint pictures = 0;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	g_assert_true(lattice_config_set_int(c.config, "media.auto_download_max_mb", 0, NULL));
	lattice_lrg_open_room(c.self, ALICE);
	frames(&c, 1280, 2400, 6);
	g_assert_true(drew(&c, "Load"));
	g_hash_table_iter_init(&iter, c.self->textures);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		pictures += g_str_has_suffix(key, " 900") ? 1 : 0;
	g_assert_cmpuint(pictures, ==, 0);

	g_assert_true(lattice_config_set_int(c.config, "media.auto_download_max_mb", 20, NULL));
	frames(&c, 1280, 2400, 3);
	g_hash_table_iter_init(&iter, c.self->textures);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		pictures += g_str_has_suffix(key, " 900") ? 1 : 0;
	g_assert_cmpuint(pictures, >, 0);
	client_down(&c);
}

/* Waits until @page is shown with @fields entries. */
static void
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

static void
fill(
	Client      *c,
	const gchar *text
){
	LrgWidget *field = lrg_canvas_get_focused_widget(c->self->canvas);

	g_assert_true(LRG_IS_TEXT_INPUT(field));
	lrg_text_input_set_text(LRG_TEXT_INPUT(field), text);
	press_enter(c);
}

/*
 * Signing in with security.secret_backend: passphrase asks for the store's
 * passphrase before it asks the server, and comes back to the page.
 */
static void
test_sign_in_passphrase(void)
{
	Client c;

	if (no_font())
		return;
	memset(&c, 0, sizeof(c));
	c.config = lattice_config_new();
	g_assert_true(lattice_config_set_string(c.config, "security.secret_backend", "passphrase", NULL));
	c.app = lattice_app_new(c.config);
	c.self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c.self, c.app);
	until_page(&c, LRG_PAGE_LOGIN, 1);
	frames(&c, 1280, 800, 2);
	fill(&c, "https://127.0.0.1:1");
	until_page(&c, LRG_PAGE_PASSPHRASE, 2);
	frames(&c, 1280, 800, 2);
	fill(&c, "correct horse battery");
	fill(&c, "correct horse battery");
	/* back, the server asked: nothing listens there */
	until_page(&c, LRG_PAGE_LOGIN, 1);
	frames(&c, 1280, 800, 2);
	g_assert_cmpstr(lrg_text_input_get_text(LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas))), ==,
	                "https://127.0.0.1:1");
	client_down(&c);
}

/* The lock closed over the sign-in page: it is there again afterwards. */
static void
test_sign_in_after_lock(void)
{
	Client c;
	LatticeAppLock *lock;
	gboolean set = FALSE;

	if (no_font())
		return;
	memset(&c, 0, sizeof(c));
	c.config = lattice_config_new();
	c.app = lattice_app_new(c.config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(c.app));
	lock = lattice_app_get_app_lock(c.app);
	lattice_app_lock_set_secret_async(lock, "1234-secret", NULL, on_secret_set, &set);
	while (!set)
		g_main_context_iteration(NULL, TRUE);
	c.self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c.self, c.app);
	until_page(&c, LRG_PAGE_LOGIN, 1);
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(&c, LRG_PAGE_LOCK, 1);
	frames(&c, 1280, 800, 2);
	fill(&c, "1234-secret");
	until_page(&c, LRG_PAGE_LOGIN, 1);
	client_down(&c);
}

/* Reduced motion: once laid out, nothing moves and nothing flies. */
static void
test_still(void)
{
	Client c;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "full");
	g_assert_true(lattice_config_set_boolean(c.config, "ui.animations", FALSE, NULL));
	lattice_lrg_look_refresh(c.self);
	frames(&c, 1280, 800, 3);
	lattice_lrg_burst(c.self, LRG_BURST_SEND, 100.0f, 100.0f);
	for (i = 0; i < LRG_N_BURSTS; i++)
		g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[i]), ==, 0);
	g_assert_false(lattice_lrg_scene_step(c.self, 0.1f));
	client_down(&c);
}

/* A message is drawn as it was written, whatever it looks like. */
static void
test_hostile_text(void)
{
	static const gchar *texts[] = {
		"[color=red][wave]x[/wave][/color]", "<b>bold</b> & [z](javascript:alert(1))", "abc\xe2\x80\xae" "gnp.exe",
		"\x1b[31mred", "# not a heading"
	};
	Client c;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	g_assert_true(lattice_config_set_boolean(c.config, "composer.markdown", FALSE, NULL));
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_chat_controller_set_markdown(c.self->controller, FALSE);
	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_chat_controller_send_text(c.self->controller, texts[i], NULL, &error));
		g_assert_no_error(error);
		frames(&c, 1280, 800, 2);
	}
	/* names go through the same path */
	(void)lattice_lrg_label_width(c.self, texts[0], 14.0f, LRG_FACE_REGULAR);
	g_assert_true(drew(&c, "[color=red]"));

	/* only the web is opened from a message */
	lattice_lrg_open_uri(c.self, "file:///etc/passwd");
	g_assert_nonnull(strstr(c.self->status, "not opened"));
	lattice_lrg_open_uri(c.self, "javascript:alert(1)");
	g_assert_nonnull(strstr(c.self->status, "not opened"));
	lattice_lrg_open_uri(c.self, NULL);
	client_down(&c);
}

/* Every scene with every theme lays out; changing looks loses nothing. */
static void
test_looks(void)
{
	static const gchar *scenes[] = { "deep-space", "holographic", "aurora", "underwater", "no-such-scene" };
	Client c;
	g_autoptr(GListModel) themes = NULL;
	guint i;
	guint k;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	themes = lattice_app_list_themes(c.app);
	lattice_lrg_open_room(c.self, PLAIN);
	/* an earlier case may have left a draft here */
	lrg_text_area_set_text(c.self->entry, "kept");
	for (i = 0; i < G_N_ELEMENTS(scenes); i++)
	{
		g_assert_true(lattice_config_set_string(c.config, "lrg.scene", scenes[i], NULL));
		for (k = 0; k < g_list_model_get_n_items(themes); k++)
		{
			g_autoptr(LatticeTheme) theme = g_list_model_get_item(themes, k);

			g_assert_true(lattice_app_set_theme(c.app, lattice_theme_get_nick(theme), NULL));
			lattice_lrg_look_refresh(c.self);
			frames(&c, 1280, 800, 1);
		}
	}
	g_assert_cmpstr(lattice_scene_get_nick(c.self->scene), ==, LATTICE_SCENE_DEFAULT);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->entry), ==, "kept");
	client_down(&c);
}

/* A scene of one's own is found, and seen again when it is saved. */
static void
test_own_scene(void)
{
	g_autofree gchar *dir = lattice_scene_get_user_dir();
	g_autofree gchar *path = g_build_filename(dir, "mine.yaml", NULL);
	g_autoptr(GError) error = NULL;
	Client c;
	guint spins;

	if (no_font())
		return;
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, "extends: aurora\npanel:\n  radius: 3\n", -1, &error));
	g_assert_no_error(error);
	client_up(&c, "none", "balanced");
	g_assert_true(lattice_config_set_string(c.config, "lrg.scene", "mine", NULL));
	lattice_lrg_look_load_scenes(c.self);
	for (spins = 0; c.self->look_radius != 3.0f && spins < 2000; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpfloat(c.self->look_radius, ==, 3.0f);

	g_assert_true(g_file_set_contents(path, "extends: aurora\npanel:\n  radius: 7\n", -1, &error));
	g_assert_no_error(error);
	for (spins = 0; c.self->look_radius != 7.0f && spins < 4000; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpfloat(c.self->look_radius, ==, 7.0f);
	client_down(&c);
	g_unlink(path);
}

/* Secret fields are masked and empty as soon as they are used. */
static void
test_pin_page(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	/* opened and closed with nothing typed */
	lattice_lrg_open_page(c.self, LRG_PAGE_PIN);
	press(&c, "ESC");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	lattice_lrg_open_page(c.self, LRG_PAGE_PIN);
	frames(&c, 1280, 800, 2);
	g_assert_true(LRG_IS_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas)));
	g_assert_true(lrg_text_input_get_password_mode(LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas))));
	lrg_text_input_set_text(LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas)), "1234-secret");
	frames(&c, 1280, 800, 2);
	g_assert_false(drew(&c, "1234-secret"));
	press(&c, "ESC");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	client_down(&c);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/lrgui/start", test_start);
	g_test_add_func("/lrgui/rooms-and-sizes", test_rooms_and_sizes);
	g_test_add_func("/lrgui/send", test_send);
	g_test_add_func("/lrgui/unverified", test_unverified);
	g_test_add_func("/lrgui/drafts", test_drafts);
	g_test_add_func("/lrgui/completion", test_completion);
	g_test_add_func("/lrgui/minibuffer", test_minibuffer);
	g_test_add_func("/lrgui/modes", test_modes);
	g_test_add_func("/lrgui/bindings", test_bindings);
	g_test_add_func("/lrgui/lock", test_lock);
	g_test_add_func("/lrgui/sign-in-page", test_sign_in_page);
	g_test_add_func("/lrgui/sign-in-passphrase", test_sign_in_passphrase);
	g_test_add_func("/lrgui/sign-in-after-lock", test_sign_in_after_lock);
	g_test_add_func("/lrgui/unverified-other-room", test_unverified_other_room);
	g_test_add_func("/lrgui/seen", test_seen);
	g_test_add_func("/lrgui/thread-keeps-draft", test_thread_keeps_draft);
	g_test_add_func("/lrgui/edit-cancelled", test_edit_cancelled);
	g_test_add_func("/lrgui/pictures-on-request", test_pictures_on_request);
	g_test_add_func("/lrgui/still", test_still);
	g_test_add_func("/lrgui/hostile-text", test_hostile_text);
	g_test_add_func("/lrgui/looks", test_looks);
	g_test_add_func("/lrgui/own-scene", test_own_scene);
	g_test_add_func("/lrgui/pin-page", test_pin_page);
	return g_test_run();
}
