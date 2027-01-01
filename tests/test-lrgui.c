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

#include <gdk-pixbuf/gdk-pixbuf.h>
#include "lattice-test-lrg.h"

#include <glib/gstdio.h>
#include <string.h>

#define DEV   "!lattice-dev:lattice.demo"
#define ALICE "!dm-alice:lattice.demo"
#define PLAIN "!weekend:lattice.demo"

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

/* ── tests ────────────────────────────────────────────────────────────── */

static void
test_start(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	g_assert_cmpstr(c.self->pane->room_id, !=, NULL);
	g_assert_true(drew(&c, "Lattice Dev"));
	g_assert_cmpuint(lrg_flow_list_get_n_rows(c.self->pane->timeline_list), >, 3);
	g_assert_true(lrg_flow_list_get_at_end(c.self->pane->timeline_list));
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
			if (!lrg_flow_list_get_visible_range(c.self->pane->timeline_list, &first, &last))
				continue;
			/* no row is wider than the conversation */
			for (r = first; r <= last; r++)
			{
				LrgWidget *w = lrg_flow_list_get_row(c.self->pane->timeline_list, r);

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
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lrg_text_area_insert(c.self->pane->entry, "hello from the test");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), >, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
	/* and it is celebrated, within bounds */
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), >, 0);
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), <=, 200);
	frames(&c, 1280, 800, 300);
	g_assert_cmpuint(lrg_particle_system_get_active_count(c.self->particles[LRG_BURST_SEND]), ==, 0);

	/* an empty message is not sent */
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);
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
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lrg_text_area_insert(c.self->pane->entry, "is this you?");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "is this you?");
	/* waved away: still not sent, still there */
	press(&c, "ESC");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "is this you?");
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
	lrg_text_area_insert(c.self->pane->entry, "half a thought");
	lattice_lrg_open_room(c.self, ALICE);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), !=, "half a thought");
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "half a thought");
	client_down(&c);
}

/* A text too long for the drafts: said, and back with its room. */
static void
test_long_text_kept(void)
{
	Client c;
	g_autofree gchar *lengthy = g_strnfill(4096, 'x');

	if (no_font())
		return;
	client_up(&c, "none", "off");
	g_object_set(lattice_app_get_drafts(c.self->app), "max-bytes", 1024u, NULL);
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->pane->entry, lengthy);
	lattice_lrg_open_room(c.self, ALICE);
	g_assert_nonnull(c.self->status);
	g_assert_nonnull(strstr(c.self->status, "stays in its room"));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), !=, lengthy);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, lengthy);
	/* short again: an ordinary draft, and the long one is forgotten */
	lrg_text_area_set_text(c.self->pane->entry, "short");
	lattice_lrg_open_room(c.self, ALICE);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "short");
	client_down(&c);
}

/* A window in the tray shows no room, whatever had the keyboard: else the
 * notification of a call that goes on is not sent. */
static void
test_hidden_shows_nothing(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_lrg_set_focused(c.self, TRUE);
	g_assert_true(lattice_lrg_shows_room(c.self->pane, PLAIN));
	c.self->hidden = TRUE;
	g_assert_false(lattice_lrg_shows_room(c.self->pane, PLAIN));
	c.self->hidden = FALSE;
	client_down(&c);
}

/* More custom emoji than the pictures' limit: each is asked for once, and
 * reading them again in the same order asks for nothing. */
static void
test_many_emotes(void)
{
	Client c;
	guint before;
	guint pass;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	before = g_hash_table_size(c.self->textures);
	for (pass = 0; pass < 2; pass++)
	{
		for (i = 0; i < 600; i++)
		{
			g_autofree gchar *mxc = g_strdup_printf("mxc://many.test/%u", i);

			(void)lattice_lrg_media_get(c.self, mxc, LATTICE_LRG_EMOTE_PIXELS);
		}
		g_assert_cmpuint(g_hash_table_size(c.self->textures), ==, before + 600);
		lattice_lrg_media_trim(c.self);
		frames(&c, 1280, 800, 5);
	}
	g_assert_cmpuint(g_hash_table_size(c.self->textures), >=, before + 600);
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
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->pane->entry));
	lrg_text_area_insert(c.self->pane->entry, "\xc3\xa4h @al");
	g_assert_nonnull(c.self->pane->matches);
	press(&c, "TAB");
	g_assert_null(c.self->pane->matches);
	g_test_message("%s", lrg_text_area_get_text(c.self->pane->entry));
	g_assert_nonnull(strstr(lrg_text_area_get_text(c.self->pane->entry), "lice"));
	g_assert_true(g_str_has_prefix(lrg_text_area_get_text(c.self->pane->entry), "\xc3\xa4h "));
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
	g_assert_cmpstr(c.self->pane->room_id, !=, PLAIN);
	client_down(&c);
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
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->tiles)));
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
	lrg_text_area_insert(c.self->pane->entry, "typed while locked");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), !=, "");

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
		g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->tiles)));
	}
	client_down(&c);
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
	lrg_text_area_set_text(c.self->pane->entry, "for the hikers only");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	lrg_text_area_set_text(c.self->pane->entry, "is this you?");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	/* a room joined earlier arrives and opens under the question */
	lattice_lrg_open_room(c.self, PLAIN);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	press(&c, "y");
	frames(&c, 1280, 800, 3);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "for the hikers only");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "is this you?");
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
	g_assert_true(lrg_flow_list_get_at_end(c.self->pane->timeline_list));

	c.self->focused = FALSE;
	arrive(&c, PLAIN, "$seen-1");
	g_assert_cmpuint(unread(&c, PLAIN), ==, 1);
	c.self->focused = TRUE;
	lattice_lrg_timeline_seen(c.self->pane);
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
	for (i = 0; root == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(c.self->pane->timeline), i);

		if (lattice_timeline_item_get_thread(item) != NULL)
			root = g_strdup(lattice_timeline_item_get_event_id(item));
	}
	g_assert_nonnull(root);
	lrg_text_area_set_text(c.self->pane->entry, "still thinking");
	lattice_lrg_open_thread(c.self, DEV, root);
	g_assert_nonnull(c.self->pane->thread_root);
	lrg_text_area_set_text(c.self->pane->entry, "in the thread");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
	lattice_lrg_open_room(c.self, DEV);
	g_assert_null(c.self->pane->thread_root);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "still thinking");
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
	lrg_text_area_set_text(c.self->pane->entry, "see you at eight");
	lattice_lrg_composer_send(c.self->pane);
	frames(&c, 1280, 800, 2);
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->pane->entry));
	/* once the server has it */
	for (spins = 0; lattice_chat_controller_get_editing(c.self->pane->controller) == NULL && spins < 600; spins++)
	{
		g_usleep(5000);
		press(&c, "Up");
	}
	g_assert_nonnull(lattice_chat_controller_get_editing(c.self->pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "see you at eight");
	press(&c, "ESC");
	g_assert_null(lattice_chat_controller_get_editing(c.self->pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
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

static LatticeTimelineItem *
first_of(
	Client                  *c,
	LatticeTimelineItemKind  kind
){
	GListModel *list = G_LIST_MODEL(c->self->pane->timeline);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i);

		if (lattice_timeline_item_get_kind(item) == kind)
			return item;
	}
	return NULL;
}

/* Closes the app lock over the client. */
static void
lock_it(
	Client *c
){
	LatticeAppLock *lock = lattice_app_get_app_lock(c->app);
	gboolean set = FALSE;

	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(c->app));
	lattice_app_lock_set_secret_async(lock, "1234-secret", NULL, on_secret_set, &set);
	while (!set)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(lattice_app_lock_lock(lock, NULL));
	until_page(c, LRG_PAGE_LOCK, 1);
	frames(c, 1280, 800, 2);
}

/* The pointer goes to @x, @y and @button is pressed and let go there. */
static void
click(
	Client         *c,
	gfloat          x,
	gfloat          y,
	GrlMouseButton  button
){
	LrgCanvasInput input;
	guint mask = LRG_CANVAS_BUTTON_MASK(button);
	guint i;

	for (i = 0; i < 3; i++)
	{
		lrg_canvas_input_init(&input);
		input.pointer_x = x;
		input.pointer_y = y;
		input.buttons_pressed = i == 1 ? mask : 0;
		input.buttons_down = i == 1 ? mask : 0;
		input.buttons_released = i == 2 ? mask : 0;
		lrg_canvas_process_input(c->self->canvas, &input);
		frames(c, 1280, 800, 1);
	}
	frames(c, 1280, 800, 2);
}

/* The row that shows @event_id, scrolled to. */
static LatticeLrgView *
row_of(
	Client      *c,
	const gchar *event_id
){
	gint at = lattice_timeline_cursor_find(G_LIST_MODEL(c->self->pane->timeline), event_id);

	g_assert_cmpint(at, >=, 0);
	lrg_flow_list_scroll_to(c->self->pane->timeline_list, (guint)at, 0.5f, FALSE);
	frames(c, 1280, 800, 3);
	return LATTICE_LRG_VIEW(lrg_flow_list_get_row(c->self->pane->timeline_list, (guint)at));
}

/* The place on @view with @data, as last drawn. */
static const LatticeLrgHit *
hit_with(
	LatticeLrgView *view,
	const gchar    *data
){
	guint i;

	for (i = 0; i < view->hits->len; i++)
		if (g_strcmp0(g_array_index(view->hits, LatticeLrgHit, i).data, data) == 0)
			return &g_array_index(view->hits, LatticeLrgHit, i);
	g_error("nothing on the view carries %s", data);
}

/* j, k, counts, g g and G: the message, kept across changes of the list. */
static void
test_cursor(void)
{
	Client c;
	GListModel *list;
	g_autofree gchar *last = NULL;
	g_autofree gchar *before = NULL;

	if (no_font())
		return;
	client_up(&c, "vim", "off");
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 1280, 800, 3);
	press(&c, "ESC ESC");
	list = G_LIST_MODEL(c.self->pane->timeline);
	g_assert_null(c.self->pane->cursor_id);

	/* nothing selected: actions that need a message say so */
	press(&c, "p");
	g_assert_nonnull(strstr(lattice_minibuffer_get_message(c.self->minibuffer), "Select a message first"));

	press(&c, "G");
	last = g_strdup(c.self->pane->cursor_id);
	g_assert_cmpint(lattice_timeline_cursor_find(list, last), ==, lattice_timeline_cursor_end(list, TRUE));
	g_assert_true(lrg_flow_list_get_at_end(c.self->pane->timeline_list));
	press(&c, "k");
	before = g_strdup(c.self->pane->cursor_id);
	g_assert_cmpstr(before, !=, last);
	press(&c, "j j j");
	g_assert_cmpstr(c.self->pane->cursor_id, ==, last);
	press(&c, "3 k");
	g_assert_cmpint(lattice_timeline_cursor_find(list, c.self->pane->cursor_id), <,
	                lattice_timeline_cursor_find(list, before));
	press(&c, "g g");
	g_assert_cmpint(lattice_timeline_cursor_find(list, c.self->pane->cursor_id), ==, lattice_timeline_cursor_end(list, FALSE));

	/* the selected message is brought on screen */
	{
		LrgWidget *row = lrg_flow_list_get_row(c.self->pane->timeline_list,
		                                       (guint)lattice_timeline_cursor_find(list, c.self->pane->cursor_id));

		frames(&c, 1280, 800, 3);
		g_assert_nonnull(row);
		g_assert_cmpfloat(lrg_widget_get_world_y(row) + 1.0f, >=, lrg_widget_get_world_y(LRG_WIDGET(c.self->pane->timeline_list)));
	}
	press(&c, "ESC");
	press(&c, "G");
	press(&c, "ESC");
	(void)lattice_commands_run(c.self->commands, "select-none");
	g_assert_null(c.self->pane->cursor_id);

	/* another room starts without one */
	press(&c, "G");
	g_assert_nonnull(c.self->pane->cursor_id);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_null(c.self->pane->cursor_id);
	client_down(&c);
}

/* One key on the selected message does what the library offers, no more. */
static void
test_message_keys(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "vim", "off");
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 1280, 800, 3);
	press(&c, "ESC ESC");

	/* somebody else's message: a reply, no edit */
	g_free(c.self->pane->cursor_id);
	c.self->pane->cursor_id = g_strdup("$dev-02");
	press(&c, "e");
	g_assert_cmpstr(lattice_minibuffer_get_message(c.self->minibuffer), ==, "Only your own messages can be edited");
	g_assert_null(lattice_chat_controller_get_editing(c.self->pane->controller));
	press(&c, "r");
	g_assert_cmpstr(lattice_chat_controller_get_reply_to(c.self->pane->controller), ==, "$dev-02");
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(c.self->pane->entry));
	(void)lattice_commands_run(c.self->commands, "clear-message");
	press(&c, "ESC");

	/* its source is a page of plain text */
	press(&c, "v");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_TEXT);
	press(&c, "ESC");

	/* a reaction, chosen in the picker */
	{
		LatticeTimelineItem *item = lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-02", NULL);
		guint n = g_list_model_get_n_items(lattice_timeline_item_get_reactions(item));

		press(&c, "+");
		g_assert_true(lattice_lrg_picker_is_open(c.self));
		press(&c, "RET");
		item = lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-02", NULL);
		g_assert_cmpuint(g_list_model_get_n_items(lattice_timeline_item_get_reactions(item)), ==, n + 1);
	}
	client_down(&c);
}

/* Removing asks for a reason, then whether to; no keeps the message. */
static void
test_remove(void)
{
	Client c;
	guint i;
	gint at;
	g_autoptr(LatticeTimelineItem) item = NULL;
	g_autofree gchar *id = NULL;

	if (no_font())
		return;
	client_up(&c, "vim", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	lrg_text_area_set_text(c.self->pane->entry, "said too much");
	lattice_lrg_composer_send(c.self->pane);
	for (i = 0; i < 2000; i++)
	{
		g_clear_object(&item);
		at = lattice_timeline_cursor_end(G_LIST_MODEL(c.self->pane->timeline), TRUE);
		item = g_list_model_get_item(G_LIST_MODEL(c.self->pane->timeline), (guint)at);
		if (g_strcmp0(lattice_timeline_item_get_body(item), "said too much") == 0 &&
		    lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT)
			break;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	id = g_strdup(lattice_timeline_item_get_event_id(item));
	g_assert_nonnull(id);
	press(&c, "ESC ESC G");
	g_assert_cmpstr(c.self->pane->cursor_id, ==, id);
	press(&c, "d d RET n");
	if (lattice_minibuffer_get_state(c.self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		press(&c, "RET");
	g_assert_cmpint(lattice_timeline_item_get_kind(lattice_timeline_model_lookup(c.self->pane->timeline, id, NULL)), ==,
	                LATTICE_TIMELINE_ITEM_KIND_TEXT);
	press(&c, "d d RET y");
	if (lattice_minibuffer_get_state(c.self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		press(&c, "RET");
	for (i = 0; i < 1000; i++)
	{
		LatticeTimelineItem *now = lattice_timeline_model_lookup(c.self->pane->timeline, id, NULL);

		if (now == NULL || lattice_timeline_item_get_kind(now) == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			break;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpuint(i, <, 1000);
	client_down(&c);
}

/* A right click: the actions the library lists; keys and clicks choose. */
static void
test_message_menu(void)
{
	Client c;
	LatticeLrgView *row;
	const LatticeLrgHit *hit;
	g_autoptr(GPtrArray) actions = NULL;
	gfloat x;
	gfloat y;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, DEV);
	row = row_of(&c, "$dev-02");
	x = lrg_widget_get_world_x(LRG_WIDGET(row)) + 120.0f;
	y = lrg_widget_get_world_y(LRG_WIDGET(row)) + lrg_widget_get_height(LRG_WIDGET(row)) * 0.5f;

	/* the pointer on a message brings its toolbar */
	click(&c, x, y, GRL_MOUSE_BUTTON_RIGHT);
	g_assert_true(lattice_lrg_menu_is_open(c.self));
	actions = lattice_commands_message_actions(c.self->commands, DEV,
	                                           lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-02", NULL));
	g_assert_cmpuint(c.self->menu_view->hits->len, ==, actions->len);

	/* the menu has all the keys, and beside it a click only closes it */
	press(&c, "j k ESC");
	g_assert_false(lattice_lrg_menu_is_open(c.self));
	click(&c, x, y, GRL_MOUSE_BUTTON_RIGHT);
	click(&c, 1270.0f, 790.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_false(lattice_lrg_menu_is_open(c.self));

	/* the toolbar: reply */
	row = row_of(&c, "$dev-02");
	click(&c, x, lrg_widget_get_world_y(LRG_WIDGET(row)) + lrg_widget_get_height(LRG_WIDGET(row)) * 0.5f,
	      GRL_MOUSE_BUTTON_MIDDLE);
	hit = hit_with(row, "reply");
	click(&c, hit->x + 4.0f, hit->y + 4.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_cmpstr(lattice_chat_controller_get_reply_to(c.self->pane->controller), ==, "$dev-02");
	(void)lattice_commands_run(c.self->commands, "clear-message");

	/* a message removed while its menu is open: nothing is done to another */
	lattice_lrg_open_menu(c.self, lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-02", NULL), x, y);
	frames(&c, 1280, 800, 2);
	g_assert_true(lattice_timeline_model_remove_event(c.self->pane->timeline, "$dev-02"));
	press(&c, "RET");
	g_assert_cmpstr(lattice_minibuffer_get_message(c.self->minibuffer), ==, "That message is gone");

	/* another room, or the lock, takes the menu away */
	lattice_lrg_open_menu(c.self, lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-03", NULL), x, y);
	g_assert_true(lattice_lrg_menu_is_open(c.self));
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_false(lattice_lrg_menu_is_open(c.self));

	/* every size of window shows the entry the keys are on */
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 640, 300, 3);
	lattice_lrg_open_menu(c.self, lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-03", NULL), 600.0f, 280.0f);
	frames(&c, 640, 300, 2);
	(void)lattice_lrg_keys_feed(c.self, "k");
	frames(&c, 640, 300, 2);
	{
		guint i;
		gint lowest = 0;

		for (i = 0; i < c.self->menu_view->hits->len; i++)
		{
			const LatticeLrgHit *h = &g_array_index(c.self->menu_view->hits, LatticeLrgHit, i);

			g_assert_cmpfloat(h->y, >=, 0.0f);
			g_assert_cmpfloat(h->y + h->height, <=, 300.0f);
			g_assert_cmpfloat(h->x + h->width, <=, 640.0f);
			lowest = MAX(lowest, h->id);
		}
		actions = (g_ptr_array_unref(actions),
		           lattice_commands_message_actions(c.self->commands, DEV,
		                                            lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-03", NULL)));
		g_assert_cmpint(lowest, ==, (gint)actions->len - 1);
	}
	lock_it(&c);
	g_assert_false(lattice_lrg_menu_is_open(c.self));
	lattice_lrg_open_menu(c.self, lattice_timeline_model_lookup(c.self->pane->timeline, "$dev-03", NULL), 10.0f, 10.0f);
	g_assert_false(lattice_lrg_menu_is_open(c.self));
	client_down(&c);
}

/* A picture opens as large as the window, and goes with the room and lock. */
static void
test_viewer(void)
{
	Client c;
	LatticeTimelineItem *gif;
	LatticeLrgView *row;
	GHashTableIter iter;
	gpointer key;
	gboolean original = FALSE;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, ALICE);
	row = row_of(&c, "$a-4g");
	click(&c, lrg_widget_get_world_x(LRG_WIDGET(row)) + 140.0f,
	      lrg_widget_get_world_y(LRG_WIDGET(row)) + lrg_widget_get_height(LRG_WIDGET(row)) * 0.5f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_true(lattice_lrg_viewer_is_open(c.self));

	/* it asked for the original, and everything asked for is mxc:// */
	frames(&c, 1280, 800, 3);
	g_hash_table_iter_init(&iter, c.self->textures);
	while (g_hash_table_iter_next(&iter, &key, NULL))
	{
		g_assert_true(g_str_has_prefix(key, "mxc://") || g_str_has_prefix(key, "blurhash "));
		original |= g_str_has_prefix(key, "mxc://lattice.demo/lattice-drift original ");
	}
	g_assert_true(original);

	/* it has the keys: none reaches the composer */
	lrg_text_area_set_text(c.self->pane->entry, "");
	press(&c, "+ - 0 1 Up Down x");
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
	press(&c, "Left");
	g_assert_true(lattice_lrg_viewer_is_open(c.self));
	press(&c, "ESC");
	g_assert_false(lattice_lrg_viewer_is_open(c.self));

	/* saving asks for a place, with a safe name */
	gif = lattice_timeline_model_lookup(c.self->pane->timeline, "$a-4g", NULL);
	lattice_lrg_view_message(c.self, gif);
	press(&c, "s");
	g_assert_false(lattice_lrg_viewer_is_open(c.self));
	g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_true(g_str_has_suffix(lattice_minibuffer_get_input(c.self->minibuffer), "/lattice-drift.gif"));
	press(&c, "ESC");

	/* never anything but mxc:// */
	lattice_lrg_view_picture(c.self, NULL, "https://example.org/x.png", "image/png", "x");
	g_assert_false(lattice_lrg_viewer_is_open(c.self));

	lattice_lrg_view_message(c.self, gif);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_false(lattice_lrg_viewer_is_open(c.self));
	lattice_lrg_open_room(c.self, ALICE);
	lattice_lrg_view_message(c.self, lattice_timeline_model_lookup(c.self->pane->timeline, "$a-4g", NULL));
	g_assert_true(lattice_lrg_viewer_is_open(c.self));
	lock_it(&c);
	g_assert_false(lattice_lrg_viewer_is_open(c.self));
	g_assert_cmpuint(g_hash_table_size(c.self->textures), ==, 0);
	g_assert_cmpuint(g_hash_table_size(c.self->animations), ==, 0);
	client_down(&c);
}

/* A moving picture asks for frames only while its row is on screen. */
static void
test_gif_on_screen(void)
{
	Client c;
	guint spins = 0;

	if (no_font())
		return;
	if (!lattice_media_can_decode_animation())
	{
		g_test_skip("built without glycin");
		return;
	}
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, ALICE);
	(void)row_of(&c, "$a-4g");
	while (c.self->frame_due == 0 && spins++ < 5000)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	if (c.self->frame_due == 0)
	{
		g_test_skip("glycin cannot decode here");
		client_down(&c);
		return;
	}
	/* the pointer away: with "hover" and "click" it stands still */
	g_assert_true(lattice_config_set_string(c.config, "ui.gif_autoplay", "hover", NULL));
	c.self->frame_due = 0;
	frames(&c, 1280, 800, 2);
	g_assert_cmpint(c.self->frame_due, ==, 0);
	g_assert_true(lattice_config_set_string(c.config, "ui.gif_autoplay", "always", NULL));
	frames(&c, 1280, 800, 2);
	g_assert_cmpint(c.self->frame_due, >, 0);

	/* scrolled out of sight: not one frame more */
	c.self->frame_due = 0;
	lrg_flow_list_scroll_to(c.self->pane->timeline_list, 0, 0.0f, FALSE);
	c.self->frame_due = 0;
	frames(&c, 1280, 300, 1);
	c.self->frame_due = 0;
	frames(&c, 1280, 300, 3);
	g_assert_cmpint(c.self->frame_due, ==, 0);
	client_down(&c);
}

/* Emoji into the text, stickers into the room; typing filters. */
static void
test_picker(void)
{
	Client c;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 1280, 800, 2);
	lrg_text_area_set_text(c.self->pane->entry, "ship it ");
	lrg_text_area_set_cursor(c.self->pane->entry, 8);
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_EMOJI, NULL);
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(c.self->picker_entry));
	lrg_text_input_set_text(c.self->picker_entry, "rocket");
	frames(&c, 1280, 800, 2);
	press(&c, "RET");
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "ship it \xf0\x9f\x9a\x80");

	/* a sticker is sent at once, and what is written stays */
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_STICKER, NULL);
	frames(&c, 1280, 800, 3);
	press(&c, "Right RET");
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), >, before);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "ship it \xf0\x9f\x9a\x80");

	/* every size of window holds the sheet; Escape, a room and a click
	 * beside it close it */
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_EMOJI, NULL);
	{
		static const gint sizes[][2] = { { LRG_MIN_WIDTH, LRG_MIN_HEIGHT }, { 640, 300 }, { 3000, 2000 } };
		guint i;
		guint k;

		for (i = 0; i < G_N_ELEMENTS(sizes); i++)
		{
			frames(&c, sizes[i][0], sizes[i][1], 2);
			g_assert_cmpuint(c.self->picker_view->hits->len, >, 0);
			for (k = 0; k < c.self->picker_view->hits->len; k++)
			{
				const LatticeLrgHit *h = &g_array_index(c.self->picker_view->hits, LatticeLrgHit, k);

				g_assert_cmpfloat(h->x, >=, 0.0f);
				g_assert_cmpfloat(h->y, >=, 0.0f);
				g_assert_cmpfloat(h->x + h->width, <=, (gfloat)sizes[i][0]);
				g_assert_cmpfloat(h->y + h->height, <=, (gfloat)sizes[i][1]);
			}
		}
	}
	frames(&c, 1280, 800, 2);
	press(&c, "ESC");
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_EMOJI, NULL);
	frames(&c, 1280, 800, 2);
	click(&c, 20.0f, 20.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_EMOJI, NULL);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	client_down(&c);

	/* doom and vim start on the grid; / searches */
	client_up(&c, "vim", "off");
	lattice_lrg_open_room(c.self, DEV);
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_EMOJI, NULL);
	frames(&c, 1280, 800, 2);
	g_assert_null(lrg_canvas_get_focused_widget(c.self->canvas));
	press(&c, "j l /");
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(c.self->picker_entry));
	press(&c, "ESC q");
	g_assert_false(lattice_lrg_picker_is_open(c.self));
	client_down(&c);
}

/* Waits until @n files stand above the entry. */
static void
until_files(
	Client *c,
	guint   n
){
	guint spins = 0;

	while (lattice_lrg_attach_count(c->self->pane) != n && spins++ < 3000)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpuint(lattice_lrg_attach_count(c->self->pane), ==, n);
}

/* A private directory of this run with that prefix, or NULL. */
static gchar *
private_dir(
	const gchar *prefix
){
	const gchar *base = g_get_user_runtime_dir();
	g_autoptr(GDir) dir = g_dir_open(base, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_prefix(name, prefix))
			return g_build_filename(base, name, NULL);
	return NULL;
}

/*
 * A file that arrives while a page asks for a secret leaves the focus where
 * it is: what is typed next must not land in the message, nor be sent.
 */
static void
test_file_under_page(void)
{
	Client c;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-lrg-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "notes.txt", NULL);
	LrgWidget *field;
	guint before;

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(path, "hello", -1, NULL));
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lattice_lrg_open_page(c.self, LRG_PAGE_PIN);
	field = lrg_canvas_get_focused_widget(c.self->canvas);
	g_assert_true(LRG_IS_TEXT_INPUT(field));
	lattice_lrg_attach_path(c.self->pane, path);
	until_files(&c, 1);
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == field);
	/* and nothing is sent from under it */
	lrg_text_area_set_text(c.self->pane->entry, "1234");
	lattice_lrg_composer_send(c.self->pane);
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(lattice_lrg_attach_count(c.self->pane), ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);
	client_down(&c);
	(void)g_remove(path);
	(void)g_rmdir(dir);
}

/* "Send anyway" for a sticker sends the sticker; the draft stays. */
static void
test_sticker_unverified(void)
{
	Client c;
	GListModel *list;
	guint before;
	g_autoptr(LatticeTimelineItem) last = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, "!dm-bob:lattice.demo");
	lrg_text_area_set_text(c.self->pane->entry, "half a thought");
	list = G_LIST_MODEL(c.self->pane->timeline);
	before = g_list_model_get_n_items(list);
	lattice_lrg_open_picker(c.self, LATTICE_LRG_PICK_STICKER, NULL);
	frames(&c, 1280, 800, 2);
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, before);
	press(&c, "y");
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(g_list_model_get_n_items(list), >, before);
	last = g_list_model_get_item(list, (guint)lattice_timeline_cursor_end(list, TRUE));
	g_assert_cmpint(lattice_timeline_item_get_kind(last), ==, LATTICE_TIMELINE_ITEM_KIND_STICKER);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "half a thought");
	client_down(&c);
}

/* Another session joined while the question was open: "Send anyway" was not
 * for that one, and asks again. */
static void
test_unverified_joined(void)
{
	Client c;
	GListModel *list;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	list = G_LIST_MODEL(c.self->pane->timeline);
	before = g_list_model_get_n_items(list);
	lattice_chat_controller_set_unverified(c.self->pane->controller, "@bob|PHONE", "1 session is not verified");
	lrg_text_area_set_text(c.self->pane->entry, "for bob's phone");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	lattice_chat_controller_set_unverified(c.self->pane->controller, "@bob|OTHER", "1 session is not verified");
	press(&c, "y");
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, before);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	/* asked anew, about the one that is there */
	press(&c, "y");
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(g_list_model_get_n_items(list), >, before);
	client_down(&c);
}

/* Files wait with their conversation, are sent in order, one with its
 * caption, and a pasted picture is wiped at the end. */
static void
test_attachments(void)
{
	Client c;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-lrg-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "notes.txt", NULL);
	g_autofree gchar *other = g_build_filename(dir, "more.txt", NULL);
	g_autofree gchar *text = NULL;
	g_autofree gchar *pasted = NULL;
	g_autoptr(LatticeTimelineItem) last = NULL;
	GListModel *list;
	guint before;

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(path, "hello", -1, NULL));
	g_assert_true(g_file_set_contents(other, "again", -1, NULL));
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);

	/* a folder and a file that is not there are refused */
	lattice_lrg_attach_path(c.self->pane, dir);
	lattice_lrg_attach_path(c.self->pane, "/nonexistent/file");
	lattice_lrg_attach_path(c.self->pane, path);
	until_files(&c, 1);
	frames(&c, 1280, 800, 2);
	text = lattice_lrg_attach_describe(c.self->pane, 0);
	g_assert_true(g_str_has_prefix(text, "notes.txt"));

	/* they do not follow into another room, and are there on the way back */
	lattice_lrg_open_room(c.self, DEV);
	g_assert_cmpuint(lattice_lrg_attach_count(c.self->pane), ==, 0);
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpuint(lattice_lrg_attach_count(c.self->pane), ==, 1);

	/* one file: the text is its caption, and both leave */
	list = G_LIST_MODEL(c.self->pane->timeline);
	before = g_list_model_get_n_items(list);
	lrg_text_area_set_text(c.self->pane->entry, "as promised");
	lattice_lrg_composer_send(c.self->pane);
	until_files(&c, 0);
	frames(&c, 1280, 800, 2);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
	g_assert_cmpuint(g_list_model_get_n_items(list), >, before);
	last = g_list_model_get_item(list, g_list_model_get_n_items(list) - 1);
	g_assert_cmpstr(lattice_timeline_item_get_caption(last), ==, "as promised");

	/* a slash command is no caption: the file stays */
	lattice_lrg_attach_path(c.self->pane, path);
	until_files(&c, 1);
	lattice_lrg_attach_path(c.self->pane, other);
	until_files(&c, 2);
	lrg_text_area_set_text(c.self->pane->entry, "/help");
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpuint(lattice_lrg_attach_count(c.self->pane), ==, 2);
	if (c.self->page != LRG_PAGE_NONE)
		lattice_lrg_close_page(c.self);
	lattice_lrg_attach_remove(c.self->pane, 0);
	g_assert_cmpuint(lattice_lrg_attach_count(c.self->pane), ==, 1);
	lattice_lrg_attach_remove(c.self->pane, 7);
	lattice_lrg_attach_remove(c.self->pane, 0);

	/* a pasted picture: a private file, wiped when the frontend closes */
	{
		g_autoptr(GBytes) png = g_bytes_new_static("\x89PNG\r\n\x1a\n not really", 19);

		lattice_lrg_attach_bytes(c.self, png, "text/html");
		lattice_lrg_attach_bytes(c.self, png, "image/png");
		until_files(&c, 1);
		pasted = private_dir("lattice-paste-");
		g_assert_nonnull(pasted);
	}
	client_down(&c);
	g_assert_false(g_file_test(pasted, G_FILE_TEST_EXISTS));
	(void)g_remove(path);
	(void)g_remove(other);
	(void)g_rmdir(dir);
}

#ifdef LATTICE_HAVE_GST
/* Recording from a generated tone: it stops with the room and the lock, and
 * nothing is sent that was not asked for. */
static void
test_recording(void)
{
	static const gchar tone[] = "audiotestsrc is-live=true";
	Client c;
	guint before;
	guint spins = 0;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	lattice_lrg_voice_record(c.self, tone);
	if (!lattice_lrg_voice_is_recording(c.self->pane))
	{
		g_test_skip("no Opus encoder in GStreamer here");
		client_down(&c);
		return;
	}
	frames(&c, 1280, 800, 2);
	g_assert_true(drew(&c, "Recording"));
	g_assert_cmpint(c.self->frame_due, >, 0);
	press(&c, "ESC");
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));

	/* leaving the room closes the microphone */
	lattice_lrg_voice_record(c.self, tone);
	g_assert_true(lattice_lrg_voice_is_recording(c.self->pane));
	lattice_lrg_open_room(c.self, DEV);
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, before);

	/* the lock closes it as well */
	lattice_lrg_voice_record(c.self, tone);
	g_assert_true(lattice_lrg_voice_is_recording(c.self->pane));

	/* a field with the focus keeps its keys */
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->room_filter));
	g_assert_false(lattice_lrg_voice_key(c.self, "ESC"));
	g_assert_false(lattice_lrg_voice_key(c.self, "RET"));
	g_assert_true(lattice_lrg_voice_is_recording(c.self->pane));
	lrg_canvas_set_focused_widget(c.self->canvas, NULL);

	/* thrown away in the middle of stopping: it ends by itself */
	for (spins = 0; spins < 300; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	press(&c, "RET");
	lattice_lrg_open_room(c.self, DEV);
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	lattice_lrg_open_room(c.self, PLAIN);
	for (spins = 0; lattice_lrg_voice_is_busy(c.self) && spins < 7000; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_false(lattice_lrg_voice_is_busy(c.self));
	g_assert_null(private_dir("lattice-voice-"));
	spins = 0;

	/* recorded, stopped, sent */
	lattice_lrg_voice_record(c.self, tone);
	while (spins++ < 700)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	press(&c, "RET");
	for (spins = 0; !drew(&c, "0:0") && spins < 300; spins++)
		frames(&c, 1280, 800, 1);
	for (spins = 0; lattice_lrg_voice_is_recording(c.self->pane) && spins < 3000; spins++)
	{
		(void)lattice_lrg_voice_send(c.self->pane);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), >, before);

	/* closed by the lock, and at the end nothing is left on the disk */
	lattice_lrg_voice_record(c.self, tone);
	g_assert_true(lattice_lrg_voice_is_recording(c.self->pane));
	lock_it(&c);
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	lattice_lrg_voice_record(c.self, tone);
	g_assert_false(lattice_lrg_voice_is_recording(c.self->pane));
	client_down(&c);
	lattice_io_flush();
	g_assert_null(private_dir("lattice-voice-"));
}

/* A sound that played to its end leaves no decrypted file behind. */
static void
test_sound_wiped(void)
{
	Client c;
	LatticeTimelineItem *item;
	guint spins;
	gboolean played = FALSE;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, ALICE);
	frames(&c, 1280, 800, 2);
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
	g_assert_nonnull(item);
	lattice_lrg_voice_toggle(c.self, item);
	for (spins = 0; spins < 3000 && !played; spins++)
	{
		g_autofree gchar *dir = private_dir("lattice-play-");

		played = dir != NULL;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_true(played);
	/* near its end; without a sound card it breaks off at once instead */
	for (spins = 0; spins < 1000; spins++)
	{
		if (spins == 500)
			(void)lattice_lrg_voice_seek(c.self, item, 0.99);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	for (spins = 0; spins < 3000; spins++)
	{
		g_autofree gchar *dir = private_dir("lattice-play-");

		if (dir == NULL)
			break;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpuint(spins, <, 3000);
	client_down(&c);
}
#endif

/* A click on an answer votes; a place opens nothing by itself. */
static void
test_cards(void)
{
	Client c;
	LatticeTimelineItem *item;
	LatticePoll *poll;
	LatticeLrgView *row;
	g_autoptr(LatticePollAnswer) answer = NULL;
	const LatticeLrgHit *hit;
	g_autofree gchar *id = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 1280, 800, 2);
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_POLL);
	g_assert_nonnull(item);
	id = g_strdup(lattice_timeline_item_get_event_id(item));
	poll = g_object_ref(lattice_timeline_item_get_poll(item));
	answer = g_list_model_get_item(lattice_poll_get_answers(poll), 1);
	row = row_of(&c, id);
	hit = hit_with(row, lattice_poll_answer_get_id(answer));
	g_assert_cmpint(hit->id, ==, LATTICE_LRG_HIT_VOTE);
	if (!lattice_poll_answer_get_selected(answer))
		click(&c, hit->x + 20.0f, hit->y + 10.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_true(lattice_poll_answer_get_selected(answer));
	g_object_unref(poll);

	/* a place: its coordinates as text, and the link in a button */
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_LOCATION);
	g_assert_nonnull(item);
	(void)row_of(&c, lattice_timeline_item_get_event_id(item));
	g_assert_true(drew(&c, "Open map"));

	/* every width */
	frames(&c, LRG_MIN_WIDTH, 700, 3);
	frames(&c, 1280, 800, 2);
	client_down(&c);
}

/* Pins under the header, threads from it, back to the room. */
static void
test_banner_and_threads(void)
{
	Client c;
	g_autofree gchar *shown = NULL;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	/* a room with pins, whichever the demo gives them */
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(c.self->rooms)); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(G_LIST_MODEL(c.self->rooms), i);
		g_autofree gchar *id = g_strdup(lattice_room_list_item_get_room_id(room));

		/* an invitation is a page of its own, not a room */
		if ((lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_INVITE) != 0)
			continue;
		lattice_lrg_open_room(c.self, id);
		frames(&c, 1280, 800, 3);
		if (c.self->pane->pinned != NULL && g_list_model_get_n_items(lattice_pinned_messages_get_items(c.self->pane->pinned)) > 0)
			break;
	}
	g_assert_nonnull(c.self->pane->pinned);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_pinned_messages_get_items(c.self->pane->pinned)), >, 0);
	g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(c.self->pane->banner)), >, 0.0f);
	{
		guint n = g_list_model_get_n_items(lattice_pinned_messages_get_items(c.self->pane->pinned));
		g_autoptr(LatticeTimelineItem) pin = g_list_model_get_item(lattice_pinned_messages_get_items(c.self->pane->pinned), 0);
		gint at = lattice_timeline_cursor_find(G_LIST_MODEL(c.self->pane->timeline), lattice_timeline_item_get_event_id(pin));

		click(&c, lrg_widget_get_world_x(LRG_WIDGET(c.self->pane->banner)) + 100.0f,
		      lrg_widget_get_world_y(LRG_WIDGET(c.self->pane->banner)) + 15.0f, GRL_MOUSE_BUTTON_LEFT);
		/* the message is on screen, lit, and the next pin is shown */
		g_assert_cmpint(at, >=, 0);
		g_assert_cmpuint(c.self->pane->pinned_index, ==, 1 % n);
		frames(&c, 1280, 800, 3);
		g_assert_nonnull(lrg_flow_list_get_row(c.self->pane->timeline_list, (guint)at));
		g_assert_true(lrg_widget_get_visible(lrg_flow_list_get_row(c.self->pane->timeline_list, (guint)at)));
		g_assert_null(c.self->pane->reveal_id);
	}
	/* a window too low for it gives the room to the messages */
	frames(&c, 900, 260, 3);
	g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(c.self->pane->banner)), ==, 0.0f);
	frames(&c, 1280, 800, 3);

	lattice_lrg_open_room(c.self, DEV);
	lattice_lrg_show_threads(c.self);
	g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), ==, LATTICE_MINIBUFFER_PROMPT);
	g_assert_cmpuint(lattice_minibuffer_get_n_matches(c.self->minibuffer), >, 0);
	press(&c, "RET");
	g_assert_nonnull(c.self->pane->thread_root);
	/* a thread has no banner of its own */
	g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(c.self->pane->banner)), ==, 0.0f);
	g_assert_true(lattice_lrg_leave_thread(c.self));
	g_assert_null(c.self->pane->thread_root);
	g_assert_cmpstr(c.self->pane->room_id, ==, DEV);
	g_assert_false(lattice_lrg_leave_thread(c.self));

	/* a pin chosen from beside a thread is in the room, not in the thread */
	{
		g_autoptr(LatticeTimelineItem) pin = g_list_model_get_item(lattice_pinned_messages_get_items(c.self->pane->pinned), 0);

		lattice_lrg_show_threads(c.self);
		frames(&c, 1280, 800, 3);
		press(&c, "RET");
		frames(&c, 1280, 800, 4);
		g_assert_nonnull(c.self->pane->thread_root);
		lattice_lrg_reveal_event(c.self, DEV, lattice_timeline_item_get_event_id(pin));
		frames(&c, 1280, 800, 4);
		g_assert_null(c.self->pane->thread_root);
		g_assert_cmpstr(c.self->pane->room_id, ==, DEV);
	}
	/* a message nobody has ends in words, not in silence */
	lattice_lrg_reveal_event(c.self, DEV, "$no-such-message");
	for (i = 0; i < 500 && (c.self->status == NULL || strstr(c.self->status, "Loading") != NULL); i++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_null(strstr(c.self->status, "Loading"));
	client_down(&c);
}

/* The row @id of the form on top, selected; it is brought on screen. */
static LatticeLrgFormRow *
form_row(
	Client      *c,
	const gchar *id
){
	LatticeLrgForm *form = lattice_lrg_form_top(c->self);
	LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, id);

	if (row == NULL)
		g_error("no row %s in %s", id, form->funcs->name);
	g_free(form->section);
	form->section = g_strdup(row->section);
	lattice_lrg_form_update(form);
	g_free(form->selected);
	form->selected = g_strdup(id);
	form->reveal = TRUE;
	frames(c, 1280, 800, 2);
	return lattice_lrg_form_find(form->rows, id);
}

/* Types into the form's entry and gives it. */
static void
form_type(
	Client      *c,
	const gchar *id,
	const gchar *text
){
	(void)form_row(c, id);
	press(c, "RET");
	g_assert_true(lrg_canvas_get_focused_widget(c->self->canvas) == LRG_WIDGET(c->self->form_editor));
	lrg_text_input_set_text(c->self->form_editor, text);
	press_enter(c);
	frames(c, 1280, 800, 2);
}

/* The preferences: applied at once, a protection only after a question. */
static void
test_preferences(void)
{
	Client c;
	LatticeLrgForm *form;
	guint i;
	gboolean moved = FALSE;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->pane->entry, "a draft");
	g_assert_true(lattice_commands_run(c.self->commands, "preferences"));
	form = lattice_lrg_form_top(c.self);
	g_assert_nonnull(form);
	frames(&c, 1280, 800, 2);

	/* every section draws, at every size */
	for (i = 0; i < form->sections->len / 2; i++)
	{
		frames(&c, 1280, 800, 1);
		frames(&c, 640, 300, 1);
		press(&c, "TAB");
	}
	/* no key reaches the room, and nothing is sent from under it */
	press(&c, "x y z");
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "a draft");
	i = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), ==, i);

	/* a switch, a number out of range, a choice, a list */
	(void)form_row(&c, "composer.send_on_enter");
	moved = lattice_config_get_boolean(c.config, "composer.send_on_enter");
	press(&c, "RET");
	g_assert_cmpint(lattice_config_get_boolean(c.config, "composer.send_on_enter"), ==, !moved);
	form_type(&c, "ui.zoom", "100000");
	g_assert_cmpint(lattice_config_get_int(c.config, "ui.zoom"), ==, 100);
	g_assert_nonnull(form->note);
	form_type(&c, "ui.zoom", "110");
	g_assert_cmpint(lattice_config_get_int(c.config, "ui.zoom"), ==, 110);
	form_type(&c, "ui.zoom", "100");
	(void)form_row(&c, "ui.keymap");
	press(&c, "RET");
	g_assert_true(lattice_lrg_form_top(c.self) != form);
	(void)form_row(&c, "+vim");
	press(&c, "RET");
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_assert_true(lattice_keymap_is_modal(c.self->keymap));
	(void)form_row(&c, "keys.bindings");
	press(&c, "RET");
	form_type(&c, "=", "C-c v = next-scene");
	form_type(&c, "=", "C-c V = effects-level");
	{
		g_auto(GStrv) list = lattice_config_get_string_list(c.config, "keys.bindings");

		g_assert_cmpuint(g_strv_length(list), ==, 2);
	}
	(void)form_row(&c, "0");
	press(&c, "RET");
	{
		g_auto(GStrv) list = lattice_config_get_string_list(c.config, "keys.bindings");

		g_assert_cmpuint(g_strv_length(list), ==, 1);
		g_assert_cmpstr(list[0], ==, "C-c V = effects-level");
	}
	press(&c, "ESC");
	g_assert_true(lattice_lrg_form_top(c.self) == form);

	/* loosening a protection: a question; no leaves it, yes does it */
	(void)form_row(&c, "notifications.show_content");
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	g_assert_false(lattice_config_get_boolean(c.config, "notifications.show_content"));
	press(&c, "ESC");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_assert_false(lattice_config_get_boolean(c.config, "notifications.show_content"));
	g_assert_cmpstr(form_row(&c, "notifications.show_content")->value, ==, "false");
	press(&c, "RET");
	press(&c, "y");
	frames(&c, 1280, 800, 3);
	g_assert_true(lattice_config_get_boolean(c.config, "notifications.show_content"));
	/* tightening needs none */
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_false(lattice_config_get_boolean(c.config, "notifications.show_content"));

	/* a key for AI is typed masked and stays in no row */
	(void)form_row(&c, "key:claude");
	press(&c, "RET");
	g_assert_true(lrg_text_input_get_password_mode(c.self->form_editor));
	lrg_text_input_set_text(c.self->form_editor, "sk-very-secret");
	press(&c, "ESC");
	for (i = 0; i < form->rows->len; i++)
	{
		const LatticeLrgFormRow *row = g_ptr_array_index(form->rows, i);

		g_assert_true(row->value == NULL || strstr(row->value, "sk-very-secret") == NULL);
	}
	g_assert_true(lrg_text_input_get_text(c.self->form_editor) == NULL ||
	              *lrg_text_input_get_text(c.self->form_editor) == '\0');

	/* a search finds across sections; Escape clears it, then closes */
	press(&c, "/");
	lrg_text_input_set_text(c.self->form_search, "gif");
	frames(&c, 1280, 800, 2);
	g_assert_cmpuint(form->visible->len, >, 0);
	g_assert_cmpuint(form->visible->len, <, 20);
	press(&c, "ESC");
	press(&c, "ESC");
	g_assert_false(lattice_lrg_form_is_open(c.self));

	/* the lock closes it */
	lattice_lrg_open_preferences(c.self, "ui.zoom");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->selected, ==, "ui.zoom");
	lock_it(&c);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	lattice_lrg_open_preferences(c.self, NULL);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	client_down(&c);
}

/* Waits for a question. */
static void
until_confirm(
	Client *c
){
	guint spins;

	for (spins = 0; c->self->page != LRG_PAGE_CONFIRM && spins < 3000; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpint(c->self->page, ==, LRG_PAGE_CONFIRM);
}

/* A change shows at once, is gone when it is not saved, and saved is a
 * scene of one's own. */
static void
test_scene_editor(void)
{
	Client c;
	g_autofree gchar *dir = lattice_scene_get_user_dir();
	g_autofree gchar *path = g_build_filename(dir, "very-calm.yaml", NULL);
	g_autofree gchar *text = NULL;
	gdouble before;
	guint spins;

	if (no_font())
		return;
	(void)g_unlink(path);
	client_up(&c, "none", "off");
	frames(&c, 1280, 800, 3);
	before = lattice_scene_get_number(c.self->scene, "panel.radius");
	lattice_lrg_open_scene_editor(c.self);
	form_type(&c, "panel.radius", "3");
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(c.self->scene, "panel.radius"), 3.0, 1e-6);
	(void)form_row(&c, "background.effect");
	press(&c, "Right");
	press(&c, "ESC");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(c.self->scene, "panel.radius"), before, 1e-6);

	lattice_lrg_open_scene_editor(c.self);
	form_type(&c, "panel.radius", "3");
	/* a shipped scene's name is refused */
	form_type(&c, "name", "Aurora");
	(void)form_row(&c, "save");
	press(&c, "RET");
	g_assert_nonnull(strstr(lattice_lrg_form_top(c.self)->note, "choose another"));
	form_type(&c, "name", "Very calm");
	(void)form_row(&c, "save");
	press(&c, "RET");
	for (spins = 0; spins < 3000; spins++)
	{
		g_autofree gchar *now = lattice_config_get_string(c.config, "lrg.scene");

		if (strcmp(now, "very-calm") == 0 && lattice_lrg_form_top(c.self)->note != NULL &&
		    g_str_has_prefix(lattice_lrg_form_top(c.self)->note, "Saved"))
			break;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_assert_cmpuint(spins, <, 3000);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "radius: 3"));
	g_assert_nonnull(strstr(text, "extends: deep-space"));
	for (spins = 0; spins < 500; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	press(&c, "ESC");
	g_assert_cmpstr(lattice_scene_get_nick(c.self->scene), ==, "very-calm");
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(c.self->scene, "panel.radius"), 3.0, 1e-6);

	/* over itself: asked, and what was set before is kept */
	lattice_lrg_open_scene_editor(c.self);
	form_type(&c, "panel.gap", "5");
	(void)form_row(&c, "save");
	press(&c, "RET");
	until_confirm(&c);
	press(&c, "y");
	for (spins = 0; spins < 1500; spins++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	press(&c, "ESC");
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(c.self->scene, "panel.gap"), 5.0, 1e-6);
	g_assert_cmpfloat_with_epsilon(lattice_scene_get_number(c.self->scene, "panel.radius"), 3.0, 1e-6);
	(void)g_unlink(path);

	/* a file with a mistake in it is not among the scenes; it is asked about
	 * all the same, and "no" leaves it alone */
	{
		static const gchar mine[] = "extends: aurora\npanel: [ my own work\n";
		g_autofree gchar *said = NULL;

		g_assert_true(g_file_set_contents(path, mine, -1, NULL));
		lattice_lrg_open_scene_editor(c.self);
		form_type(&c, "name", "Very calm");
		(void)form_row(&c, "save");
		press(&c, "RET");
		until_confirm(&c);
		press(&c, "ESC");
		g_assert_true(g_file_get_contents(path, &said, NULL, NULL));
		g_assert_cmpstr(said, ==, mine);
		press(&c, "ESC");
		(void)g_unlink(path);
	}
	client_down(&c);
}

/* Waits until the form on top has the row @id. */
static void
until_row(
	Client      *c,
	const gchar *id
){
	guint spins;

	for (spins = 0; spins < 4000; spins++)
	{
		LatticeLrgForm *form = lattice_lrg_form_top(c->self);

		if (form != NULL && lattice_lrg_form_find(form->rows, id) != NULL)
			return;
		frames(c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_error("no row %s came", id);
}

/* Somebody asks to verify: it opens by itself, but never over a message
 * being written, and takes no key meant for what was there before. */
static void
test_verification(void)
{
	Client c;
	LatticeVerificationSession *session;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->pane->entry));
	lrg_text_area_set_text(c.self->pane->entry, "in the middle of");
	g_assert_nonnull(c.self->security);
	session = lattice_security_center_demo_request(c.self->security, "@alice:lattice.demo", "ALICEPHONE");
	g_assert_nonnull(session);
	frames(&c, 1280, 800, 3);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	lrg_text_area_set_text(c.self->pane->entry, "");
	until_row(&c, "accept");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "verify");

	/* at once: not yet */
	(void)form_row(&c, "accept");
	press(&c, "RET");
	g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_REQUESTED);
	g_usleep(550 * 1000);
	press(&c, "RET");
	until_row(&c, "sas");
	g_usleep(550 * 1000);
	(void)form_row(&c, "sas");
	press(&c, "RET");
	until_row(&c, "match");
	/* the buttons changed a moment ago: a Return meant for the last ones says nothing here */
	(void)form_row(&c, "match");
	press(&c, "RET");
	g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
	g_usleep(550 * 1000);
	frames(&c, 1280, 800, 2);
	{
		g_auto(GStrv) names = lattice_verification_session_get_emoji_names(session);

		g_assert_cmpuint(g_strv_length(names), ==, 7);
		for (i = 0; i < 7; i++)
			g_assert_true(drew(&c, names[i]));
	}
	(void)form_row(&c, "numbers");
	press(&c, "RET");
	frames(&c, 1280, 800, 2);
	(void)form_row(&c, "match");
	press(&c, "RET");
	until_row(&c, "close");
	/* what was selected is gone, and nothing that acts took its place */
	g_assert_null(lattice_lrg_form_top(c.self)->selected);
	g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_DONE);
	press(&c, "ESC");
	g_assert_false(lattice_lrg_form_is_open(c.self));

	/* closing one that runs cancels it: it is never left half done */
	session = lattice_security_center_demo_request(c.self->security, "@alice:lattice.demo", "ALICEPHONE");
	until_row(&c, "accept");
	press(&c, "ESC");
	g_assert_true(lattice_verification_session_is_finished(session));
	client_down(&c);
}

/* The recovery key: shown until it is said to be saved, in no text the
 * client keeps, away behind the lock and there again after it. */
static void
test_recovery_key(void)
{
	static const gchar secret[] = "EsTx AbCd 1234 zzzz";
	Client c;
	LatticeLrgForm *form;
	GHashTableIter iter;
	gpointer key;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_security(c.self);
	form = lattice_lrg_form_top(c.self);
	g_assert_nonnull(form);
	frames(&c, 1280, 800, 2);
	frames(&c, 640, 300, 2);
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "link"));
	press(&c, "ESC");

	c.self->recovery_key = g_strdup(secret);
	c.self->recovery_warning = g_strdup("The key backup could not be made");
	until_row(&c, "saved");
	form = lattice_lrg_form_top(c.self);
	/* what did not work is said with it */
	g_assert_cmpstr(lattice_lrg_form_find(form->rows, "key-warning")->title, ==, c.self->recovery_warning);
	frames(&c, 1280, 800, 3);
	press(&c, "ESC q");
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_hash_table_iter_init(&iter, c.self->labels);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_assert_null(strstr(key, "EsTx"));
	for (i = 0; i < form->rows->len; i++)
	{
		const LatticeLrgFormRow *row = g_ptr_array_index(form->rows, i);

		g_assert_null(strstr(row->title, "EsTx"));
		g_assert_true(row->value == NULL || strstr(row->value, "EsTx") == NULL);
	}
	lock_it(&c);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpstr(c.self->recovery_key, ==, secret);
	fill(&c, "1234-secret");
	until_row(&c, "saved");
	(void)form_row(&c, "saved");
	press(&c, "RET");
	g_assert_null(c.self->recovery_key);
	g_assert_null(c.self->recovery_warning);
	g_assert_false(lattice_lrg_form_is_open(c.self));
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
	lattice_chat_controller_set_markdown(c.self->pane->controller, FALSE);
	for (i = 0; i < G_N_ELEMENTS(texts); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_chat_controller_send_text(c.self->pane->controller, texts[i], NULL, &error));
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
	lrg_text_area_set_text(c.self->pane->entry, "kept");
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
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "kept");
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

/* Waits for the page in front to say something with @text in it. */
static void
until_said(
	Client      *c,
	const gchar *text
){
	guint spins;

	for (spins = 0; spins < 4000; spins++)
	{
		LatticeLrgForm *form = lattice_lrg_form_top(c->self);

		if (form != NULL && form->note != NULL && strstr(form->note, text) != NULL)
			return;
		frames(c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_error("nobody said %s, but %s", text, lattice_lrg_form_top(c->self)->note);
}

/* An invitation is looked at, never opened as if one were in the room. */
static void
test_invitation(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_lrg_open_room(c.self, "!gtk:lattice.demo");
	g_assert_cmpstr(c.self->pane->room_id, ==, PLAIN);
	until_row(&c, "who");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "preview");
	g_assert_nonnull(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "accept"));
	g_assert_null(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "join"));
	/* asked for again (the daemon may), it is still one page */
	lattice_lrg_open_room(c.self, "!gtk:lattice.demo");
	g_assert_cmpuint(c.self->forms->len, ==, 1);
	(void)form_row(&c, "accept");
	press(&c, "RET");
	until_said(&c, "demo");
	/* and it may be tried again */
	g_assert_true(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "accept")->enabled);
	client_down(&c);
}

/* "Mark as read" is there for a room with unread messages, also when they
 * do not notify (a muted room: a dot and no count), and for no other. */
static void
test_room_menu_unread(void)
{
	static const LatticeRoomFlags flags[] = { LATTICE_ROOM_FLAGS_NONE, LATTICE_ROOM_FLAGS_UNREAD };
	Client c;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	for (i = 0; i < G_N_ELEMENTS(flags); i++)
	{
		g_autoptr(LatticeRoomData) data = lattice_room_data_new(PLAIN, "Weekend plans");

		lattice_room_data_set_activity(data, 1000, NULL);
		lattice_room_data_set_flags(data, flags[i]);
		lattice_room_list_model_update_room(c.self->rooms, data);
		lattice_lrg_open_room_menu(c.self, PLAIN);
		g_assert_cmpint(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "read") != NULL, ==, i == 1);
		lattice_lrg_close_forms(c.self);
	}
	client_down(&c);
}

/* A room's menu and the groups: what is moved is moved, what is shut is shut. */
static void
test_room_menu(void)
{
	Client c;
	LatticeLrgForm *form;
	g_autofree gchar *group = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room_menu(c.self, PLAIN);
	form = lattice_lrg_form_top(c.self);
	form_type(&c, "new-group", "Outings");
	group = g_strdup(lattice_room_list_model_get_group_id(c.self->rooms, PLAIN));
	g_assert_cmpint(lattice_room_group_kind_for_id(group), ==, LATTICE_ROOM_GROUP_KIND_CUSTOM);
	g_assert_cmpstr(form_row(&c, "group")->value, ==, group);
	/* leaving is asked about, and no leaves everything as it was */
	(void)form_row(&c, "leave");
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	lattice_lrg_close_forms(c.self);

	/* a group of one's own is renamed under its new id; the others are not renamed */
	lattice_lrg_open_group_menu(c.self, group);
	form_type(&c, "name", "Trips");
	g_assert_cmpstr(lattice_room_list_model_get_group_id(c.self->rooms, PLAIN), !=, group);
	(void)form_row(&c, "delete");
	press(&c, "RET");
	press(&c, "y");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(c.self->rooms, PLAIN), ==, LATTICE_ROOM_GROUP_ROOMS);
	lattice_lrg_open_group_menu(c.self, LATTICE_ROOM_GROUP_FAVOURITES);
	g_assert_null(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "name"));
	g_assert_null(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "delete"));
	client_down(&c);
}

/* Finding and making rooms, without a server: said, not silent. */
static void
test_find(void)
{
	Client c;
	LatticeLrgForm *form;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	g_assert_true(lattice_commands_run(c.self->commands, "room-directory gtk"));
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "directory");
	g_assert_cmpstr(lattice_lrg_form_find(form->rows, "term")->value, ==, "gtk");
	g_assert_nonnull(strstr(form->note, "no server"));
	lattice_lrg_close_forms(c.self);

	/* a public room is not encrypted unless it is asked for; a private one is */
	lattice_lrg_open_new(c.self, LATTICE_LRG_NEW_ROOM);
	g_assert_cmpstr(form_row(&c, "encrypted")->value, ==, "true");
	(void)form_row(&c, "public");
	press(&c, "RET");
	g_assert_cmpstr(form_row(&c, "encrypted")->value, ==, "false");
	(void)form_row(&c, "make");
	press(&c, "RET");
	until_said(&c, "no server");
	lattice_lrg_close_forms(c.self);

	/* what is in a space */
	lattice_lrg_open_space(c.self, "!space-upstream:lattice.demo");
	until_row(&c, "child:0");
	frames(&c, 1280, 800, 2);
	frames(&c, 640, 300, 2);
	lattice_lrg_close_forms(c.self);
	/* closed with the answer still on its way */
	lattice_lrg_open_space(c.self, "!space-upstream:lattice.demo");
	lattice_lrg_close_forms(c.self);
	frames(&c, 1280, 800, 20);
	g_assert_true(lattice_commands_run(c.self->commands, "notification-rules"));
	form = lattice_lrg_form_top(c.self);
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "rule:0"));
	/* a word is checked before anything else happens to it */
	{
		g_autoptr(GError) error = NULL;

		g_assert_false(lattice_notification_settings_check_keyword("a*b", NULL, &error));
		form_type(&c, "keyword", "a*b");
		g_assert_null(lattice_lrg_form_find(form->rows, "word:a*b"));
		g_assert_cmpstr(form->note, ==, error->message);
	}
	form_type(&c, "keyword", "salad");
	until_row(&c, "word:salad");
	form_type(&c, "keyword", "soup");
	until_row(&c, "word:soup");
	/* a word is removed, and a second Return is not for the one that took its place */
	(void)form_row(&c, "word:salad");
	press(&c, "RET");
	press(&c, "RET");
	frames(&c, 1280, 800, 3);
	g_assert_null(lattice_lrg_form_find(form->rows, "word:salad"));
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "word:soup"));
	client_down(&c);
}

/* Plaintext and a file that is there are both asked about; the file is the owner's only. */
static void
test_export(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lattice-lrg-export-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "room.txt", NULL);
	g_autofree gchar *text = NULL;
	const gchar *encrypted = NULL;
	Client c;
	GStatBuf st;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	for (i = 0; encrypted == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(c.self->rooms)); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(G_LIST_MODEL(c.self->rooms), i);
		LatticeRoom *room = lattice_app_get_room(c.app, lattice_room_list_item_get_room_id(item));

		if (room != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) == 0 &&
		    lattice_room_export_needs_confirmation(room))
			encrypted = lattice_room_get_room_id(room);
	}
	g_assert_nonnull(encrypted);
	lattice_lrg_open_export(c.self, encrypted, "text");
	g_assert_cmpstr(form_row(&c, "format")->value, ==, "3");
	form_type(&c, "path", path);
	(void)form_row(&c, "export");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	(void)form_row(&c, "export");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	until_said(&c, "events were written");
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);

	/* nothing can be changed while it is looked whether the file is there: it is that one that is written */
	lattice_lrg_form_top(c.self)->funcs->act(lattice_lrg_form_top(c.self), "export");
	g_assert_false(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "path")->enabled);
	lattice_lrg_form_top(c.self)->funcs->set(lattice_lrg_form_top(c.self), "path", "/nowhere/else");
	g_assert_cmpstr(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "path")->value, ==, path);
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);

	/* somebody's file: not without asking */
	g_assert_true(g_file_set_contents(path, "mine", -1, NULL));
	(void)form_row(&c, "export");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "mine");
	client_down(&c);
	(void)g_unlink(path);
	(void)g_rmdir(dir);
}

/* A plugin runs only after a question that names everything it may do. */
static void
test_plugins(void)
{
	g_autofree gchar *builtin = g_build_filename(g_getenv("LATTICE_TEST_SRCDIR"), "data", "plugins", "builtin", NULL);
	const gchar *dirs[2] = { builtin, NULL };
	LatticePluginManager *manager;
	LatticePlugin *plugin;
	g_auto(GStrv) may = NULL;
	g_autofree gchar *asked = NULL;
	g_autoptr(GError) error = NULL;
	Client c;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	manager = lattice_app_get_plugins(c.app);
	lattice_plugin_manager_set_search_path(manager, dirs);
	lattice_plugin_manager_load_all_async(manager, NULL, NULL, NULL);
	lattice_lrg_open_plugins(c.self);
	until_row(&c, "plugin:gif-search");
	(void)form_row(&c, "plugin:gif-search");
	press(&c, "RET");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "plugin");
	plugin = lattice_plugin_manager_lookup(manager, "gif-search");
	g_assert_nonnull(plugin);

	asked = lattice_plugin_describe_consent(plugin, NULL);
	may = lattice_plugin_get_requested_capabilities(plugin);
	g_assert_cmpuint(g_strv_length(may), >, 2);
	for (i = 0; may[i] != NULL; i++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, may[i]);
		g_autofree gchar *id = g_strconcat("may:", may[i], NULL);
		guint k;

		g_assert_nonnull(strstr(asked, lattice_plugin_capability_describe(may[i])));
		for (k = 0; scope != NULL && scope[k] != NULL; k++)
			g_assert_nonnull(strstr(asked, scope[k]));
		/* nothing can be granted while it is off */
		g_assert_false(form_row(&c, id)->enabled);
	}
	(void)form_row(&c, "on");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	/* the question on screen has each permission in words, with the sites */
	g_assert_cmpstr(lattice_lrg_dialog_get_text(c.self), ==, asked);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_false(lattice_plugin_manager_is_enabled(manager, "gif-search"));
	g_assert_false(lattice_plugin_manager_is_granted(manager, "gif-search", "network"));

	(void)form_row(&c, "on");
	press(&c, "RET");
	press(&c, "y");
	until_said(&c, "Turned on");
	/* the plugins are read again; what was agreed to counts from then on */
	until_row(&c, "may:network");
	g_assert_true(lattice_plugin_manager_is_granted(manager, "gif-search", "network"));
	/* taking back asks nothing; giving again does */
	(void)form_row(&c, "may:network");
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_false(lattice_plugin_manager_is_granted(manager, "gif-search", "network"));
	until_row(&c, "may:network");
	(void)form_row(&c, "may:network");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	until_row(&c, "on");
	(void)form_row(&c, "on");
	press(&c, "RET");
	g_assert_false(lattice_plugin_manager_is_enabled(manager, "gif-search"));
	lattice_lrg_close_forms(c.self);

	/* a plugin that is on gets another site: kept, asked about at once, not reached without a yes */
	lattice_lrg_open_plugins(c.self);
	until_row(&c, "plugin:glab-issue");
	(void)form_row(&c, "plugin:glab-issue");
	press(&c, "RET");
	(void)form_row(&c, "on");
	press(&c, "RET");
	press(&c, "y");
	until_said(&c, "Turned on");
	until_row(&c, "setting:host");
	form_type(&c, "setting:host", "https://git.elsewhere.example");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	g_assert_nonnull(strstr(lattice_lrg_dialog_get_text(c.self), "git.elsewhere.example"));
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	until_said(&c, "cannot reach that site");
	until_row(&c, "setting:host");
	g_assert_cmpstr(form_row(&c, "setting:host")->value, ==, "https://git.elsewhere.example");
	g_assert_false(lattice_plugin_manager_is_granted(manager, "glab-issue", "network"));
	client_down(&c);
}

/* What is typed, pressed or answered goes where it was meant to, or nowhere. */
static void
test_form_hands(void)
{
	Client c;
	LatticeLrgForm *form;
	const gchar *join;

	if (no_font())
		return;
	client_up(&c, "none", "off");

	/* a key being typed, and a search takes its row away: it goes to no other row */
	lattice_lrg_open_preferences(c.self, NULL);
	form = lattice_lrg_form_top(c.self);
	(void)form_row(&c, "key:claude");
	press(&c, "RET");
	g_assert_true(form->editing);
	lrg_text_input_set_text(c.self->form_editor, "sk-not-for-anyone");
	lrg_text_input_set_text(c.self->form_search, "monospace");
	g_assert_false(form->editing);
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->form_editor)));
	g_assert_true(lrg_text_input_get_text(c.self->form_editor) == NULL || *lrg_text_input_get_text(c.self->form_editor) == '\0');
	/* another row chosen: the same */
	lrg_text_input_set_text(c.self->form_search, "");
	(void)form_row(&c, "key:claude");
	press(&c, "RET");
	lrg_text_input_set_text(c.self->form_editor, "sk-not-for-anyone");
	(void)form_row(&c, "ui.font");
	lattice_lrg_form_update(form);
	/* only the plugins' page turns plugins on */
	g_assert_false(lattice_lrg_form_find(form->rows, "plugins.enable")->enabled);
	g_assert_false(lattice_lrg_form_find(form->rows, "plugins.grants")->enabled);
	lattice_lrg_close_forms(c.self);

	/* who may join is chosen from the list, never stepped through; anyone is asked about */
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_lrg_open_room_page(c.self, NULL, "settings");
	form = lattice_lrg_form_top(c.self);
	join = form_row(&c, "join")->value;
	if (strcmp(join, "public") != 0)
	{
		press(&c, "Left");
		g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "choose");
		press(&c, "ESC");
		form->funcs->set(form, "join", "public");
		g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
		press(&c, "ESC");
		until_page(&c, LRG_PAGE_NONE, 0);
	}
	lattice_lrg_close_forms(c.self);

	/* a question goes with the page that asked it: a yes after that is about nothing */
	lattice_lrg_open_room_menu(c.self, PLAIN);
	(void)form_row(&c, "leave");
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	lattice_lrg_close_forms(c.self);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);

	/* a command run by a click is about the room that is open */
	lattice_lrg_open_room(c.self, "!lattice-dev:lattice.demo");
	g_assert_cmpstr(lattice_commands_get_room_id(c.self->commands), ==, "!lattice-dev:lattice.demo");
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lattice_commands_get_room_id(c.self->commands), ==, PLAIN);
	client_down(&c);
}

/*
 * Rooms beside each other: each with its own draft and cursor, the keys and
 * commands about the one with the focus, and nothing left over of a closed one.
 */
static void
test_panes(void)
{
	static const gchar dev[] = "!lattice-dev:lattice.demo";
	static const gchar alice[] = "!dm-alice:lattice.demo";
	Client c;
	LatticeLrgPane *first;
	LatticeLrgPane *second;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	frames(&c, 1600, 900, 2);
	lattice_lrg_open_room(c.self, PLAIN);
	first = c.self->pane;
	lrg_text_area_set_text(first->entry, "for the weekend");
	lattice_lrg_open_beside(c.self, dev, NULL);
	second = c.self->pane;
	g_assert_true(second != first);
	g_assert_cmpstr(second->room_id, ==, dev);
	g_assert_cmpstr(first->room_id, ==, PLAIN);
	g_assert_cmpstr(lattice_commands_get_room_id(c.self->commands), ==, dev);
	frames(&c, 1600, 900, 4);
	/* both are drawn, beside each other, and what was written stayed where it was */
	g_assert_cmpfloat(lrg_widget_get_world_x(LRG_WIDGET(second->chat)), >=,
	                  lrg_widget_get_world_x(LRG_WIDGET(first->chat)) + lrg_widget_get_width(LRG_WIDGET(first->chat)));
	g_assert_cmpstr(lrg_text_area_get_text(first->entry), ==, "for the weekend");
	g_assert_cmpstr(lrg_text_area_get_text(second->entry), !=, "for the weekend");

	/* a room that is open gets the focus, not a second pane */
	lattice_lrg_open_beside(c.self, PLAIN, NULL);
	g_assert_true(c.self->pane == first);
	lattice_lrg_open_room(c.self, dev);
	g_assert_true(c.self->pane == second);
	g_assert_cmpuint(c.self->panes->len, ==, 2);

	/* a click into the other pane's entry: what is typed and sent is that pane's */
	frames(&c, 1280, 800, 3);
	click(&c, lrg_widget_get_world_x(LRG_WIDGET(first->entry)) + 20.0f, lrg_widget_get_world_y(LRG_WIDGET(first->entry)) + 10.0f,
	      GRL_MOUSE_BUTTON_LEFT);
	frames(&c, 1600, 900, 2);
	g_assert_true(c.self->pane == first);
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(first->entry));
	i = g_list_model_get_n_items(G_LIST_MODEL(second->timeline));
	lattice_lrg_composer_send(c.self->pane);
	g_assert_cmpstr(lrg_text_area_get_text(first->entry), ==, "");
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(second->timeline)), ==, i);

	/* the keyboard's way there and back; a menu belongs to the pane it was opened in */
	g_assert_true(lattice_commands_run(c.self->commands, "other-pane"));
	g_assert_true(c.self->pane == second);
	lattice_lrg_cursor_move(c.self, -1);
	g_assert_nonnull(second->cursor_id);
	g_assert_null(first->cursor_id);

	/* every layout, and sizes that have no space for two */
	for (i = 0; i < 4; i++)
	{
		g_assert_true(lattice_commands_run(c.self->commands, "next-layout"));
		frames(&c, 1600, 900, 2);
		frames(&c, 640, 400, 2);
		g_assert_true(lrg_widget_get_visible(LRG_WIDGET(second->chat)));
		g_assert_false(lrg_widget_get_visible(LRG_WIDGET(first->chat)));
	}
	frames(&c, 1600, 900, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(first->chat)));

	/* as many as fit, then a word about it */
	lattice_lrg_open_beside(c.self, alice, NULL);
	g_assert_cmpuint(c.self->panes->len, ==, 3);
	frames(&c, 900, 500, 3);
	{
		guint before = c.self->panes->len;

		lattice_lrg_open_beside(c.self, "!hq:matrix.org", NULL);
		g_assert_cmpuint(c.self->panes->len, ==, before);
		g_assert_nonnull(strstr(c.self->status, "no space"));
	}

	/* a pane whose own button closes it, and one closed while something is on its way there */
	frames(&c, 1600, 900, 2);
	lattice_lrg_pane_close_later(c.self->pane);
	lattice_lrg_pane_close_later(c.self->pane);
	frames(&c, 1600, 900, 4);
	g_assert_cmpuint(c.self->panes->len, ==, 2);
	lattice_lrg_pane_close(first);
	g_assert_cmpuint(c.self->panes->len, ==, 1);
	g_assert_true(c.self->pane == second);
	frames(&c, 1600, 900, 3);
	/* the last one closes its room and stays */
	lattice_lrg_pane_close(second);
	g_assert_true(c.self->pane == second);
	g_assert_null(second->room_id);
	lattice_lrg_open_beside(c.self, PLAIN, NULL);
	g_assert_cmpuint(c.self->panes->len, ==, 1);

	/* the lock closes over all of them, and they are there after it */
	lattice_lrg_open_beside(c.self, dev, NULL);
	lock_it(&c);
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->tiles)));
	client_down(&c);
}

/* A query typed, run, its row jumped to; and a locked client that finds nothing. */
/* Whether a paragraph of the page has @text; the entry of the query does not count. */
static gboolean
query_said(
	LatticeLrgForm *form,
	const gchar    *text
){
	guint i;

	for (i = 0; i < form->rows->len; i++)
	{
		const LatticeLrgFormRow *row = g_ptr_array_index(form->rows, i);

		if (row->kind == LATTICE_LRG_FORM_TEXT && row->title != NULL && strstr(row->title, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

static void
test_query(void)
{
	Client c;
	LatticeLrgForm *form;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_true(lattice_commands_run(c.self->commands, "query"));
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "query");
	/* it opens with the caret in the entry of several lines */
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(c.self->form_area));
	lrg_text_area_set_text(c.self->form_area, "messages | summarize n = count(), by: {sender_name} | sort n DESC | chart");
	/* coloured while it is typed */
	g_assert_cmpuint(lrg_text_layout_get_n_spans(lrg_text_area_get_layout(c.self->form_area)), >, 3);
	press_enter(&c);
	until_row(&c, "chart");
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "row:0"));
	frames(&c, 1280, 800, 3);
	frames(&c, 640, 300, 3);
	/* a row that is about no message says so, and the page stays */
	(void)form_row(&c, "row:0");
	press(&c, "RET");
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_assert_nonnull(strstr(form->note, "not about one message"));

	/* messages found by words: the row leads to one, in whatever room it is */
	(void)form_row(&c, "query");
	press(&c, "RET");
	lrg_text_area_set_text(c.self->form_area, "from:alice");
	press_enter(&c);
	for (i = 0; i < 4000 && (lattice_lrg_form_find(form->rows, "chart") != NULL || lattice_lrg_form_find(form->rows, "row:0") == NULL); i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_null(lattice_lrg_form_find(form->rows, "chart"));
	(void)form_row(&c, "row:0");
	press(&c, "RET");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_nonnull(c.self->pane->room_id);

	/* one that is wrong: the reason, no rows */
	lattice_lrg_open_query(c.self, "messages | no_such_command");
	form = lattice_lrg_form_top(c.self);
	for (i = 0; i < 4000 && !query_said(form, "no_such_command"); i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(500);
	}
	g_assert_true(query_said(form, "no_such_command"));
	g_assert_null(lattice_lrg_form_find(form->rows, "row:0"));
	lattice_lrg_close_forms(c.self);

	/* one that a model wrote takes the place of the page that waited, and is not run */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_ASK_HISTORY);
		gboolean handled = FALSE;

		g_signal_emit_by_name(c.self->commands, "ai-started", request, "a model on this computer");
		g_signal_emit_by_name(c.self->commands, "propose-query", "messages", &handled);
		g_assert_true(handled);
		g_assert_cmpuint(c.self->forms->len, ==, 1);
		form = lattice_lrg_form_top(c.self);
		g_assert_cmpstr(form->funcs->name, ==, "query");
		for (i = 0; i < 200; i++)
		{
			frames(&c, 1280, 800, 1);
			g_usleep(1000);
		}
		g_assert_null(lattice_lrg_form_find(form->rows, "row:0"));
		press_enter(&c);
		until_row(&c, "row:0");
	}
	/* closed while it runs */
	lattice_lrg_close_forms(c.self);
	lattice_lrg_open_query(c.self, "messages");
	lock_it(&c);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	client_down(&c);
}

/* How many widgets of the shown dashboard are told that somebody sees them. */
static guint
n_seen(
	Client *c
){
	GListModel *widgets = lattice_dashboard_board_get_widgets(lattice_dashboard_get_active(lattice_app_get_dashboard(c->app)));
	guint n = 0;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);

		n += lattice_widget_instance_get_visible(widget) ? 1 : 0;
	}
	return n;
}

/* The dashboard: shown without a room, moved about in, and asking for nothing when nobody sees it. */
static void
test_dashboard(void)
{
	Client c;
	LatticeDashboardBoard *board;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	board = lattice_dashboard_get_active(lattice_app_get_dashboard(c.app));
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(n_seen(&c), ==, 0);
	g_assert_true(lattice_commands_run(c.self->commands, "dashboard"));
	frames(&c, 1280, 800, 3);
	g_assert_null(c.self->pane->room_id);
	g_assert_cmpuint(n_seen(&c), >, 0);
	/* a small window has space for fewer, a narrow one shows them one below another */
	before = n_seen(&c);
	frames(&c, 1280, 330, 3);
	g_assert_cmpuint(n_seen(&c), <, before);
	frames(&c, 1280, 800, 3);

	/* the keys choose one and open it, whole */
	press(&c, "j");
	g_assert_nonnull(c.self->dashboard->cursor);
	press(&c, "l");
	press(&c, "RET");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "widget");
	press(&c, "ESC");
	/* its card is still there, and goes on as before */
	frames(&c, 1280, 800, 3);
	g_assert_true(lattice_widget_instance_get_visible(lattice_dashboard_board_lookup(board, c.self->dashboard->cursor)));
	/* a narrow window shows the rooms instead: nobody sees a widget, and its keys are not in force */
	frames(&c, 640, 800, 3);
	g_assert_cmpuint(n_seen(&c), ==, 0);
	g_assert_false(lattice_lrg_dashboard_key(c.self, "e"));
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(n_seen(&c), >, 0);
	/* scrolled, what lies under the bar is not there to be clicked */
	{
		LatticeLrgView *home = c.self->pane->home;
		gfloat x = lrg_widget_get_world_x(LRG_WIDGET(home));
		gfloat y = lrg_widget_get_world_y(LRG_WIDGET(home));
		g_autoptr(LrgUIEvent) wheel = NULL;
		guint i;

		frames(&c, 1280, 420, 3);
		wheel = lrg_ui_event_new_scroll(x + 100.0f, y + 100.0f, 0.0f, -2.0f);
		(void)home->funcs->event(home, wheel);
		frames(&c, 1280, 420, 3);
		for (i = 0; i < home->hits->len; i++)
		{
			const LatticeLrgHit *hit = &g_array_index(home->hits, LatticeLrgHit, i);

			g_assert_true(hit->data == NULL || hit->height == 0.0f || hit->y >= y + 44.0f);
		}
		frames(&c, 1280, 800, 3);
	}
	press(&c, "e");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "widget-settings");
	form_type(&c, "title", "Of my own");
	/* a number that is none is refused, and the page stays */
	form_type(&c, "refresh", "soon");
	(void)form_row(&c, "save");
	press(&c, "RET");
	g_assert_nonnull(lattice_lrg_form_top(c.self));
	g_assert_nonnull(lattice_lrg_form_top(c.self)->note);
	form_type(&c, "refresh", "");
	(void)form_row(&c, "save");
	press(&c, "RET");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpstr(lattice_widget_instance_get_title(lattice_dashboard_board_lookup(board, c.self->dashboard->cursor)), ==, "Of my own");

	/* one more, and away again */
	before = g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board));
	press(&c, "a");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "widget-add");
	{
		LatticeLrgForm *form = lattice_lrg_form_top(c.self);
		guint i;

		for (i = 0; i < form->rows->len; i++)
			if (g_str_has_prefix(((LatticeLrgFormRow *)g_ptr_array_index(form->rows, i))->id, "type:"))
			{
				g_autofree gchar *id = g_strdup(((LatticeLrgFormRow *)g_ptr_array_index(form->rows, i))->id);

				(void)form_row(&c, id);
				break;
			}
	}
	press(&c, "RET");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)), ==, before + 1);
	lattice_lrg_close_forms(c.self);
	press(&c, "d");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)), ==, before);
	before--;

	/* resetting is asked about */
	lattice_lrg_open_dashboard_menu(c.self);
	(void)form_row(&c, "reset");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)), ==, before + 1);
	lattice_lrg_close_forms(c.self);

	/* behind a room, and under the lock, nobody sees them */
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(n_seen(&c), >, 0);
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(n_seen(&c), ==, 0);
	lattice_lrg_open_room(c.self, NULL);
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(n_seen(&c), >, 0);
	lock_it(&c);
	g_assert_cmpuint(n_seen(&c), ==, 0);
	client_down(&c);
}

/* A room's files on a page, a link of a widget shown whole before it opens, a widget of the room's own. */
/* A click on what the panel drew for @id, with @data when there are several. */
static void
info_click(
	Client      *c,
	const gchar *data,
	gfloat       from_right,
	gfloat       from_top
){
	LrgWidget *view = LRG_WIDGET(c->self->info_view);
	guint i;

	if (data == NULL)
	{
		click(c, lrg_widget_get_world_x(view) + lrg_widget_get_width(view) - from_right, lrg_widget_get_world_y(view) + from_top,
		      GRL_MOUSE_BUTTON_LEFT);
		return;
	}
	for (i = 0; i < c->self->info_view->hits->len; i++)
	{
		LatticeLrgHit *hit = &g_array_index(c->self->info_view->hits, LatticeLrgHit, i);

		if (g_strcmp0(hit->data, data) == 0 && hit->height > 4.0f)
		{
			click(c, hit->x + 40.0f, hit->y + 6.0f, GRL_MOUSE_BUTTON_LEFT);
			return;
		}
	}
	g_test_message("nothing drawn for %s", data);
	g_test_fail();
}

/* The room's panel at the right edge. */
static void
test_room_info(void)
{
	static const gchar dev[] = "!lattice-dev:lattice.demo";
	Client c;
	LatticeDashboard *dashboard;
	g_autoptr(LatticeWidgetInstance) widget = NULL;
	LrgWidget *view;
	LrgWidget *tiles;
	gfloat before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	dashboard = lattice_app_get_dashboard(c.app);
	view = LRG_WIDGET(c.self->info_view);
	tiles = LRG_WIDGET(c.self->tiles);
	lattice_lrg_open_room(c.self, NULL);
	frames(&c, 1280, 800, 2);
	/* nothing to tell about without a room */
	g_assert_true(lattice_commands_run(c.self->commands, "room-info"));
	frames(&c, 1280, 800, 2);
	g_assert_false(lattice_lrg_info_is_shown(c.self));
	lattice_lrg_open_room(c.self, dev);
	frames(&c, 1280, 800, 3);
	g_assert_false(lrg_widget_get_visible(view));
	before = lrg_widget_get_width(tiles);

	/* beside the conversation, which makes way */
	g_assert_true(lattice_commands_run(c.self->commands, "room-info"));
	frames(&c, 1280, 800, 3);
	g_assert_true(lattice_lrg_info_is_shown(c.self));
	g_assert_true(lrg_widget_get_visible(view));
	g_assert_cmpfloat(lrg_widget_get_width(tiles), <, before);
	g_assert_cmpfloat(lrg_widget_get_world_x(view), >=, lrg_widget_get_world_x(tiles) + lrg_widget_get_width(tiles));
	g_assert_cmpfloat(lrg_widget_get_world_x(view) + lrg_widget_get_width(view), <=, 1280.0f);

	/* people: a page of the room it is about */
	{
		g_autofree gchar *people = g_strdup_printf("%d", (gint)LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE);
		g_autofree gchar *invite = g_strdup_printf("%d", (gint)LATTICE_ROOM_SIDEBAR_ENTRY_INVITE);
		g_autofree gchar *leave = g_strdup_printf("%d", (gint)LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE);

		info_click(&c, people, 0.0f, 0.0f);
		frames(&c, 1280, 800, 2);
		g_assert_true(lattice_lrg_form_is_open(c.self));
		g_assert_cmpstr(lattice_lrg_form_top(c.self)->section, ==, "people");
		lattice_lrg_close_forms(c.self);
		frames(&c, 1280, 800, 2);
		info_click(&c, invite, 0.0f, 0.0f);
		frames(&c, 1280, 800, 2);
		g_assert_cmpstr(lattice_lrg_form_top(c.self)->selected, ==, "invite");
		lattice_lrg_close_forms(c.self);
		frames(&c, 1280, 800, 2);
		/* leaving asks, and No leaves nothing */
		info_click(&c, leave, 0.0f, 0.0f);
		until_page(&c, LRG_PAGE_CONFIRM, 0);
		press(&c, "ESC");
		until_page(&c, LRG_PAGE_NONE, 0);
		g_assert_nonnull(lattice_room_list_model_lookup(c.self->rooms, dev));
	}

	/* a widget of the user's is seen while it is drawn, and only then */
	{
		g_autoptr(GError) error = NULL;
		LatticeWidgetInstance *made = lattice_dashboard_add_room_widget(dashboard, dev, FALSE, "matrix.polls", NULL, &error);

		g_assert_no_error(error);
		widget = g_object_ref(made);
	}
	frames(&c, 1500, 1600, 4);
	g_assert_true(lattice_widget_instance_get_visible(widget));
	frames(&c, 1500, 500, 4);
	g_assert_false(lattice_widget_instance_get_visible(widget));
	frames(&c, 1500, 1600, 4);
	g_assert_true(lattice_widget_instance_get_visible(widget));
	/* a page of it closed: the panel still shows it */
	lattice_lrg_open_widget(c.self, widget);
	frames(&c, 1500, 1600, 2);
	lattice_lrg_close_forms(c.self);
	frames(&c, 1500, 1600, 3);
	g_assert_true(lattice_widget_instance_get_visible(widget));

	/* another room, and none: it goes along */
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1500, 1600, 4);
	g_assert_true(lattice_lrg_info_is_shown(c.self));
	g_assert_false(lattice_widget_instance_get_visible(widget));
	lattice_lrg_open_room(c.self, NULL);
	frames(&c, 1500, 1600, 3);
	g_assert_false(lrg_widget_get_visible(view));
	lattice_lrg_open_room(c.self, dev);
	frames(&c, 1500, 1600, 4);
	g_assert_true(lattice_widget_instance_get_visible(widget));

	/* no space: none, nobody looks, and the page is what is asked for */
	frames(&c, 900, 700, 4);
	g_assert_false(lrg_widget_get_visible(view));
	g_assert_false(lattice_widget_instance_get_visible(widget));
	g_assert_true(lattice_commands_run(c.self->commands, "room-info"));
	frames(&c, 900, 700, 2);
	g_assert_true(lattice_lrg_form_is_open(c.self));
	lattice_lrg_close_forms(c.self);
	/* one pane is wide enough here, but the window shows only one thing */
	frames(&c, 780, 700, 4);
	g_assert_true(lattice_commands_run(c.self->commands, "room-info"));
	frames(&c, 780, 700, 2);
	g_assert_true(lattice_lrg_form_is_open(c.self));
	lattice_lrg_close_forms(c.self);
	frames(&c, 640, 420, 3);
	g_assert_false(lrg_widget_get_visible(view));
	frames(&c, 1500, 1600, 4);
	/* its own page goes on when the panel has to go */
	lattice_lrg_open_widget(c.self, widget);
	frames(&c, 900, 700, 4);
	g_assert_false(lattice_lrg_info_is_shown(c.self));
	g_assert_true(lattice_widget_instance_get_visible(widget));
	lattice_lrg_close_forms(c.self);
	frames(&c, 900, 700, 3);
	g_assert_false(lattice_widget_instance_get_visible(widget));

	/* it makes way for one more pane, and is there again when that is closed */
	frames(&c, 1200, 900, 4);
	g_assert_true(lattice_lrg_info_is_shown(c.self));
	lattice_lrg_open_beside(c.self, PLAIN, "columns");
	frames(&c, 1200, 900, 4);
	g_assert_cmpuint(c.self->panes->len, ==, 2);
	g_assert_false(lrg_widget_get_visible(view));
	lattice_lrg_pane_close(c.self->pane);
	frames(&c, 1200, 900, 4);
	g_assert_true(lattice_lrg_info_is_shown(c.self));
	lattice_lrg_open_room(c.self, dev);

	/* pressed on one thing and let go on another: neither */
	frames(&c, 1280, 800, 4);
	{
		LrgCanvasInput input;
		const LatticeLrgHit *people = NULL;
		const LatticeLrgHit *invite = NULL;
		g_autofree gchar *a = g_strdup_printf("%d", (gint)LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE);
		g_autofree gchar *b = g_strdup_printf("%d", (gint)LATTICE_ROOM_SIDEBAR_ENTRY_INVITE);
		gfloat x;
		gfloat from;
		gfloat to;
		guint i;

		for (i = 0; i < c.self->info_view->hits->len; i++)
		{
			const LatticeLrgHit *hit = &g_array_index(c.self->info_view->hits, LatticeLrgHit, i);

			if (g_strcmp0(hit->data, a) == 0)
				people = hit;
			else if (g_strcmp0(hit->data, b) == 0)
				invite = hit;
		}
		g_assert_true(people != NULL && invite != NULL);
		x = people->x + 40.0f;
		from = people->y + 6.0f;
		to = invite->y + 6.0f;
		for (i = 0; i < 4; i++)
		{
			lrg_canvas_input_init(&input);
			input.pointer_x = x;
			input.pointer_y = i < 2 ? from : to;
			input.buttons_pressed = i == 1 ? LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT) : 0;
			input.buttons_down = i == 1 || i == 2 ? LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT) : 0;
			input.buttons_released = i == 3 ? LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT) : 0;
			lrg_canvas_process_input(c.self->canvas, &input);
			frames(&c, 1280, 800, 1);
		}
		g_assert_false(lattice_lrg_form_is_open(c.self));
	}
	frames(&c, 1500, 1600, 4);
	g_assert_true(lrg_widget_get_visible(view));

	/* its cross closes it */
	frames(&c, 1280, 800, 3);
	info_click(&c, NULL, 26.0f, 24.0f);
	frames(&c, 1500, 1600, 3);
	g_assert_false(lattice_lrg_info_is_shown(c.self));
	g_assert_false(lattice_widget_instance_get_visible(widget));
	g_assert_true(lattice_commands_run(c.self->commands, "room-info"));
	frames(&c, 1500, 1600, 4);

	/* behind the lock there is nothing of it, and it is back after it */
	g_assert_true(lattice_widget_instance_get_visible(widget));
	lock_it(&c);
	frames(&c, 1500, 1600, 3);
	g_assert_false(lrg_widget_get_visible(view));
	g_assert_false(lattice_widget_instance_get_visible(widget));
	client_down(&c);
}

static void
test_room_widgets(void)
{
	Client c;
	LatticeDashboard *dashboard;
	g_autoptr(LatticeWidgetAction) link = NULL;
	g_autoptr(LatticeWidgetInstance) widget = NULL;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	dashboard = lattice_app_get_dashboard(c.app);
	lattice_lrg_open_room(c.self, "!lattice-dev:lattice.demo");
	g_assert_true(lattice_commands_run(c.self->commands, "room-files"));
	until_row(&c, "at:0");
	/* a file leads to its message */
	(void)form_row(&c, "at:0");
	press(&c, "RET");
	frames(&c, 1280, 800, 3);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_true(lattice_commands_run(c.self->commands, "room-polls"));
	frames(&c, 1280, 800, 3);
	lattice_lrg_close_forms(c.self);

	before = g_list_model_get_n_items(lattice_dashboard_get_room_widgets(dashboard, "!lattice-dev:lattice.demo"));
	lattice_lrg_open_room_page(c.self, NULL, "widgets");
	(void)form_row(&c, "widget-add");
	press(&c, "RET");
	(void)form_row(&c, "type:matrix.polls") ;
	press(&c, "RET");
	g_assert_cmpuint(g_list_model_get_n_items(lattice_dashboard_get_room_widgets(dashboard, "!lattice-dev:lattice.demo")), ==, before + 1);
	widget = g_list_model_get_item(lattice_dashboard_get_room_widgets(dashboard, "!lattice-dev:lattice.demo"), 0);
	lattice_lrg_close_forms(c.self);

	link = lattice_widget_action_new_open_uri("https://example.org/a?b=c", NULL);
	g_assert_nonnull(link);
	lattice_lrg_widget_do(c.self, widget, link);
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	g_assert_nonnull(strstr(lattice_lrg_dialog_get_text(c.self), "https://example.org/a?b=c"));
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	/* locked meanwhile: it does nothing any more */
	lattice_lrg_widget_do(c.self, widget, link);
	lock_it(&c);
	frames(&c, 1280, 800, 3);
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_LOCK);
	client_down(&c);
}

/*
 * What a model answers: text that stays text, put into the draft only by the
 * user's button and only where it came from; and the questions before one is
 * asked, every step of them.
 */
static void
test_ai_answer(void)
{
	static const gchar hostile[] = "[color=red]<b>bold</b>[/color] https://example.org";
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE);
	g_autoptr(LatticeAiConfirmation) agreement = NULL;
	Client c;
	LatticeLrgForm *form;
	gboolean handled = FALSE;
	guint steps;
	guint i;

	if (no_font())
		return;
	g_assert_true(g_setenv("LATTICE_AI_SMOKE_ECHO", "1", TRUE));
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_ai_request_set_room_id(request, PLAIN);
	g_signal_emit_by_name(c.self->commands, "ai-started", request, "a model on this computer");
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "ai");
	g_signal_emit_by_name(c.self->commands, "ai-delta", "[color=red]<b>bo");
	g_signal_emit_by_name(c.self->commands, "ai-delta", "ld</b>[/color] https://example.org");
	frames(&c, 1280, 800, 3);
	g_assert_cmpstr(lattice_lrg_form_find(form->rows, "answer")->title, ==, hostile);
	/* nothing to copy or to take over before it is done */
	g_assert_null(lattice_lrg_form_find(form->rows, "copy"));
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "stop"));
	g_signal_emit_by_name(c.self->commands, "ai-failed", "it went away");
	g_assert_null(lattice_lrg_form_find(form->rows, "stop"));
	g_assert_cmpstr(lattice_lrg_form_find(form->rows, "answer")->title, ==, hostile);
	/* another question takes its page; what comes after the page was closed is dropped */
	g_signal_emit_by_name(c.self->commands, "ai-started", request, "a model on this computer");
	g_assert_cmpuint(c.self->forms->len, ==, 1);
	lattice_lrg_close_forms(c.self);
	g_signal_emit_by_name(c.self->commands, "ai-delta", "late");
	g_assert_false(lattice_lrg_form_is_open(c.self));

	/* a destination elsewhere is agreed to in as many steps as it has; one no ends it */
	g_assert_true(lattice_config_set_boolean(c.config, "ai.enabled", TRUE, NULL));
	g_assert_true(lattice_config_set_string(c.config, "ai.encrypted.provider", "claude", NULL));
	agreement = lattice_ai_confirmation_for_change(c.config, "ai.features.summarize.encrypted", "true");
	g_assert_nonnull(agreement);
	steps = lattice_ai_confirmation_get_n_steps(agreement);
	g_assert_cmpuint(steps, ==, 2);
	g_signal_emit_by_name(c.self->commands, "ai-confirm", agreement, &handled);
	g_assert_true(handled);
	for (i = 0; i < steps; i++)
	{
		until_page(&c, LRG_PAGE_CONFIRM, 0);
		g_assert_cmpstr(lattice_lrg_dialog_get_text(c.self), ==, lattice_ai_confirmation_get_body(agreement, i));
		press(&c, i + 1 < steps ? "y" : "ESC");
	}
	until_page(&c, LRG_PAGE_NONE, 0);

	/* the library asks; declined, the page that waited says so and offers no Stop.  The stand-in model asks nobody. */
	g_assert_true(lattice_config_set_boolean(c.config, "ai.features.rephrase.encrypted", TRUE, NULL));
	lattice_lrg_open_room(c.self, DEV);
	g_assert_true(lattice_commands_run(c.self->commands, "ai-rephrase make it short"));
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "ai");
	g_assert_null(lattice_lrg_form_find(form->rows, "stop"));
	g_assert_null(lattice_lrg_form_find(form->rows, "replace"));
	lattice_lrg_close_forms(c.self);

	/* agreed to: the answer goes into the draft it was asked from, a thread's too, and nowhere else */
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->pane->entry, "of the room");
	{
		LatticeTimelineItem *item = NULL;
		LatticeLrgPane *room = c.self->pane;
		LatticeLrgPane *thread;

		for (i = 0; item == NULL || lattice_timeline_item_get_event_id(item) == NULL; i++)
		{
			g_clear_object(&item);
			item = g_list_model_get_item(G_LIST_MODEL(room->timeline), i);
			g_assert_nonnull(item);
		}
		frames(&c, 1600, 900, 2);
		lattice_lrg_open_beside(c.self, DEV, NULL);
		thread = c.self->pane;
		g_assert_true(thread != room);
		lattice_lrg_open_thread(c.self, PLAIN, lattice_timeline_item_get_event_id(item));
		g_assert_nonnull(thread->thread_root);
		lrg_text_area_set_text(thread->entry, "of the thread");
		g_assert_true(lattice_config_set_boolean(c.config, "ai.features.rephrase.unencrypted", TRUE, NULL));
		g_assert_true(lattice_commands_run(c.self->commands, "ai-rephrase"));
		press(&c, "RET");
		until_row(&c, "replace");
		(void)form_row(&c, "replace");
		press(&c, "RET");
		g_assert_cmpstr(lrg_text_area_get_text(room->entry), ==, "of the room");
		g_assert_nonnull(strstr(lrg_text_area_get_text(thread->entry), "Echo"));

		/* back to a room that is beside it closes the thread's pane */
		g_assert_true(lattice_lrg_leave_thread(c.self));
		frames(&c, 1600, 900, 4);
		g_assert_cmpuint(c.self->panes->len, ==, 1);
		g_assert_true(c.self->pane == room);
		g_object_unref(item);
	}
	client_down(&c);
}

/* A plugin's wall of pictures: chosen by key, sent once, and gone with the page. */
/* The demo's cards: one opens over the wall, its button asks once, and the
 * card then says so; nothing is sent to the room. */
static void
test_card_wall(void)
{
	Client c;
	GListModel *sent;
	LatticeLrgForm *form;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	sent = G_LIST_MODEL(lattice_app_get_timeline(c.app, DEV));
	before = g_list_model_get_n_items(sent);
	lattice_app_open_demo_choices(c.app, DEV);
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "gif");
	until_row(&c, "wall");
	frames(&c, 1280, 800, 6);
	press(&c, "Right");
	press(&c, "RET");
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "card");
	g_assert_cmpstr(form->title, ==, "The Lattice");
	until_row(&c, "act:Request");
	frames(&c, 1280, 800, 3);
	form->funcs->act(form, "act:Request");
	while (lattice_lrg_form_find(form->rows, "act:Request") != NULL)
		frames(&c, 1280, 800, 1);
	/* back to the wall, then away */
	press(&c, "ESC");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "gif");
	frames(&c, 640, 400, 3);
	press(&c, "ESC");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpuint(g_list_model_get_n_items(sent), ==, before);
	client_down(&c);
}

static void
test_gif_wall(void)
{
	Client c;
	GListModel *sent;
	LatticeLrgForm *form;
	guint before;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_app_open_demo_media_picker(c.app, DEV);
	/* whatever room is open: it goes where the command was typed */
	sent = G_LIST_MODEL(lattice_app_get_timeline(c.app, DEV));
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "gif");
	until_row(&c, "wall");
	frames(&c, 1280, 800, 6);
	/* the previews come and are decoded without a window too */
	for (i = 0; i < 40; i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(2000);
	}
	press(&c, "Right");
	press(&c, "Down");
	press(&c, "Left");
	frames(&c, 640, 400, 3);
	before = g_list_model_get_n_items(sent);
	/* under the pictures is "More", and back */
	for (i = 0; i < 40; i++)
		press(&c, "Down");
	press(&c, "Up");
	press(&c, "RET");
	press(&c, "RET");
	for (i = 0; i < 3000 && lattice_lrg_form_is_open(c.self); i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	/* sent once, and the wall goes by itself */
	g_assert_false(lattice_lrg_form_is_open(c.self));
	{
		guint pictures = 0;

		for (i = before; i < g_list_model_get_n_items(sent); i++)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(sent, i);

			pictures += lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE ? 1 : 0;
		}
		g_assert_cmpuint(pictures, ==, 1);
	}
	/* one that comes while the lock is closed is closed, not kept waiting */
	{
		g_autoptr(LatticeMediaPicker) late = lattice_media_picker_new_demo();

		lock_it(&c);
		g_signal_emit_by_name(c.app, "plugin-media-picker", late);
		g_assert_false(lattice_lrg_form_is_open(c.self));
		g_assert_true(lattice_media_picker_get_closed(late));
	}
	client_down(&c);
}

/* The draft in the user's editor: back into the conversation it came from. */
static void
test_editor(void)
{
	Client c;
	g_autofree gchar *script = g_build_filename(g_get_tmp_dir(), "lattice-lrg-editor.sh", NULL);
	guint i;

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(script, "#!/bin/sh\nsleep 0.2\nprintf ' and more' >> \"$1\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(script, 0700), ==, 0);
	client_up(&c, "none", "off");
	g_assert_true(lattice_config_set_string(c.config, "composer.editor", script, NULL));
	lattice_lrg_open_room(c.self, PLAIN);
	lrg_text_area_set_text(c.self->pane->entry, "some");
	g_assert_true(lattice_commands_run(c.self->commands, "edit-in-editor"));
	g_assert_false(lrg_text_area_get_editable(c.self->pane->entry));
	for (i = 0; i < 4000 && !lrg_text_area_get_editable(c.self->pane->entry); i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "some and more");

	/* another room opened meanwhile: that one can be written in, and the text is the other's draft */
	g_assert_true(lattice_commands_run(c.self->commands, "edit-in-editor"));
	lattice_lrg_open_room(c.self, "!lattice-dev:lattice.demo");
	g_assert_true(lrg_text_area_get_editable(c.self->pane->entry));
	for (i = 0; i < 600; i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), !=, "some and more and more");
	lattice_lrg_open_room(c.self, PLAIN);
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "some and more and more");
	lrg_text_area_set_text(c.self->pane->entry, "");
	client_down(&c);
	(void)g_unlink(script);
}

/*
 * Something was on its way from one pane when another got the focus: the
 * question is about the one it came from, and so is what "Send anyway" sends.
 */
static void
test_sends_from_its_pane(void)
{
	static const gchar bob[] = "!dm-bob:lattice.demo";
	Client c;
	LatticeLrgPane *asked;
	LatticeLrgPane *other;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-lrgui-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "for-bob.txt", NULL);
	g_autofree gchar *second = g_build_filename(dir, "for-the-hikers.txt", NULL);
	g_autoptr(LatticeTimelineItem) last = NULL;
	guint bobs;
	guint others;
	guint i;

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(path, "bob", -1, NULL));
	g_assert_true(g_file_set_contents(second, "hikers", -1, NULL));
	client_up(&c, "none", "off");
	frames(&c, 1600, 900, 2);
	lattice_lrg_open_room(c.self, PLAIN);
	other = c.self->pane;
	lrg_text_area_set_text(other->entry, "the hikers' own words");
	lattice_lrg_attach_path(c.self->pane, second);
	until_files(&c, 1);
	lattice_lrg_open_beside(c.self, bob, NULL);
	asked = c.self->pane;
	lattice_lrg_attach_path(c.self->pane, path);
	until_files(&c, 1);
	lrg_text_area_set_text(asked->entry, "is this you?");
	bobs = g_list_model_get_n_items(G_LIST_MODEL(asked->timeline));
	others = g_list_model_get_n_items(G_LIST_MODEL(other->timeline));
	lattice_lrg_composer_send(asked);
	lattice_lrg_pane_focus(other);
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	for (i = 0; i < 4000 && lattice_lrg_attach_count(asked) > 0; i++)
	{
		frames(&c, 1600, 900, 1);
		g_usleep(1000);
	}
	frames(&c, 1600, 900, 3);
	g_assert_cmpuint(lattice_lrg_attach_count(asked), ==, 0);
	/* the file with its caption, once; a line for the day may have come with it */
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(asked->timeline)), >, bobs);
	last = g_list_model_get_item(G_LIST_MODEL(asked->timeline), g_list_model_get_n_items(G_LIST_MODEL(asked->timeline)) - 1);
	g_assert_cmpstr(lattice_timeline_item_get_caption(last), ==, "is this you?");
	g_assert_cmpstr(lrg_text_area_get_text(asked->entry), ==, "");
	/* nothing of the other one's went anywhere */
	g_assert_cmpuint(lattice_lrg_attach_count(other), ==, 1);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(other->timeline)), ==, others);
	g_assert_cmpstr(lrg_text_area_get_text(other->entry), ==, "the hikers' own words");
	client_down(&c);
	(void)g_unlink(path);
	(void)g_unlink(second);
	(void)g_rmdir(dir);
}

/* The same for a voice message, and a recording nobody can see any more. */
static void
test_records_in_its_pane(void)
{
	static const gchar tone[] = "audiotestsrc is-live=true";
	static const gchar bob[] = "!dm-bob:lattice.demo";
	Client c;
	LatticeLrgPane *from;
	LatticeLrgPane *other;
	guint before;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	frames(&c, 1600, 900, 2);
	lattice_lrg_open_room(c.self, PLAIN);
	other = c.self->pane;
	lattice_lrg_open_beside(c.self, bob, NULL);
	from = c.self->pane;
	lattice_lrg_voice_record(c.self, tone);
	if (!lattice_lrg_voice_is_recording(from))
	{
		g_test_skip("no Opus encoder in GStreamer here");
		client_down(&c);
		return;
	}
	for (i = 0; i < 700; i++)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	/* another pane has the focus: it goes on, in sight */
	lattice_lrg_pane_focus(other);
	lrg_text_area_set_text(other->entry, "the hikers' own words");
	frames(&c, 1600, 900, 3);
	g_assert_true(drew(&c, "Recording"));
	/* one pane only: nothing says that the microphone is open, so it closes, and what was said is kept */
	frames(&c, 640, 800, 3);
	for (i = 0; i < 3000 && lattice_lrg_voice_is_busy(c.self); i++)
	{
		frames(&c, 640, 800, 1);
		g_usleep(1000);
	}
	g_hash_table_remove_all(c.self->labels);
	frames(&c, 1600, 900, 3);
	g_assert_false(drew(&c, "Recording"));
	g_assert_true(lattice_lrg_voice_is_recording(from));

	before = g_list_model_get_n_items(G_LIST_MODEL(from->timeline));
	lattice_lrg_pane_focus(from);
	for (i = 0; i < 3000 && c.self->page != LRG_PAGE_CONFIRM; i++)
	{
		g_assert_true(lattice_lrg_voice_send(from));
		if (i == 0)
			lattice_lrg_pane_focus(other);
		frames(&c, 1600, 900, 1);
		g_usleep(1000);
	}
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	for (i = 0; i < 4000 && lattice_lrg_voice_is_recording(from); i++)
	{
		frames(&c, 1600, 900, 1);
		g_usleep(1000);
	}
	g_assert_false(lattice_lrg_voice_is_recording(from));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(from->timeline)), >, before);
	g_assert_cmpstr(lrg_text_area_get_text(other->entry), ==, "the hikers' own words");
	/* its entry is back although the other one has the focus */
	frames(&c, 1600, 900, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(from->entry)));
	client_down(&c);
}

/* A pane that closes while a button is held on it, and a split that is refused. */
static void
test_pane_goes_under_the_pointer(void)
{
	Client c;
	g_autofree gchar *layout = NULL;
	g_autofree gchar *after = NULL;
	LatticeLrgView *bar;
	g_autoptr(LrgUIEvent) up = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	frames(&c, 1600, 900, 2);
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_lrg_open_beside(c.self, DEV, NULL);
	frames(&c, 1600, 900, 2);
	bar = g_object_ref(c.self->pane->bar);
	lattice_lrg_pane_close(c.self->pane);
	up = lrg_ui_event_new_mouse_button(LRG_UI_EVENT_MOUSE_BUTTON_UP, 0, 10.0f, 10.0f);
	g_assert_false(lrg_widget_handle_event(LRG_WIDGET(bar), up));
	g_object_unref(bar);

	/* no space: said, and nothing is arranged another way */
	frames(&c, 900, 420, 3);
	layout = lattice_config_get_string(c.config, "ui.tile_layout");
	g_assert_cmpstr(layout, ==, "columns");
	lattice_lrg_open_beside(c.self, DEV, "rows");
	after = lattice_config_get_string(c.config, "ui.tile_layout");
	g_assert_cmpstr(after, ==, layout);
	g_assert_cmpuint(c.self->panes->len, ==, 1);
	client_down(&c);
}

/* Until the call is in that state; frames go on meanwhile. */
static void
until_call(
	Client           *c,
	LatticeCall      *call,
	LatticeCallState  state
){
	guint i;

	for (i = 0; i < 8000 && lattice_call_get_state(call) != state; i++)
	{
		frames(c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_cmpint(lattice_call_get_state(call), ==, state);
	frames(c, 1280, 800, 3);
}

/* A hit of @view, by what it stands for: clicked with a press and a release. */
static gboolean
hit_nth(
	Client         *c,
	LatticeLrgView *view,
	guint           nth
){
	const LatticeLrgHit *hit;

	/* where they are in the size the click is made in */
	frames(c, 1280, 800, 2);
	if (nth >= view->hits->len)
		return FALSE;
	hit = &g_array_index(view->hits, LatticeLrgHit, nth);
	click(c, hit->x + hit->width * 0.5f, hit->y + hit->height * 0.5f, GRL_MOUSE_BUTTON_LEFT);
	return TRUE;
}

/*
 * A call on the demo: joined, in sight from every pane and the rail, the
 * microphone and the camera as asked for, and over when it is hung up or
 * the client goes.
 */
static void
test_call(void)
{
	Client c;
	LatticeCall *call;
	LatticeLrgPane *pane;
	guint buttons;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	lattice_lrg_open_room(c.self, LATTICE_DEMO_CALL_ROOM_ID);
	frames(&c, 1280, 800, 3);
	pane = c.self->pane;
	call = pane->call;
	g_assert_nonnull(call);
	/* others are in it: the strip offers to join, and nothing is on */
	g_assert_true(lattice_call_get_ongoing(call));
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->call_strip)));
	g_assert_false(lattice_lrg_call_is_shown(pane));
	g_assert_null(lattice_app_get_active_call(c.app));
	g_assert_true(hit_nth(&c, pane->call_strip, 1));
	until_call(&c, call, LATTICE_CALL_STATE_CONNECTED);
	g_assert_true(lattice_lrg_call_is_shown(pane));
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->call_view)));
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(pane->timeline_list)));
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(pane->bar)));
	/* a voice call has no camera, and no button for one */
	g_assert_cmpint(lattice_call_get_intent(call), ==, LATTICE_CALL_INTENT_AUDIO);
	g_assert_false(lattice_call_get_camera_enabled(call));
	buttons = pane->call_view->hits->len;
	g_assert_cmpuint(buttons, ==, 5);
	/* the first is the microphone */
	g_assert_false(lattice_call_get_microphone_muted(call));
	g_assert_true(hit_nth(&c, pane->call_view, 0));
	g_assert_true(lattice_call_get_microphone_muted(call));
	g_assert_true(lattice_commands_run(c.self->commands, "mute"));
	g_assert_false(lattice_call_get_microphone_muted(call));
	/* sizes of every kind */
	frames(&c, 1600, 900, 2);
	frames(&c, 640, 420, 2);
	frames(&c, 320, 240, 2);
	frames(&c, 1280, 800, 3);

	/* the transcript beside it: the strip says where one is */
	g_assert_true(hit_nth(&c, pane->call_view, 3));
	frames(&c, 1280, 800, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->timeline_list)));
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->call_strip)));
	/* so do another room, the dashboard, and a second pane */
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->call_strip)));
	lattice_lrg_open_beside(c.self, DEV, NULL);
	frames(&c, 1600, 900, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->pane->call_strip)));
	lattice_lrg_pane_close(c.self->pane);
	lattice_lrg_open_room(c.self, NULL);
	frames(&c, 1280, 800, 2);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(pane->call_strip)));
	g_assert_true(lattice_call_get_joined(call));

	/* under the lock: that there is one and the way out of it, no name */
	lock_it(&c);
	g_hash_table_remove_all(c.self->labels);
	frames(&c, 1280, 800, 3);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));
	g_assert_true(drew(&c, "You are in a call"));
	g_assert_false(drew(&c, "Design sync"));
	g_assert_cmpuint(c.self->call_card->hits->len, ==, 2);
	g_assert_true(hit_nth(&c, c.self->call_card, 0));
	until_call(&c, call, LATTICE_CALL_STATE_ENDED);
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));
	/* nor can one be begun there */
	lattice_lrg_call_join(c.self, call, LATTICE_CALL_INTENT_AUDIO, FALSE);
	g_assert_false(lattice_call_get_joined(call));
	client_down(&c);
}

/* Video: the camera only when asked for, and the client that goes hangs up. */
static void
test_call_video(void)
{
	Client c;
	g_autoptr(LatticeCall) call = NULL;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, LATTICE_DEMO_CALL_ROOM_ID);
	g_assert_true(lattice_commands_run(c.self->commands, "video-call"));
	call = g_object_ref(c.self->pane->call);
	until_call(&c, call, LATTICE_CALL_STATE_CONNECTED);
	g_assert_cmpint(lattice_call_get_intent(call), ==, LATTICE_CALL_INTENT_VIDEO);
	/* asked for with the call itself */
	g_assert_true(lattice_call_get_camera_enabled(call));
	g_assert_cmpuint(c.self->pane->call_view->hits->len, ==, 6);
	g_assert_true(lattice_commands_run(c.self->commands, "camera"));
	g_assert_false(lattice_call_get_camera_enabled(call));
	g_assert_true(hit_nth(&c, c.self->pane->call_view, 1));
	g_assert_true(lattice_call_get_camera_enabled(call));
	g_assert_nonnull(strstr(c.self->status, "Your camera is on"));
	/* the demo's screen is a pattern: no desktop is asked */
	g_assert_true(lattice_commands_run(c.self->commands, "share-screen"));
	{
		guint i;

		for (i = 0; i < 4000 && !lattice_call_get_screen_sharing(call); i++)
		{
			frames(&c, 1280, 800, 1);
			g_usleep(1000);
		}
	}
	g_assert_true(lattice_call_get_screen_sharing(call));
	frames(&c, 1280, 800, 3);
	frames(&c, 500, 300, 3);
	/* devices: each has a row, and closing the page lets go of the lists */
	g_assert_true(hit_nth(&c, c.self->pane->call_view, 3));
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "call-devices");
	frames(&c, 1280, 800, 3);
	lattice_lrg_close_forms(c.self);
	client_down(&c);
	g_assert_false(lattice_call_get_joined(call));
}

/* The tray, a large video, a small rail: a call is told of, or it ends. */
static void
test_call_hidden(void)
{
	Client c;
	LatticeCall *call;
	GListModel *list;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, LATTICE_DEMO_CALL_ROOM_ID);
	call = c.self->pane->call;
	g_assert_true(lattice_commands_run(c.self->commands, "voice-call"));
	until_call(&c, call, LATTICE_CALL_STATE_CONNECTED);
	/* every button is in the pane, however narrow */
	frames(&c, 300, 500, 3);
	for (i = 0; i < c.self->pane->call_view->hits->len; i++)
	{
		const LatticeLrgHit *hit = &g_array_index(c.self->pane->call_view->hits, LatticeLrgHit, i);
		gfloat x = lrg_widget_get_world_x(LRG_WIDGET(c.self->pane->call_view));

		g_assert_cmpfloat(hit->x, >=, x);
		g_assert_cmpfloat(hit->x + hit->width, <=, x + lrg_widget_get_width(LRG_WIDGET(c.self->pane->call_view)));
	}
	frames(&c, 1280, 800, 3);
	g_assert_false(lattice_lrg_call_card_is_shown(c.self));

	/* a video as large as the window: the card is over it, and going back takes the video away */
	lattice_lrg_open_room(c.self, "!dm-alice:lattice.demo");
	list = G_LIST_MODEL(c.self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list) && !lattice_lrg_theatre_is_open(c.self); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i);
		LatticeLrgHit hit = { 0 };

		hit.id = LATTICE_LRG_HIT_FILM_LARGE;
		(void)lattice_lrg_video_clicked(c.self, item, &hit);
	}
	g_assert_true(lattice_lrg_theatre_is_open(c.self));
	frames(&c, 1280, 800, 3);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));
	g_assert_true(lattice_commands_run(c.self->commands, "return-to-call"));
	g_assert_false(lattice_lrg_theatre_is_open(c.self));
	g_assert_true(lattice_lrg_call_is_shown(c.self->pane));

	/* into the tray with nobody to tell of it (no notification service here): it ends */
	lattice_lrg_hidden_changed(c.self, TRUE);
	until_call(&c, call, LATTICE_CALL_STATE_ENDED);
	g_assert_null(c.self->call_told);
	lattice_lrg_hidden_changed(c.self, FALSE);
	client_down(&c);
}

/* Somebody rings: the card, whatever is open; answered, declined, or given up on. */
static void
test_call_rings(void)
{
	static const gchar alice[] = "!dm-alice:lattice.demo";
	Client c;
	LatticeCall *call;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_app_demo_ring(c.app, alice);
	call = lattice_app_get_call(c.app, alice);
	g_assert_true(c.self->incoming_call == call);
	frames(&c, 1280, 800, 3);
	g_assert_true(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));
	g_assert_true(drew(&c, "Alice Chen"));
	/* above a page that opens meanwhile */
	(void)lattice_commands_run(c.self->commands, "preferences");
	lattice_lrg_ask(c.self, "A question?", "Under the card.", "Yes", NULL, NULL);
	frames(&c, 1280, 800, 3);
	{
		LrgContainer *shell = LRG_CONTAINER(c.self->shell);

		g_assert_true(lrg_container_get_child(shell, lrg_container_get_child_count(shell) - 1) == LRG_WIDGET(c.self->call_card));
	}
	press(&c, "ESC");
	lattice_lrg_close_forms(c.self);
	/* declined: over, and nothing was opened */
	frames(&c, 1280, 800, 2);
	g_assert_true(hit_nth(&c, c.self->call_card, 1));
	g_assert_null(c.self->incoming_call);
	g_assert_false(lattice_call_get_joined(call));
	g_assert_cmpstr(c.self->pane->room_id, ==, PLAIN);
	frames(&c, 1280, 800, 2);
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));

	/* answered by command: its room, and the call in it */
	lattice_app_demo_ring(c.app, alice);
	g_assert_true(lattice_commands_run(c.self->commands, "answer-call"));
	until_call(&c, call, LATTICE_CALL_STATE_CONNECTED);
	g_assert_cmpstr(c.self->pane->room_id, ==, alice);
	g_assert_true(lattice_lrg_call_is_shown(c.self->pane));
	/* answering turns no camera on by itself */
	g_assert_false(lattice_config_get_boolean(c.config, "calls.default_camera_on"));
	g_assert_false(lattice_call_get_camera_enabled(call));
	g_assert_true(lattice_commands_run(c.self->commands, "hang-up"));
	until_call(&c, call, LATTICE_CALL_STATE_ENDED);
	g_assert_true(lattice_commands_run(c.self->commands, "answer-call"));
	g_assert_false(lattice_call_get_joined(call));

	/* under the lock nobody is named */
	lattice_app_demo_ring(c.app, alice);
	lock_it(&c);
	frames(&c, 1280, 800, 2);
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(c.self->call_card)));
	client_down(&c);
}

/* The room's first game of @kind. */
static LatticeGame *
game_of(
	Client          *c,
	LatticeGameKind  kind
){
	GListModel *list = G_LIST_MODEL(c->self->pane->timeline);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i);
		LatticeGame *game = lattice_timeline_item_get_game(item);

		if (game != NULL && lattice_game_get_kind(game) == kind)
			return game;
	}
	g_assert_not_reached();
}

/* Until something was done in @game: what is sent comes back in a moment. */
static void
until_actions(
	Client      *c,
	LatticeGame *game,
	guint        before
){
	guint i;

	for (i = 0; i < 4000 && lattice_game_get_n_actions(game) <= before; i++)
	{
		frames(c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_cmpuint(lattice_game_get_n_actions(game), >, before);
}

/* Games: played by keys and by clicks, what is not allowed said, giving up asked about. */
static void
test_games(void)
{
	Client c;
	LatticeGame *game;
	LatticeLrgForm *form;
	guint before;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "balanced");
	lattice_lrg_open_room(c.self, LATTICE_DEMO_GAMES_ROOM_ID);
	frames(&c, 1280, 800, 3);
	g_assert_true(drew(&c, "Chess: Alice Chen vs You"));

	/* chess: black's king's pawn is one step from where the keys begin */
	game = game_of(&c, LATTICE_GAME_KIND_CHESS);
	g_assert_true(lattice_game_is_own_turn(game));
	before = lattice_game_get_n_actions(game);
	lattice_lrg_open_game(c.self, game, LATTICE_DEMO_GAMES_ROOM_ID);
	form = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(form->funcs->name, ==, "game");
	frames(&c, 1280, 800, 3);
	/* Enter on a page that just opened chooses no button */
	press(&c, "RET");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	press(&c, "RET");
	press(&c, "Up");
	press(&c, "RET");
	until_actions(&c, game, before);
	/* under the board are the buttons; giving up is asked about, and no is no */
	for (i = 0; i < 9; i++)
		press(&c, "Down");
	press(&c, "RET");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "ESC");
	until_page(&c, LRG_PAGE_NONE, 0);
	g_assert_cmpint(lattice_game_get_status(game), ==, LATTICE_GAME_STATUS_PLAYING);
	press(&c, "Up");
	press(&c, "Up");
	frames(&c, 500, 320, 3);
	lattice_lrg_close_forms(c.self);

	/* Battleship: a shot by a click on the other's sea */
	game = game_of(&c, LATTICE_GAME_KIND_BATTLESHIP);
	for (i = 0; i < 8000 && (!lattice_game_is_own_turn(game) || lattice_game_get_busy(game)); i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_true(lattice_game_is_own_turn(game));
	before = lattice_game_get_n_actions(game);
	lattice_lrg_open_game(c.self, game, LATTICE_DEMO_GAMES_ROOM_ID);
	form = lattice_lrg_form_top(c.self);
	frames(&c, 1280, 800, 3);
	g_assert_true(drew(&c, "Bob Martin's sea (5 afloat)"));
	{
		LatticeLrgView *view = c.self->form_view;

		for (i = 0; i < view->hits->len; i++)
		{
			const LatticeLrgHit *hit = &g_array_index(view->hits, LatticeLrgHit, i);

			if (hit->id == LATTICE_LRG_FORM_HIT + 44)
			{
				click(&c, hit->x + 4.0f, hit->y + 4.0f, GRL_MOUSE_BUTTON_LEFT);
				break;
			}
		}
	}
	until_actions(&c, game, before);
	lattice_lrg_close_forms(c.self);

	/* cards: the buttons are what the library allows now */
	game = game_of(&c, LATTICE_GAME_KIND_POKER);
	for (i = 0; i < 4000 && lattice_game_cards_get_actions(game) == LATTICE_CARD_ACTION_NONE; i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	lattice_lrg_open_game(c.self, game, LATTICE_DEMO_GAMES_ROOM_ID);
	form = lattice_lrg_form_top(c.self);
	frames(&c, 1280, 800, 3);
	g_assert_cmpint(lattice_lrg_form_find(form->rows, "fold") != NULL, ==,
	                (lattice_game_cards_get_actions(game) & LATTICE_CARD_ACTION_FOLD) != 0);
	g_assert_null(lattice_lrg_form_find(form->rows, "hit"));
	before = lattice_game_get_n_actions(game);
	(void)form_row(&c, "fold");
	press(&c, "RET");
	until_actions(&c, game, before);
	/* the lock closes the page */
	lock_it(&c);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	client_down(&c);
}

/* A new game: with somebody who is no user the reason is said, else it is in the room. */
static void
test_new_game(void)
{
	Client c;
	GListModel *list;
	LatticeLrgForm *form;
	guint before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, LATTICE_DEMO_GAMES_ROOM_ID);
	list = G_LIST_MODEL(c.self->pane->timeline);
	before = g_list_model_get_n_items(list);
	g_assert_true(lattice_commands_run(c.self->commands, "new-game"));
	form = lattice_lrg_form_top(c.self);
	form_type(&c, "who", "nobody");
	(void)form_row(&c, "start");
	press(&c, "RET");
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_assert_nonnull(form->note);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, before);
	form_type(&c, "who", "@alice:lattice.demo");
	(void)form_row(&c, "start");
	press(&c, "RET");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpuint(g_list_model_get_n_items(list), >, before);
	client_down(&c);
}

/* Until @item's video says @word of itself. */
static void
until_film(
	Client              *c,
	LatticeTimelineItem *item,
	const gchar         *word
){
	guint i;

	for (i = 0; i < 10000; i++)
	{
		g_autofree gchar *now = lattice_lrg_video_describe(c->self, item);

		if (now != NULL && strstr(now, word) != NULL)
			return;
		frames(c, 1280, 800, 1);
		g_usleep(1000);
	}
	{
		g_autofree gchar *now = lattice_lrg_video_describe(c->self, item);

		g_error("the video is never \"%s\" but \"%s\"", word, now);
	}
}

/* A press on what the row of the video has as @id. */
static gboolean
film_click(
	Client              *c,
	LatticeTimelineItem *item,
	gint                 id
){
	LatticeLrgHit hit = { 0 };

	hit.id = id;
	return lattice_lrg_video_clicked(c->self, item, &hit);
}

/*
 * A video file: fetched when Play is pressed and not before, plays, pauses
 * when it is not on screen, large with keys of its own, and nothing of it
 * is kept after the stop or behind the lock.
 */
static void
test_video(void)
{
	Client c;
	GListModel *list;
	g_autoptr(LatticeTimelineItem) item = NULL;
	g_autofree gchar *state = NULL;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, "!dm-alice:lattice.demo");
	list = G_LIST_MODEL(c.self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_clear_object(&item);
		item = g_list_model_get_item(list, i);
		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
			break;
	}
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_VIDEO);
	frames(&c, 1280, 800, 5);
	state = lattice_lrg_video_describe(c.self, item);
	g_assert_cmpstr(state, ==, "idle");

	/* large from the start: it is on screen wherever the row is */
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_LARGE));
	g_assert_true(lattice_lrg_theatre_is_open(c.self));
	press(&c, "SPC");
	until_film(&c, item, "playing picture bytes");
	frames(&c, 1280, 800, 3);
	frames(&c, 400, 240, 3);
	press(&c, "Left");
	press(&c, "m");
	press(&c, "Up");
	press(&c, "SPC");
	until_film(&c, item, "paused");
	press(&c, "SPC");
	until_film(&c, item, "playing");
	/* no key of its reaches the room */
	press(&c, "x");
	g_assert_cmpstr(lrg_text_area_get_text(c.self->pane->entry), ==, "");
	press(&c, "ESC");
	g_assert_false(lattice_lrg_theatre_is_open(c.self));
	/* another room: nobody sees it, so it does not go on */
	lattice_lrg_open_room(c.self, PLAIN);
	until_film(&c, item, "paused");
	/* stopped: the decrypted file is let go of */
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_STOP));
	g_free(state);
	state = lattice_lrg_video_describe(c.self, item);
	g_assert_cmpstr(state, ==, "idle");

	/* the lock stops it, wherever it was */
	lattice_lrg_open_room(c.self, "!dm-alice:lattice.demo");
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_PLAY));
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_LARGE));
	until_film(&c, item, "playing");
	lock_it(&c);
	g_assert_false(lattice_lrg_theatre_is_open(c.self));
	/* nor does one begin there */
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_PLAY));
	g_free(state);
	state = lattice_lrg_video_describe(c.self, item);
	g_assert_cmpstr(state, ==, "idle");
	client_down(&c);
}

/* A link: only of the sites that are asked for, looked up on Play, another quality in the same place. */
static void
test_video_link(void)
{
	Client c;
	GListModel *list;
	g_autoptr(LatticeTimelineItem) item = NULL;
	guint i;
	guint found = 0;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	/* nothing is asked of anybody before Play */
	g_assert_true(lattice_config_set_string(c.config, "media.video.thumbnails", "never", NULL));
	lattice_lrg_open_room(c.self, PLAIN);
	list = G_LIST_MODEL(c.self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) one = g_list_model_get_item(list, i);

		if (lattice_lrg_video_height(c.self, one, 300.0f) > 0.0f)
		{
			found++;
			g_set_object(&item, one);
		}
	}
	g_assert_cmpuint(found, ==, 1);
	frames(&c, 1280, 800, 5);
	{
		g_autofree gchar *state = lattice_lrg_video_describe(c.self, item);

		g_assert_cmpstr(state, ==, "idle");
	}
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_PLAY));
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_LARGE));
	until_film(&c, item, "playing picture");
	g_assert_true(film_click(&c, item, LATTICE_LRG_HIT_FILM_QUALITY));
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "video-quality");
	press(&c, "Down");
	press(&c, "RET");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	until_film(&c, item, "playing picture");
	/* the client goes while it plays */
	client_down(&c);
}

static GBytes *scanned;

static void
on_test_scanned(
	LatticeLrgForm *form,
	GBytes         *payload
){
	(void)form;
	g_clear_pointer(&scanned, g_bytes_unref);
	scanned = g_bytes_ref(payload);
}

/* A picture of @login's code, as a camera would see it: dark on light, with a margin. */
static gchar *
picture_of_code(
	LatticeQrLogin *login
){
	guint side = 0;
	g_autoptr(GBytes) modules = lattice_qr_login_get_qr_modules(login, &side);
	g_autoptr(GdkPixbuf) picture = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, 640, 480);
	const guint8 *module = g_bytes_get_data(modules, NULL);
	gchar *path = g_build_filename(g_get_tmp_dir(), "lattice-lrg-code.png", NULL);
	guint cell = 400 / side;
	guint i;
	guint x;
	guint y;

	gdk_pixbuf_fill(picture, 0xffffffff);
	for (i = 0; i < side * side; i++)
		if (module[i] != 0)
			for (y = 0; y < cell; y++)
				for (x = 0; x < cell; x++)
					memset(gdk_pixbuf_get_pixels(picture) + (40 + (i / side) * cell + y) * (guint)gdk_pixbuf_get_rowstride(picture) +
					       (120 + (i % side) * cell + x) * 3, 0, 3);
	g_assert_true(gdk_pixbuf_save(picture, path, "png", NULL, NULL));
	return path;
}

/* The camera's page, with a generated picture for one: shown, read, and closed with the page and the lock. */
static void
test_scan(void)
{
	Client c;
	LatticeLrgForm *about;
	g_autoptr(LatticeQrLogin) login = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *source = NULL;
	guint i;

	if (no_font())
		return;
	if (!lattice_lrg_scan_is_available())
	{
		g_test_skip("no camera or no zbar in this build");
		return;
	}
	client_up(&c, "none", "off");
	lattice_lrg_open_preferences(c.self, NULL);
	about = lattice_lrg_form_top(c.self);
	/* nothing in it: it is shown until it is closed */
	lattice_lrg_open_scan(about, "videotestsrc is-live=true", on_test_scanned);
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "scan");
	for (i = 0; i < 400; i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_null(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "why"));
	g_assert_null(scanned);
	press(&c, "ESC");
	g_assert_true(lattice_lrg_form_top(c.self) == about);
	/* no such camera: the reason, and the page stays to be read */
	lattice_lrg_open_scan(about, "no-such-camera", on_test_scanned);
	until_row(&c, "why");
	press(&c, "ESC");

	/* a code: what it holds goes to the page that asked */
	login = lattice_qr_login_new_demo(FALSE);
	lattice_qr_login_start_async(login, NULL, NULL, NULL, NULL);
	for (i = 0; i < 2000 && lattice_qr_login_get_state(login) != LATTICE_QR_LOGIN_STATE_SHOWING; i++)
	{
		frames(&c, 1280, 800, 1);
		g_usleep(1000);
	}
	g_assert_cmpint(lattice_qr_login_get_state(login), ==, LATTICE_QR_LOGIN_STATE_SHOWING);
	{
		path = picture_of_code(login);
		source = g_strdup_printf("filesrc location=%s ! pngdec ! imagefreeze is-live=true", path);
		lattice_lrg_open_scan(about, source, on_test_scanned);
		for (i = 0; i < 8000 && scanned == NULL; i++)
		{
			frames(&c, 1280, 800, 1);
			g_usleep(1000);
		}
		g_assert_nonnull(scanned);
		g_assert_true(lattice_lrg_form_top(c.self) == about);
		g_clear_pointer(&scanned, g_bytes_unref);
		(void)g_unlink(path);
	}
	/* the lock closes the camera */
	lattice_lrg_open_scan(about, "videotestsrc is-live=true", on_test_scanned);
	frames(&c, 1280, 800, 3);
	lock_it(&c);
	g_assert_false(lattice_lrg_form_is_open(c.self));
	client_down(&c);
	g_assert_null(scanned);
}

/* The left button held from one place to the other, a bit at a time. */
static void
drag(
	Client *c,
	gfloat  x,
	gfloat  y,
	gfloat  to_x,
	gfloat  to_y,
	gboolean let_go
){
	LrgCanvasInput input;
	guint mask = LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT);
	guint i;

	for (i = 0; i <= 8; i++)
	{
		if (i == 8 && !let_go)
			break;
		lrg_canvas_input_init(&input);
		input.pointer_x = i < 2 ? x : x + (to_x - x) * (gfloat)MIN(i - 1, 5) / 5.0f;
		input.pointer_y = i < 2 ? y : y + (to_y - y) * (gfloat)MIN(i - 1, 5) / 5.0f;
		input.buttons_pressed = i == 1 ? mask : 0;
		input.buttons_down = i > 0 && i < 8 ? mask : 0;
		input.buttons_released = i == 8 ? mask : 0;
		c->self->pointer_x = input.pointer_x;
		c->self->pointer_y = input.pointer_y;
		lrg_canvas_process_input(c->self->canvas, &input);
		frames(c, 1280, 800, 1);
	}
	frames(c, 1280, 800, 2);
}

/* The pointer rests at a place until what is there is said, or not. */
static const gchar *
rest(
	Client *c,
	gfloat  x,
	gfloat  y
){
	LrgCanvasInput input;
	guint i;

	for (i = 0; i < 2; i++)
	{
		lrg_canvas_input_init(&input);
		input.pointer_x = x;
		input.pointer_y = y;
		lrg_canvas_process_input(c->self->canvas, &input);
		frames(c, 1280, 800, 2);
	}
	return c->self->tip;
}

/* The room list's row of a room, or of a group's heading. */
static LrgWidget *
side_row(
	Client      *c,
	const gchar *room_id,
	const gchar *group
){
	GListModel *list = lrg_flow_list_get_model(c->self->room_list);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeLrgSidebarEntry) entry = g_list_model_get_item(list, i);
		LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(entry);

		if (room_id != NULL ? room != NULL && g_strcmp0(lattice_room_list_item_get_room_id(room), room_id) == 0
		    : room == NULL && g_strcmp0(lattice_lrg_sidebar_entry_get_group(entry), group) == 0)
		{
			lrg_flow_list_scroll_to(c->self->room_list, i, 0.5f, FALSE);
			frames(c, 1280, 800, 2);
			return lrg_flow_list_get_row(c->self->room_list, i);
		}
	}
	return NULL;
}

/* The room list's edge and the dividers go with the pointer, no further than
 * leaves room, are kept, and go back with a second press. */
static void
test_drag_edges(void)
{
	Client c;
	LatticeLrgBackend *self;
	LrgWidget *side;
	LrgWidget *one;
	LrgWidget *two;
	gfloat edge;
	gfloat before;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	side = LRG_WIDGET(self->side);
	edge = lrg_widget_get_world_x(side) + lrg_widget_get_width(side) + self->look_gap * 0.5f;
	/* a press alone chooses nothing */
	click(&c, edge, 400.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_cmpint(lattice_config_get_int(c.config, "ui.sidebar_width"), ==, 0);
	self->edge_pressed = 0;
	drag(&c, edge, 400.0f, edge + 80.0f, 420.0f, TRUE);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(side), 376.0f, 1.5f);
	g_assert_cmpint(lattice_config_get_int(c.config, "ui.sidebar_width"), ==, (gint64)lrg_widget_get_width(side));
	edge += 80.0f;
	/* not to nothing, not over the conversation */
	drag(&c, edge, 400.0f, 5.0f, 400.0f, TRUE);
	g_assert_cmpfloat(lrg_widget_get_width(side), >=, 200.0f);
	edge = lrg_widget_get_world_x(side) + lrg_widget_get_width(side) + self->look_gap * 0.5f;
	drag(&c, edge, 400.0f, 1270.0f, 400.0f, TRUE);
	g_assert_cmpfloat(lrg_widget_get_width(side), <=, 640.0f);
	edge = lrg_widget_get_world_x(side) + lrg_widget_get_width(side) + self->look_gap * 0.5f;
	click(&c, edge, 400.0f, GRL_MOUSE_BUTTON_LEFT);
	click(&c, edge, 400.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_cmpint(lattice_config_get_int(c.config, "ui.sidebar_width"), ==, 0);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(side), 296.0f, 0.5f);

	/* two panes */
	lattice_lrg_open_beside(self, PLAIN, "columns");
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(self->panes->len, ==, 2);
	one = LRG_WIDGET(((LatticeLrgPane *)g_ptr_array_index(self->panes, 0))->chat);
	two = LRG_WIDGET(((LatticeLrgPane *)g_ptr_array_index(self->panes, 1))->chat);
	before = lrg_widget_get_width(one);
	edge = lrg_widget_get_world_x(one) + before + self->look_gap * 0.5f;
	drag(&c, edge, 400.0f, edge - 60.0f, 400.0f, TRUE);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(one), before - 60.0f, 2.0f);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(two), before + 60.0f, 2.0f);
	edge -= 60.0f;
	drag(&c, edge, 400.0f, 0.0f, 400.0f, TRUE);
	g_assert_cmpfloat(lrg_widget_get_width(one), >=, LATTICE_LRG_PANE_MIN_WIDTH - 1.0);
	edge = lrg_widget_get_world_x(one) + lrg_widget_get_width(one) + self->look_gap * 0.5f;
	click(&c, edge, 400.0f, GRL_MOUSE_BUTTON_LEFT);
	click(&c, edge, 400.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(one), before, 1.5f);

	/* a page over it has the pointer */
	lattice_lrg_open_preferences(self, NULL);
	frames(&c, 1280, 800, 2);
	drag(&c, edge, 400.0f, edge - 60.0f, 400.0f, TRUE);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_width(one), before, 1.5f);
	client_down(&c);
}

/* A room goes to the group it is dropped on; not by a click, not past the lock. */
static void
test_drag_room(void)
{
	Client c;
	LatticeLrgBackend *self;
	LrgWidget *row;
	LrgWidget *heading;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *group = NULL;
	gfloat x;
	gfloat y;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	group = lattice_app_add_room_group(c.app, "Projects", &error);
	if (group == NULL)
	{
		g_test_skip(error->message);
		client_down(&c);
		return;
	}
	frames(&c, 1280, 800, 3);
	heading = side_row(&c, NULL, group);
	row = side_row(&c, DEV, NULL);
	g_assert_nonnull(row);
	x = lrg_widget_get_world_x(row) + 120.0f;
	y = lrg_widget_get_world_y(row) + 20.0f;

	/* a hand that trembles still opens the room */
	drag(&c, x, y, x + 3.0f, y + 2.0f, TRUE);
	g_assert_cmpstr(self->pane->room_id, ==, DEV);

	/* on its way: said, and forgotten by the lock */
	row = side_row(&c, DEV, NULL);
	y = lrg_widget_get_world_y(row) + 20.0f;
	drag(&c, x, y, x + 200.0f, y + 60.0f, FALSE);
	g_assert_cmpint(self->dragging, ==, LATTICE_LRG_DRAG_ROOM);
	g_assert_nonnull(self->drag_name);
	lock_it(&c);
	g_assert_cmpint(self->dragging, ==, LATTICE_LRG_DRAG_NOTHING);
	g_assert_null(self->drag_name);
	client_down(&c);

	/* an empty group shows no heading everywhere: only when it does */
	client_up(&c, "none", "off");
	self = c.self;
	g_clear_pointer(&group, g_free);
	group = lattice_app_add_room_group(c.app, "Projects", NULL);
	g_assert_true(lattice_app_set_room_group(c.app, PLAIN, group, NULL));
	lattice_lrg_open_room(self, ALICE);
	frames(&c, 1280, 800, 3);
	/* both on the screen, or this proves nothing */
	row = side_row(&c, DEV, NULL);
	heading = NULL;
	{
		GListModel *list = lrg_flow_list_get_model(self->room_list);
		guint i;

		for (i = 0; i < g_list_model_get_n_items(list); i++)
		{
			g_autoptr(LatticeLrgSidebarEntry) entry = g_list_model_get_item(list, i);

			if (lattice_lrg_sidebar_entry_get_room(entry) == NULL &&
			    g_strcmp0(lattice_lrg_sidebar_entry_get_group(entry), group) == 0)
				heading = lrg_flow_list_get_row(self->room_list, i);
		}
	}
	g_assert_nonnull(heading);
	g_assert_true(lrg_widget_get_visible(heading) && lrg_widget_get_visible(row));
	g_assert_cmpstr(lattice_room_list_model_get_group_id(self->rooms, DEV), !=, group);
	drag(&c, lrg_widget_get_world_x(row) + 100.0f, lrg_widget_get_world_y(row) + 20.0f, lrg_widget_get_world_x(heading) + 80.0f,
	     lrg_widget_get_world_y(heading) + 12.0f, TRUE);
	g_assert_cmpstr(lattice_room_list_model_get_group_id(self->rooms, DEV), ==, group);
	/* it was not opened by that */
	g_assert_cmpstr(self->pane->room_id, !=, DEV);
	client_down(&c);
}

/* Names of icons, who somebody is, why a message is not to be trusted; not over the lock. */
static void
test_tips(void)
{
	Client c;
	LatticeLrgBackend *self;
	const LatticeLrgHit *hit;
	guint i;
	gboolean found = FALSE;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	/* the bar's buttons: each says what it is */
	for (i = 0; i < self->pane->bar->hits->len; i++)
	{
		hit = &g_array_index(self->pane->bar->hits, LatticeLrgHit, i);
		if (g_strcmp0(rest(&c, hit->x + hit->width * 0.5f, hit->y + hit->height * 0.5f), "Emoji") == 0)
			found = TRUE;
	}
	g_assert_true(found);
	g_assert_null(rest(&c, 700.0f, 799.0f));
	/* said once the pointer has rested, not in passing */
	hit = &g_array_index(self->pane->bar->hits, LatticeLrgHit, 0);
	g_assert_nonnull(rest(&c, hit->x + hit->width * 0.5f, hit->y + hit->height * 0.5f));
	g_assert_false(self->tip_shown);
	self->tip_since -= 2 * G_USEC_PER_SEC;
	frames(&c, 1280, 800, 1);
	g_assert_true(self->tip_shown);
	lock_it(&c);
	/* whoever still wants to say something */
	self->tip = g_strdup("a room's name");
	self->tip_next = g_strdup("a room's name");
	self->tip_shown = FALSE;
	frames(&c, 1280, 800, 1);
	g_assert_false(self->tip_shown);
	g_assert_null(self->tip);
	client_down(&c);
}

/* "/me", a message that cannot be read, an identity that changed, a warning in the middle of a run. */
static void
test_message_details(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeTimelineItem *item;
	LatticeLrgView *row;
	GListModel *list;
	guint doubts = 0;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_EMOTE);
	g_assert_nonnull(item);
	row = row_of(&c, lattice_timeline_item_get_event_id(item));
	g_assert_true(g_str_has_prefix(lattice_lrg_timeline_row_text(row), "* Carol "));
	g_assert_true(g_str_has_suffix(lattice_lrg_timeline_row_text(row), lattice_timeline_item_get_body(item)));

	/* every doubted message has its words, the first of a run or not */
	list = G_LIST_MODEL(self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) one = g_list_model_get_item(list, i);

		if (lattice_lrg_row_doubt(one) == NULL)
			continue;
		row = row_of(&c, lattice_timeline_item_get_event_id(one));
		(void)rest(&c, lrg_widget_get_world_x(LRG_WIDGET(row)) + 40.0f, lrg_widget_get_world_y(LRG_WIDGET(row)) + 4.0f);
		{
			gfloat x;
			gfloat bottom = lrg_widget_get_world_y(LRG_WIDGET(row)) + lrg_widget_get_height(LRG_WIDGET(row));
			gboolean said = FALSE;
			gfloat y;

			for (y = bottom - 4.0f; !said && y > bottom - 90.0f; y -= 8.0f)
				for (x = 60.0f; !said && x < lrg_widget_get_width(LRG_WIDGET(row)); x += 40.0f)
					said = g_strcmp0(rest(&c, lrg_widget_get_world_x(LRG_WIDGET(row)) + x, y),
					                 lattice_verification_describe(lattice_timeline_item_get_verification(one))) == 0;
			g_assert_true(said);
		}
		doubts++;
	}
	g_assert_cmpuint(doubts, >, 0);

	lattice_lrg_open_room(self, "!dm-bob:lattice.demo");
	frames(&c, 1280, 800, 3);
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE);
	row = row_of(&c, lattice_timeline_item_get_event_id(item));
	if (lattice_timeline_item_get_verification_detail(item) != NULL)
		g_assert_nonnull(strstr(lattice_lrg_timeline_row_text(row), lattice_timeline_item_get_verification_detail(item)));
	item = first_of(&c, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING);
	g_assert_nonnull(item);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) one = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), i);

		if (one != item)
			continue;
		lrg_flow_list_scroll_to(self->pane->timeline_list, i, 0.5f, FALSE);
		frames(&c, 1280, 800, 3);
		row = LATTICE_LRG_VIEW(lrg_flow_list_get_row(self->pane->timeline_list, i));
	}
	g_assert_cmpstr(lattice_lrg_timeline_row_text(row), ==, lattice_timeline_item_get_body(item));
	g_assert_cmpuint(row->hits->len, ==, 2);
	/* Verify: their sessions */
	click(&c, g_array_index(row->hits, LatticeLrgHit, 0).x + 10.0f, g_array_index(row->hits, LatticeLrgHit, 0).y + 10.0f,
	      GRL_MOUSE_BUTTON_LEFT);
	g_assert_true(lattice_lrg_form_is_open(self) || lattice_minibuffer_get_message(self->minibuffer) != NULL);
	client_down(&c);
}

/* Lines without bubbles, a column of its own width, a size of the user's. */
static void
test_reading_settings(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeLrgView *row;
	gfloat tall;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	row = row_of(&c, "$dev-06");
	tall = lrg_widget_get_height(LRG_WIDGET(row));
	g_assert_true(lattice_config_set_boolean(c.config, "ui.compact", TRUE, NULL));
	frames(&c, 1280, 800, 3);
	row = row_of(&c, "$dev-06");
	g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(row)), <, tall);
	g_assert_true(lattice_config_set_boolean(c.config, "ui.compact", FALSE, NULL));
	g_assert_true(lattice_config_set_string(c.config, "ui.font", "Inter 22", NULL));
	frames(&c, 1280, 800, 3);
	row = row_of(&c, "$dev-06");
	g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(row)), >, tall);
	/* the entry too, at once */
	g_assert_cmpfloat_with_epsilon(lrg_text_layout_get_font_size(lrg_text_area_get_layout(self->pane->entry)), 22.0f * 4.0f / 3.0f, 0.01f);
	g_assert_true(lattice_config_set_string(c.config, "ui.font", "", NULL));
	frames(&c, 1280, 800, 3);
	g_assert_cmpfloat_with_epsilon(lrg_text_layout_get_font_size(lrg_text_area_get_layout(self->pane->entry)), LATTICE_LRG_TEXT_SIZE, 0.01f);
	/* a column in the middle: nothing of a message left or right of it */
	g_assert_true(lattice_config_set_int(c.config, "ui.chat_width", 400, NULL));
	frames(&c, 1280, 800, 3);
	{
		LrgWidget *list = LRG_WIDGET(self->pane->timeline_list);
		gfloat middle = lrg_widget_get_world_x(list) + lrg_widget_get_width(list) * 0.5f;
		guint seen = 0;
		guint i;
		guint k;

		for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)); i++)
		{
			LrgWidget *widget = lrg_flow_list_get_row(self->pane->timeline_list, i);

			row = widget != NULL && lrg_widget_get_visible(widget) ? LATTICE_LRG_VIEW(widget) : NULL;
			for (k = 0; row != NULL && k < row->hits->len; k++)
			{
				const LatticeLrgHit *hit = &g_array_index(row->hits, LatticeLrgHit, k);

				g_assert_cmpfloat(hit->x, >=, middle - 201.0f);
				g_assert_cmpfloat(hit->x + hit->width, <=, middle + 201.0f);
				seen++;
			}
		}
		g_assert_cmpuint(seen, >, 0);
	}
	client_down(&c);
}

/* "+": what else can go into a conversation, sent to the one it was opened in. */
static void
test_add(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeLrgForm *form;
	LatticeTimelineItem *item;
	guint n;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, NULL);
	(void)lattice_commands_run(c.self->commands, "new-poll");
	g_assert_false(lattice_lrg_form_is_open(self));
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline));

	(void)lattice_commands_run(c.self->commands, "new-poll");
	form = lattice_lrg_form_top(self);
	g_assert_cmpstr(form->funcs->name, ==, "new-poll");
	g_assert_false(lattice_lrg_form_find(form->rows, "create")->enabled);
	form->funcs->set(form, "question", "Tea?");
	form->funcs->set(form, "answer:0", "Yes");
	g_assert_false(lattice_lrg_form_find(form->rows, "create")->enabled);
	form->funcs->set(form, "answer:1", "No");
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "answer:2"));
	g_assert_true(lattice_lrg_form_find(form->rows, "create")->enabled);
	{
		/* another pane took the focus meanwhile: it goes where it was asked for */
		LatticeLrgPane *asked = self->pane;

		(void)lattice_lrg_form_ref(form);
		form->funcs->act(form, "create");
		lattice_lrg_form_unref(form);
		frames(&c, 1280, 800, 3);
		g_assert_false(lattice_lrg_form_is_open(self));
		g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(asked->timeline)), >, n);
	}

	(void)lattice_commands_run(c.self->commands, "share-place");
	form = lattice_lrg_form_top(self);
	g_assert_false(lattice_lrg_form_find(form->rows, "share")->enabled);
	form->funcs->set(form, "where", "nowhere");
	form->funcs->act(form, "share");
	g_assert_true(lattice_lrg_form_is_open(self));
	g_assert_nonnull(form->note);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline));
	form->funcs->set(form, "where", "52.5163, 13.3777");
	form->funcs->set(form, "what", "The gate");
	form->funcs->act(form, "share");
	frames(&c, 1280, 800, 3);
	g_assert_false(lattice_lrg_form_is_open(self));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)), >, n);
	item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), g_list_model_get_n_items(G_LIST_MODEL(self->pane->timeline)) - 1);
	g_assert_nonnull(lattice_timeline_item_get_location(item));
	g_object_unref(item);

	/* later: only with something written, only with a time */
	lrg_text_area_set_text(self->pane->entry, "");
	(void)lattice_commands_run(c.self->commands, "send-later");
	g_assert_false(lattice_lrg_form_is_open(self));
	lrg_text_area_set_text(self->pane->entry, "good morning");
	(void)lattice_commands_run(c.self->commands, "send-later");
	form = lattice_lrg_form_top(self);
	g_assert_cmpstr(form->funcs->name, ==, "send-later");
	form->funcs->set(form, "when", "whenever");
	g_assert_nonnull(form->note);
	g_assert_true(lattice_lrg_form_is_open(self));
	{
		/* with another pane in front when it is given: that one keeps its draft */
		LatticeLrgPane *first = self->pane;
		LatticeLrgPane *second;
		GListModel *waiting = lattice_app_get_scheduled_messages(c.app);
		guint before = waiting != NULL ? g_list_model_get_n_items(waiting) : 0;

		lattice_lrg_close_forms(self);
		lattice_lrg_open_beside(self, PLAIN, "columns");
		second = self->pane;
		g_assert_true(first != second);
		lrg_text_area_set_text(second->entry, "not this");
		lattice_lrg_pane_focus(first);
		(void)lattice_commands_run(c.self->commands, "send-later");
		form = lattice_lrg_form_top(self);
		self->pane = second;
		(void)lattice_lrg_form_ref(form);
		form->funcs->act(form, "1h");
		if (form->note == NULL)
		{
			g_assert_cmpstr(lrg_text_area_get_text(first->entry), ==, "");
			waiting = lattice_app_get_scheduled_messages(c.app);
			g_assert_cmpuint(g_list_model_get_n_items(waiting), ==, before + 1);
		}
		else
			/* the demo may have nothing that sends later: said, and nothing is lost */
			g_assert_cmpstr(lrg_text_area_get_text(first->entry), ==, "good morning");
		lattice_lrg_form_unref(form);
		g_assert_cmpstr(lrg_text_area_get_text(second->entry), ==, "not this");
		self->pane = first;
		lattice_lrg_close_forms(self);
		lattice_lrg_pane_close(second);
		frames(&c, 1280, 800, 2);
	}

	/* packs: every one there is, and nothing that writes in the demo */
	(void)lattice_commands_run(c.self->commands, "sticker-packs");
	form = lattice_lrg_form_top(self);
	g_assert_cmpuint(form->rows->len, >, 0);
	g_assert_null(lattice_lrg_form_find(form->rows, "publish:0"));
	lattice_lrg_close_forms(self);

	/* the menu itself, and what a thread refuses */
	(void)lattice_commands_run(c.self->commands, "add");
	form = lattice_lrg_form_top(self);
	g_assert_true(lattice_lrg_form_find(form->rows, "poll")->enabled);
	form->funcs->act(form, "poll");
	g_assert_cmpstr(lattice_lrg_form_top(self)->funcs->name, ==, "new-poll");
	client_down(&c);
}

/* A theme of the user's own: imported, asked about, in use, removed. */
static void
test_theme_file(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeLrgForm *form;
	g_autofree gchar *dir = g_dir_make_tmp("lattice-theme-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "sea.css", NULL);
	guint i;

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(path, "@define-color window_bg_color #0a2030;\nbutton { border-radius: 0; }\n", -1, NULL));
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_preferences(self, NULL);
	form = lattice_lrg_form_top(self);
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "choose:theme"));
	g_assert_null(lattice_lrg_form_find(form->rows, "remove-theme"));
	form->funcs->set(form, "theme", "/nonexistent/theme.css");
	for (i = 0; i < 2000 && form->note == NULL; i++)
	{
		g_usleep(1000);
		frames(&c, 1280, 800, 1);
	}
	g_assert_nonnull(form->note);
	/* more than colours: asked first */
	form->funcs->set(form, "theme", path);
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	for (i = 0; i < 3000 && !lattice_theme_is_user_theme(lattice_app_get_theme(c.app)); i++)
	{
		g_usleep(1000);
		frames(&c, 1280, 800, 1);
	}
	g_assert_true(lattice_theme_is_user_theme(lattice_app_get_theme(c.app)));
	frames(&c, 1280, 800, 3);
	lattice_lrg_form_update(form);
	g_assert_nonnull(lattice_lrg_form_find(form->rows, "remove-theme"));
	form->funcs->act(form, "remove-theme");
	until_page(&c, LRG_PAGE_CONFIRM, 0);
	press(&c, "y");
	for (i = 0; i < 3000 && lattice_theme_is_user_theme(lattice_app_get_theme(c.app)); i++)
	{
		g_usleep(1000);
		frames(&c, 1280, 800, 1);
	}
	g_assert_false(lattice_theme_is_user_theme(lattice_app_get_theme(c.app)));
	client_down(&c);
	(void)g_remove(path);
	(void)g_rmdir(dir);
}

/* A misspelled word is offered others, which replace it and nothing else. */
static void
test_spelling(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeLrgForm *form;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	/* the tests' locale names no language */
	self->spell_tried = TRUE;
	self->spell = lattice_spell_checker_new("en_US", NULL);
	lrg_text_area_insert(self->pane->entry, "a tset here");
	if (self->spell == NULL)
	{
		g_test_skip("no dictionary");
		client_down(&c);
		return;
	}
	(void)lattice_commands_run(c.self->commands, "spell-suggest");
	form = lattice_lrg_form_top(self);
	g_assert_nonnull(form);
	g_assert_cmpstr(form->funcs->name, ==, "spelling");
	if (lattice_lrg_form_find(form->rows, "word:0") != NULL)
	{
		g_autofree gchar *with = g_strdup(lattice_lrg_form_find(form->rows, "word:0")->title);
		g_autofree gchar *wanted = g_strdup_printf("a %s here", with);

		form->funcs->act(form, "word:0");
		g_assert_cmpstr(lrg_text_area_get_text(self->pane->entry), ==, wanted);
	}
	client_down(&c);
}

/* Reactions break into lines within the column, all of them, up to a limit:
 * the kinds are a stranger's to make up. */
static void
test_many_reactions(void)
{
	Client c;
	LatticeLrgBackend *self;
	LatticeLrgView *row;
	g_autoptr(GListModel) emoji = lattice_emoji_list();
	gfloat right;
	gfloat tall;
	guint shown = 0;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 900, 800, 3);
	for (i = 0; i < 30; i++)
	{
		g_autoptr(LatticeCompletionItem) one = g_list_model_get_item(emoji, i);

		g_assert_true(lattice_chat_controller_toggle_reaction(self->pane->controller, "$dev-06",
		                                                      lattice_completion_item_get_label(one), NULL));
	}
	frames(&c, 1280, 800, 3);
	row = row_of(&c, "$dev-06");
	right = lrg_widget_get_world_x(LRG_WIDGET(row)) + lrg_widget_get_width(LRG_WIDGET(row));
	for (i = 0; i < row->hits->len; i++)
	{
		const LatticeLrgHit *hit = &g_array_index(row->hits, LatticeLrgHit, i);
		guint k;

		g_assert_cmpfloat(hit->x + hit->width, <=, right);
		for (k = 0; hit->data != NULL && k < 30; k++)
		{
			g_autoptr(LatticeCompletionItem) one = g_list_model_get_item(emoji, k);

			shown += g_strcmp0(hit->data, lattice_completion_item_get_label(one)) == 0 ? 1 : 0;
		}
	}
	g_assert_cmpuint(shown, ==, 30);
	for (i = 30; i < 130; i++)
	{
		g_autoptr(LatticeCompletionItem) one = g_list_model_get_item(emoji, i);

		(void)lattice_chat_controller_toggle_reaction(self->pane->controller, "$dev-06", lattice_completion_item_get_label(one), NULL);
	}
	frames(&c, 1280, 800, 3);
	row = row_of(&c, "$dev-06");
	tall = lrg_widget_get_height(LRG_WIDGET(row));
	g_assert_cmpuint(row->hits->len, <, 60);
	g_assert_cmpfloat(tall, <, 400.0f);
	client_down(&c);
}

/* The names of who read a message follow the member list, which behind the
 * daemon comes after the messages. */
static void
test_readers_follow(void)
{
	Client c;
	LatticeLrgBackend *self;
	GListModel *members;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	self = c.self;
	lattice_lrg_open_room(self, DEV);
	frames(&c, 1280, 800, 3);
	members = lattice_app_get_members(c.app, DEV);
	g_assert_nonnull(members);
	g_assert_true(self->pane->members_from == members);
	g_assert_cmpuint(g_hash_table_size(self->pane->members), ==, g_list_model_get_n_items(members));
	g_list_model_items_changed(members, 0, 0, 0);
	g_list_model_items_changed(members, 0, 0, 0);
	g_assert_cmpuint(self->pane->members_due, !=, 0);
	for (i = 0; i < 1000 && self->pane->members_due != 0; i++)
	{
		g_usleep(1000);
		frames(&c, 1280, 800, 1);
	}
	g_assert_cmpuint(self->pane->members_due, ==, 0);
	g_assert_nonnull(self->pane->members);
	/* nothing of it outlives the room */
	g_list_model_items_changed(members, 0, 0, 0);
	lattice_lrg_open_room(self, NULL);
	g_assert_cmpuint(self->pane->members_due, ==, 0);
	g_assert_null(self->pane->members_from);
	client_down(&c);
}

/* The middle of the row @id, or of its left part, as last drawn. */
static void
press_row(
	Client      *c,
	const gchar *id
){
	LatticeLrgForm *form = lattice_lrg_form_top(c->self);
	GArray *hits = c->self->form_view->hits;
	guint i;
	guint k;

	for (i = 0; i < form->visible->len; i++)
		if (strcmp(((LatticeLrgFormRow *)g_ptr_array_index(form->rows, g_array_index(form->visible, guint, i)))->id, id) == 0)
			break;
	g_assert_cmpuint(i, <, form->visible->len);
	for (k = 0; k < hits->len; k++)
	{
		const LatticeLrgHit hit = g_array_index(hits, LatticeLrgHit, k);

		/* HIT_ROW and up: lattice-lrg-form.c */
		if (hit.id == 1000 + (gint)i)
		{
			click(c, hit.x + 30.0f, hit.y + hit.height * 0.5f, GRL_MOUSE_BUTTON_LEFT);
			return;
		}
	}
	g_error("the row %s cannot be pressed", id);
}

/* Opens the entry of a row and types into it, without Return. */
static void
type_only(
	Client      *c,
	const gchar *id,
	const gchar *text
){
	lattice_lrg_form_edit(lattice_lrg_form_top(c->self), id);
	g_assert_true(lattice_lrg_form_top(c->self)->editing);
	lrg_text_input_set_text(c->self->form_editor, text);
	frames(c, 1280, 800, 2);
}

static const gchar *
value_of(
	Client      *c,
	const gchar *id
){
	return lattice_lrg_form_find(lattice_lrg_form_top(c->self)->rows, id)->value;
}

/* What is typed for a button to read is there when the button is pressed. */
static void
test_typed_is_kept(void)
{
	Client c;
	LatticeLrgForm *form;
	guint before;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);

	/* a new room: Create gets the name, and is pressed by the same click */
	lattice_lrg_open_new(c.self, LATTICE_LRG_NEW_ROOM);
	form = lattice_lrg_form_top(c.self);
	frames(&c, 1280, 800, 2);
	type_only(&c, "name", "  Cellar ");
	press_row(&c, "make");
	g_assert_false(form->editing);
	g_assert_cmpstr(value_of(&c, "name"), ==, "Cellar");
	g_assert_nonnull(strstr(form->note, "offline demo"));
	/* another entry, a switch, and Tab from entry to entry */
	type_only(&c, "topic", "jars");
	press_row(&c, "public");
	g_assert_cmpstr(value_of(&c, "topic"), ==, "jars");
	g_assert_cmpstr(value_of(&c, "public"), ==, "true");
	type_only(&c, "name", "Attic");
	press(&c, "TAB");
	g_assert_cmpstr(value_of(&c, "name"), ==, "Attic");
	g_assert_true(form->editing);
	g_assert_cmpstr(form->editing_id, ==, "topic");
	lrg_text_input_set_text(c.self->form_editor, "dust");
	press(&c, "Down");
	g_assert_cmpstr(value_of(&c, "topic"), ==, "dust");
	g_assert_false(form->editing);
	g_assert_cmpstr(form->selected, ==, "public");
	/* Escape is no */
	type_only(&c, "name", "Roof");
	press(&c, "ESC");
	g_assert_cmpstr(value_of(&c, "name"), ==, "Attic");
	/* a small page has no search: the keys stay on the page */
	press(&c, "/");
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) != LRG_WIDGET(c.self->form_search));
	press(&c, "C-f");
	g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) != LRG_WIDGET(c.self->form_search));
	lattice_lrg_close_forms(c.self);

	/* a poll: the last answer is what makes its button more than grey, and moves it */
	before = g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline));
	lattice_lrg_open_new_poll(c.self);
	frames(&c, 1280, 800, 2);
	type_only(&c, "question", "Soup?");
	press_row(&c, "answer:0");
	g_assert_cmpstr(value_of(&c, "question"), ==, "Soup?");
	type_only(&c, "answer:0", "Yes");
	press(&c, "TAB");
	lrg_text_input_set_text(c.self->form_editor, "No");
	frames(&c, 1280, 800, 2);
	g_assert_false(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "create")->enabled);
	press_row(&c, "create");
	g_assert_false(lattice_lrg_form_is_open(c.self));
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)), >, before);

	/* somebody reported: with the reason that was typed */
	lattice_lrg_open_room_page(c.self, NULL, "people");
	for (i = 0; i < lattice_lrg_form_top(c.self)->rows->len; i++)
	{
		const LatticeLrgFormRow *row = g_ptr_array_index(lattice_lrg_form_top(c.self)->rows, i);

		if (g_str_has_prefix(row->id, "member:") && strcmp(row->id + 7, lattice_app_get_own_user_id(c.app)) != 0)
			break;
	}
	g_assert_cmpuint(i, <, lattice_lrg_form_top(c.self)->rows->len);
	{
		g_autofree gchar *id = g_strdup(((LatticeLrgFormRow *)g_ptr_array_index(lattice_lrg_form_top(c.self)->rows, i))->id);

		frames(&c, 1280, 800, 2);
		press_row(&c, id);
	}
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "member");
	type_only(&c, "reason", "ate the soup");
	press_row(&c, "report");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&c, "ESC");
	g_assert_cmpstr(value_of(&c, "reason"), ==, "ate the soup");
	lattice_lrg_close_forms(c.self);

	/* the days of an export */
	lattice_lrg_open_export(c.self, PLAIN, NULL);
	frames(&c, 1280, 800, 2);
	type_only(&c, "days", "7");
	press_row(&c, "state");
	g_assert_cmpstr(value_of(&c, "days"), ==, "7");
	lattice_lrg_close_forms(c.self);

	/* what sends a request by itself waits for Return: pressed elsewhere it is nothing */
	lattice_lrg_open_groups(c.self);
	frames(&c, 1280, 800, 2);
	type_only(&c, "new-group", "Half a na");
	press(&c, "TAB");
	g_assert_true(lattice_lrg_form_top(c.self)->editing);
	click(&c, 4.0f, 4.0f, GRL_MOUSE_BUTTON_LEFT);
	g_assert_false(lattice_lrg_form_top(c.self)->editing);
	g_assert_null(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "group:u.Half a na"));
	client_down(&c);
}

/* The server's name that is offered goes with the first letter typed. */
static void
test_server_offered(void)
{
	Client c;
	LrgTextInput *field;
	LrgCanvasInput input;

	if (no_font())
		return;
	memset(&c, 0, sizeof(c));
	c.config = lattice_config_new();
	c.app = lattice_app_new(c.config);
	lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(c.app));
	c.self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c.self, c.app);
	until_page(&c, LRG_PAGE_LOGIN, 1);
	frames(&c, 1280, 800, 2);
	field = LRG_TEXT_INPUT(lrg_canvas_get_focused_widget(c.self->canvas));
	g_assert_cmpstr(lrg_text_input_get_text(field), ==, "matrix.org");
	lrg_canvas_input_init(&input);
	input.chars[0] = 'e';
	input.n_chars = 1;
	lrg_canvas_process_input(c.self->canvas, &input);
	g_assert_cmpstr(lrg_text_input_get_text(field), ==, "e");
	client_down(&c);
}

static void
on_question(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	(void)self;
	*(gboolean *)user_data = yes;
}

/* A question longer than the window is read to its end above the buttons. */
static void
test_long_question(void)
{
	static const struct { gint w; gint h; } sizes[] = { { 1280, 800 }, { LRG_MIN_WIDTH, LRG_MIN_HEIGHT } };
	Client c;
	GString *text = g_string_new("It asks for:");
	LrgTextArea *reader;
	gboolean yes = FALSE;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	for (i = 0; i < 200; i++)
		g_string_append_printf(text, "\n- https://site-%u.example.org", i);
	lattice_lrg_ask(c.self, "Turn it on?", "Shortly said.", "Turn on", on_question, &yes);
	frames(&c, 1280, 800, 3);
	g_assert_null(lattice_lrg_dialog_get_reader(c.self));
	press(&c, "ESC");

	lattice_lrg_ask(c.self, "Turn it on?", text->str, "Turn on", on_question, &yes);
	for (i = 0; i < G_N_ELEMENTS(sizes); i++)
	{
		const LatticeLrgHit *button = NULL;
		LrgCanvasInput input;
		gfloat y = 0.0f;
		gfloat line = 0.0f;
		gfloat bottom;
		guint k;

		frames(&c, sizes[i].w, sizes[i].h, 4);
		reader = lattice_lrg_dialog_get_reader(c.self);
		g_assert_nonnull(reader);
		g_assert_cmpstr(lrg_text_area_get_text(reader), ==, text->str);
		for (k = 0; k < c.self->page_view->hits->len; k++)
			if (g_array_index(c.self->page_view->hits, LatticeLrgHit, k).id == 1)
				button = &g_array_index(c.self->page_view->hits, LatticeLrgHit, k);
		g_assert_nonnull(button);
		bottom = lrg_widget_get_world_y(LRG_WIDGET(reader)) + lrg_widget_get_height(LRG_WIDGET(reader));
		g_assert_cmpfloat(bottom, <=, button->y);
		g_assert_cmpfloat(button->y + button->height, <=, (gfloat)sizes[i].h);
		g_assert_cmpfloat(lrg_widget_get_height(LRG_WIDGET(reader)), >, 100.0f);
		/* the end comes into sight by the keys */
		g_assert_true(lrg_canvas_get_focused_widget(c.self->canvas) == LRG_WIDGET(reader));
		lrg_canvas_input_init(&input);
		input.keys[0] = GRL_KEY_END;
		input.n_keys = 1;
		input.modifiers = LRG_INPUT_MODIFIER_CTRL;
		lrg_canvas_process_input(c.self->canvas, &input);
		frames(&c, sizes[i].w, sizes[i].h, 60);
		g_assert_cmpuint(lrg_text_area_get_cursor(reader), ==, text->len);
		lrg_text_area_get_cursor_rect(reader, NULL, &y, &line);
		g_assert_cmpfloat(y + line, <=, bottom + 1.0f);
		g_assert_cmpfloat(y, >=, lrg_widget_get_world_y(LRG_WIDGET(reader)));
	}
	g_assert_false(yes);
	press(&c, "y");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_NONE);
	g_assert_true(yes);
	g_string_free(text, TRUE);
	client_down(&c);
}

/* A new space offers every room, those in a folded group too. */
static void
test_new_space_rooms(void)
{
	static const gchar *const folded[] = { LATTICE_ROOM_GROUP_ROOMS, LATTICE_ROOM_GROUP_PEOPLE, NULL };
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_new(c.self, LATTICE_LRG_NEW_SPACE);
	g_assert_nonnull(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "in:" PLAIN));
	lattice_lrg_close_forms(c.self);
	lattice_room_list_model_set_collapsed_groups(c.self->rooms, folded);
	lattice_room_list_model_set_filter_text(c.self->rooms, "no room is called this");
	lattice_lrg_open_new(c.self, LATTICE_LRG_NEW_SPACE);
	g_assert_nonnull(lattice_lrg_form_find(lattice_lrg_form_top(c.self)->rows, "in:" PLAIN));
	client_down(&c);
}

/* The preferences in a low window: every section can be reached, a list that
 * asks first follows its answer, and a choice comes back to the search. */
static void
test_preferences_reach(void)
{
	Client c;
	LatticeLrgForm *form;
	LatticeLrgForm *list;
	LrgCanvasInput input;
	const LatticeLrgHit *last = NULL;
	guint n;
	guint k;
	gfloat x;
	gfloat y;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_preferences(c.self, NULL);
	form = lattice_lrg_form_top(c.self);
	n = form->sections->len / 2;
	frames(&c, 1000, LRG_MIN_HEIGHT, 3);
	/* the wheel over the sections moves them, not the rows */
	x = 60.0f;
	y = 250.0f;
	for (k = 0; k < 20; k++)
	{
		lrg_canvas_input_init(&input);
		input.pointer_x = x;
		input.pointer_y = y;
		input.wheel_y = -1.0f;
		lrg_canvas_process_input(c.self->canvas, &input);
		frames(&c, 1000, LRG_MIN_HEIGHT, 1);
	}
	g_assert_cmpfloat(form->nav_scroll, >, 0.0f);
	g_assert_cmpfloat(form->scroll, ==, 0.0f);
	for (k = 0; k < c.self->form_view->hits->len; k++)
		/* HIT_NAV and up: lattice-lrg-form.c */
		if (g_array_index(c.self->form_view->hits, LatticeLrgHit, k).id == 400000 + (gint)n - 1)
			last = &g_array_index(c.self->form_view->hits, LatticeLrgHit, k);
	g_assert_nonnull(last);
	g_assert_cmpfloat(last->height, >, 20.0f);
	g_assert_cmpfloat(last->y + last->height, <=, (gfloat)LRG_MIN_HEIGHT);
	/* one chosen by the keys comes into sight */
	press(&c, "TAB");
	frames(&c, 1000, LRG_MIN_HEIGHT, 2);
	g_assert_cmpfloat(form->nav_scroll, <=, 34.0f);
	press(&c, "S-TAB");
	press(&c, "S-TAB");
	frames(&c, 1000, LRG_MIN_HEIGHT, 2);
	g_assert_cmpstr(form->section, ==, g_ptr_array_index(form->sections, (n - 1) * 2));
	g_assert_cmpfloat(form->nav_scroll, >, 0.0f);

	/* asked about, then there: the next entry goes beside it */
	(void)form_row(&c, "ai.confirmed");
	press(&c, "RET");
	list = lattice_lrg_form_top(c.self);
	g_assert_cmpstr(list->funcs->name, ==, "list");
	form_type(&c, "=", "unencrypted:claude");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&c, "y");
	g_assert_true(lattice_lrg_form_top(c.self) == list);
	g_assert_nonnull(lattice_lrg_form_find(list->rows, "0"));
	g_assert_cmpstr(lattice_lrg_form_find(list->rows, "0")->title, ==, "unencrypted:claude");
	form_type(&c, "=", "unencrypted:openai");
	g_assert_cmpint(c.self->page, ==, LRG_PAGE_CONFIRM);
	press(&c, "y");
	{
		g_auto(GStrv) now = lattice_config_get_string_list(c.config, "ai.confirmed");

		g_assert_cmpuint(g_strv_length(now), ==, 2);
	}
	g_assert_nonnull(lattice_lrg_form_find(list->rows, "1"));
	press(&c, "ESC");
	g_assert_true(lattice_lrg_form_top(c.self) == form);

	/* a choice from a search comes back to it */
	press(&c, "/");
	lrg_text_input_set_text(c.self->form_search, "keymap");
	press(&c, "ESC");
	lrg_text_input_set_text(c.self->form_search, "keymap");
	lrg_canvas_set_focused_widget(c.self->canvas, NULL);
	g_free(form->selected);
	form->selected = g_strdup("ui.keymap");
	n = form->visible->len;
	press(&c, "RET");
	g_assert_cmpstr(lattice_lrg_form_top(c.self)->funcs->name, ==, "choose");
	g_assert_true(lrg_text_input_get_text(c.self->form_search) == NULL || *lrg_text_input_get_text(c.self->form_search) == '\0');
	(void)form_row(&c, "+vim");
	press(&c, "RET");
	g_assert_true(lattice_lrg_form_top(c.self) == form);
	g_assert_cmpstr(lrg_text_input_get_text(c.self->form_search), ==, "keymap");
	g_assert_cmpstr(form->selected, ==, "ui.keymap");
	g_assert_cmpuint(form->visible->len, ==, n);
	client_down(&c);
}

/* ── what real hands do ──────────────────────────────────────────────── */

/* A file named at the prompt goes to the conversation that has the focus. */
static void
test_attach_command(void)
{
	Client c;
	g_autofree gchar *dir = g_dir_make_tmp("lrg-attach-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "notes.txt", NULL);

	if (no_font())
		return;
	g_assert_true(g_file_set_contents(path, "hello", -1, NULL));
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	g_signal_emit_by_name(c.self->commands, "attach-file", path);
	until_files(&c, 1);
	client_down(&c);
	(void)g_unlink(path);
	(void)g_rmdir(dir);
}

/* An edit takes the place of what is being written, and gives it back: when
 * it is left, when it is sent, and when another room was open meanwhile. */
static void
test_edit_keeps_draft(void)
{
	Client c;
	LatticeLrgPane *pane;
	g_autofree gchar *id = NULL;
	guint spins;
	guint n;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	pane = c.self->pane;
	frames(&c, 1280, 800, 2);
	lrg_text_area_set_text(pane->entry, "");
	lrg_text_area_insert(pane->entry, "the frst");
	lattice_lrg_composer_send(pane);
	frames(&c, 1280, 800, 2);
	n = g_list_model_get_n_items(G_LIST_MODEL(pane->timeline));
	/* the demo's server takes a moment to say that it has it */
	for (spins = 0; spins < 3000; spins++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(pane->timeline), n - 1);

		if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT)
			break;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}

	lrg_text_area_insert(pane->entry, "a long draft");
	(void)lattice_commands_run(c.self->commands, "edit-last");
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "the frst");
	press(&c, "ESC");
	g_assert_null(lattice_chat_controller_get_editing(pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "a long draft");

	/* cleared, or answered instead: the draft is back, and not lost later */
	(void)lattice_commands_run(c.self->commands, "edit-last");
	(void)lattice_commands_run(c.self->commands, "clear-message");
	g_assert_null(lattice_chat_controller_get_editing(pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "a long draft");
	(void)lattice_commands_run(c.self->commands, "edit-last");
	(void)lattice_commands_run(c.self->commands, "reply-last");
	g_assert_null(lattice_chat_controller_get_editing(pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "a long draft");
	lattice_chat_controller_cancel(pane->controller);

	/* another room and back: the edit goes on, with its text */
	(void)lattice_commands_run(c.self->commands, "edit-last");
	lrg_text_area_set_text(pane->entry, "the first");
	lattice_lrg_open_room(c.self, DEV);
	frames(&c, 1280, 800, 2);
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	id = g_strdup(lattice_chat_controller_get_editing(pane->controller));
	g_assert_nonnull(id);
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "the first");
	lattice_lrg_composer_send(pane);
	g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)), ==, n);
	g_assert_null(lattice_chat_controller_get_editing(pane->controller));
	g_assert_cmpstr(lrg_text_area_get_text(pane->entry), ==, "a long draft");
	lrg_text_area_set_text(pane->entry, "");
	client_down(&c);
}

/* A click where the list was scrolled to, without a move in between, and a
 * press let go somewhere else. */
static void
test_pointer_at_rest(void)
{
	Client c;
	LrgWidget *row;
	LrgCanvasInput input;
	guint mask = LRG_CANVAS_BUTTON_MASK(GRL_MOUSE_BUTTON_LEFT);
	gfloat x;
	gfloat y;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 420, 3);
	row = side_row(&c, DEV, NULL);
	x = lrg_widget_get_world_x(row) + 60.0f;
	y = lrg_widget_get_world_y(row) + 20.0f;

	/* the row goes away from under the pointer, and comes back to it */
	lrg_flow_list_scroll_to(c.self->room_list, g_list_model_get_n_items(G_LIST_MODEL(c.self->sidebar)) - 1, 1.0f, FALSE);
	for (i = 0; i < 6; i++)
	{
		if (i == 3)
			(void)side_row(&c, DEV, NULL);
		lrg_canvas_input_init(&input);
		input.pointer_x = x;
		input.pointer_y = y;
		input.buttons_pressed = input.buttons_down = i == 4 ? mask : 0;
		input.buttons_released = i == 5 ? mask : 0;
		c.self->pointer_x = x;
		c.self->pointer_y = y;
		lrg_canvas_process_input(c.self->canvas, &input);
		lrg_canvas_update(c.self->canvas, 0.016f);
	}
	g_assert_cmpstr(c.self->pane->room_id, ==, DEV);

	/* pressed on it, let go far away: nothing is under the pointer any more */
	row = side_row(&c, DEV, NULL);
	drag(&c, lrg_widget_get_world_x(row) + 60.0f, lrg_widget_get_world_y(row) + 20.0f, 900.0f, 300.0f, TRUE);
	g_assert_false(LATTICE_LRG_VIEW(side_row(&c, DEV, NULL))->inside);
	client_down(&c);
}

/* A favourite whose last message is @age_ms newer than now. */
static void
add_room(
	Client      *c,
	const gchar *id,
	gint64       age_ms
){
	static const gchar *const tags[] = { "m.favourite", NULL };
	g_autoptr(LatticeRoomData) data = lattice_room_data_new(id, id);

	lattice_room_data_set_activity(data, g_get_real_time() / 1000 + age_ms, NULL);
	lattice_room_data_set_flags(data, LATTICE_ROOM_FLAGS_FAVOURITE);
	lattice_room_data_set_tags(data, tags);
	lattice_room_list_model_update_room(c->self->rooms, data);
}

/* Rooms that arrive above the ones on screen leave somebody at the top there. */
static void
test_rooms_from_top(void)
{
	Client c;
	guint first = 9;
	guint last = 0;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	frames(&c, 1280, 300, 3);
	for (i = 0; i < 40; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!new%u:lattice.demo", i);

		add_room(&c, id, 1000 * (gint64)i);
		if (i % 7 == 0)
			frames(&c, 1280, 300, 1);
	}
	frames(&c, 1280, 300, 2);
	g_assert_true(lrg_flow_list_get_visible_range(c.self->room_list, &first, &last));
	g_assert_cmpuint(first, ==, 0);

	/* who scrolled down stays with what is there */
	lrg_flow_list_scroll_to(c.self->room_list, 20, 0.0f, FALSE);
	frames(&c, 1280, 300, 2);
	add_room(&c, "!late:lattice.demo", 900000);
	frames(&c, 1280, 300, 2);
	g_assert_true(lrg_flow_list_get_visible_range(c.self->room_list, &first, &last));
	g_assert_cmpuint(first, >=, 19);
	client_down(&c);
}

/* A room left elsewhere is no conversation any more, and a list that is
 * empty for a moment closes none. */
static void
test_room_gone(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	g_assert_true(lattice_room_list_model_remove_room(c.self->rooms, PLAIN));
	frames(&c, 1280, 800, 2);
	g_assert_null(c.self->pane->room_id);
	client_down(&c);
}

/* A picture that was made narrow has its size again where there is room. */
static void
test_wide_again(void)
{
	Client c;
	LrgWidget *row = NULL;
	gfloat before;
	guint i;

	if (no_font())
		return;
	client_up(&c, "none", "off");
	lattice_lrg_open_room(c.self, "!dm-alice:lattice.demo");
	frames(&c, 1280, 800, 3);
	for (i = 0; row == NULL && i < g_list_model_get_n_items(G_LIST_MODEL(c.self->pane->timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(c.self->pane->timeline), i);

		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE)
			row = LRG_WIDGET(row_of(&c, lattice_timeline_item_get_event_id(item)));
	}
	g_assert_nonnull(row);
	(void)g_object_ref(row);
	before = lrg_widget_get_height(row);
	frames(&c, 420, 800, 4);
	g_assert_cmpfloat(lrg_widget_get_height(row), <, before);
	frames(&c, 1280, 800, 4);
	g_assert_cmpfloat_with_epsilon(lrg_widget_get_height(row), before, 1.0f);
	g_object_unref(row);
	client_down(&c);
}

/* A prompt takes what is typed: nothing goes to the composer behind it. */
static void
test_prompt_keeps_keys(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c, "emacs", "off");
	lattice_lrg_open_room(c.self, PLAIN);
	frames(&c, 1280, 800, 2);
	lrg_canvas_set_focused_widget(c.self->canvas, LRG_WIDGET(c.self->pane->entry));
	press(&c, "M-x");
	g_assert_true(lattice_lrg_keys_feed(c.self, "C-y"));
	g_assert_true(lattice_lrg_keys_feed(c.self, "C-v"));
	g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), ==, LATTICE_MINIBUFFER_PROMPT);
	/* a page that asks for something closes the prompt */
	lattice_lrg_open_page(c.self, LRG_PAGE_PIN);
	g_assert_cmpint(lattice_minibuffer_get_state(c.self->minibuffer), !=, LATTICE_MINIBUFFER_PROMPT);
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
	g_test_add_func("/lrgui/long-text-kept", test_long_text_kept);
	g_test_add_func("/lrgui/hidden-shows-nothing", test_hidden_shows_nothing);
	g_test_add_func("/lrgui/many-emotes", test_many_emotes);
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
	g_test_add_func("/lrgui/cursor", test_cursor);
	g_test_add_func("/lrgui/message-keys", test_message_keys);
	g_test_add_func("/lrgui/message-menu", test_message_menu);
	g_test_add_func("/lrgui/remove", test_remove);
	g_test_add_func("/lrgui/viewer", test_viewer);
	g_test_add_func("/lrgui/gif-on-screen", test_gif_on_screen);
	g_test_add_func("/lrgui/picker", test_picker);
	g_test_add_func("/lrgui/attachments", test_attachments);
	g_test_add_func("/lrgui/file-under-page", test_file_under_page);
	g_test_add_func("/lrgui/sticker-unverified", test_sticker_unverified);
	g_test_add_func("/lrgui/unverified-joined", test_unverified_joined);
#ifdef LATTICE_HAVE_GST
	g_test_add_func("/lrgui/recording", test_recording);
	g_test_add_func("/lrgui/sound-wiped", test_sound_wiped);
#endif
	g_test_add_func("/lrgui/cards", test_cards);
	g_test_add_func("/lrgui/banner-and-threads", test_banner_and_threads);
	g_test_add_func("/lrgui/preferences", test_preferences);
	g_test_add_func("/lrgui/scene-editor", test_scene_editor);
	g_test_add_func("/lrgui/verification", test_verification);
	g_test_add_func("/lrgui/recovery-key", test_recovery_key);
	g_test_add_func("/lrgui/invitation", test_invitation);
	g_test_add_func("/lrgui/room-menu", test_room_menu);
	g_test_add_func("/lrgui/room-menu-unread", test_room_menu_unread);
	g_test_add_func("/lrgui/drag/edges", test_drag_edges);
	g_test_add_func("/lrgui/drag/room", test_drag_room);
	g_test_add_func("/lrgui/tips", test_tips);
	g_test_add_func("/lrgui/message-details", test_message_details);
	g_test_add_func("/lrgui/reading-settings", test_reading_settings);
	g_test_add_func("/lrgui/add", test_add);
	g_test_add_func("/lrgui/theme-file", test_theme_file);
	g_test_add_func("/lrgui/spelling", test_spelling);
	g_test_add_func("/lrgui/many-reactions", test_many_reactions);
	g_test_add_func("/lrgui/readers-follow", test_readers_follow);
	g_test_add_func("/lrgui/find", test_find);
	g_test_add_func("/lrgui/export", test_export);
	g_test_add_func("/lrgui/plugins", test_plugins);
	g_test_add_func("/lrgui/form-hands", test_form_hands);
	g_test_add_func("/lrgui/panes", test_panes);
	g_test_add_func("/lrgui/query", test_query);
	g_test_add_func("/lrgui/dashboard", test_dashboard);
	g_test_add_func("/lrgui/room-widgets", test_room_widgets);
	g_test_add_func("/lrgui/room-info", test_room_info);
	g_test_add_func("/lrgui/ai-answer", test_ai_answer);
	g_test_add_func("/lrgui/gif-wall", test_gif_wall);
	g_test_add_func("/lrgui/card-wall", test_card_wall);
	g_test_add_func("/lrgui/editor", test_editor);
	g_test_add_func("/lrgui/sends-from-its-pane", test_sends_from_its_pane);
	g_test_add_func("/lrgui/records-in-its-pane", test_records_in_its_pane);
	g_test_add_func("/lrgui/pane-goes", test_pane_goes_under_the_pointer);
	g_test_add_func("/lrgui/call", test_call);
	g_test_add_func("/lrgui/games", test_games);
	g_test_add_func("/lrgui/video", test_video);
	g_test_add_func("/lrgui/scan", test_scan);
	g_test_add_func("/lrgui/video/link", test_video_link);
	g_test_add_func("/lrgui/new-game", test_new_game);
	g_test_add_func("/lrgui/call/video", test_call_video);
	g_test_add_func("/lrgui/call/rings", test_call_rings);
	g_test_add_func("/lrgui/call/hidden", test_call_hidden);
	g_test_add_func("/lrgui/still", test_still);
	g_test_add_func("/lrgui/hostile-text", test_hostile_text);
	g_test_add_func("/lrgui/looks", test_looks);
	g_test_add_func("/lrgui/own-scene", test_own_scene);
	g_test_add_func("/lrgui/pin-page", test_pin_page);
	g_test_add_func("/lrgui/typed-is-kept", test_typed_is_kept);
	g_test_add_func("/lrgui/server-offered", test_server_offered);
	g_test_add_func("/lrgui/long-question", test_long_question);
	g_test_add_func("/lrgui/new-space-rooms", test_new_space_rooms);
	g_test_add_func("/lrgui/preferences-reach", test_preferences_reach);
	g_test_add_func("/lrgui/hands/attach-command", test_attach_command);
	g_test_add_func("/lrgui/hands/edit-keeps-draft", test_edit_keeps_draft);
	g_test_add_func("/lrgui/hands/pointer-at-rest", test_pointer_at_rest);
	g_test_add_func("/lrgui/hands/rooms-from-top", test_rooms_from_top);
	g_test_add_func("/lrgui/hands/room-gone", test_room_gone);
	g_test_add_func("/lrgui/hands/wide-again", test_wide_again);
	g_test_add_func("/lrgui/hands/prompt-keeps-keys", test_prompt_keeps_keys);
	return g_test_run();
}
