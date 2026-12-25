/* test-lrgui-media.c - what the libregnum frontend plays, records and calls with
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The offline demo on a canvas without a window, like test-lrgui.c:
 *
 *   - a recording ends when a call takes the place of what says that it goes
 *     on, and what was said is kept; none begins under a call
 *   - a call that breaks off says so, once, and by notification to who is
 *     not looking
 *   - the window that goes waits for the leave
 *   - a video's poster comes back after its texture was given away
 *   - a game's board is never larger than the row made for it
 *
 * Sound is audiotestsrc's; no microphone or camera is opened.
 */

#include "lattice-test-lrg.h"

#define PLAIN "!weekend:lattice.demo"

/* liblattice's own (this is linked with its objects): a call that fails */
void
lattice_call_set_state_internal(
	LatticeCall      *self,
	LatticeCallState  state,
	const gchar      *error_message
);

static void
client_up(
	Client *c
){
	memset(c, 0, sizeof(*c));
	c->config = lattice_config_new();
	g_assert_true(lattice_config_set_string(c->config, "ui.keymap", "none", NULL));
	g_assert_true(lattice_config_set_string(c->config, "lrg.effects", "off", NULL));
	c->app = lattice_app_new(c->config);
	lattice_app_activate_demo(c->app);
	c->self = g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
	lattice_lrg_setup(c->self, c->app);
	frames(c, 1280, 800, 3);
}

#define UNTIL(c, cond) \
	G_STMT_START { \
		gint64 until_ = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(cond)) \
		{ \
			if (g_get_monotonic_time() > until_) \
				g_error("timed out waiting for: %s", #cond); \
			frames((c), 1280, 800, 1); \
			g_usleep(1000); \
		} \
	} G_STMT_END

/* The demo's call, joined. */
static LatticeCall *
join(
	Client *c
){
	LatticeCall *call;

	lattice_lrg_open_room(c->self, LATTICE_DEMO_CALL_ROOM_ID);
	call = c->self->pane->call;
	g_assert_nonnull(call);
	g_assert_true(lattice_commands_run(c->self->commands, "voice-call"));
	UNTIL(c, lattice_call_get_state(call) == LATTICE_CALL_STATE_CONNECTED);
	frames(c, 1280, 800, 3);
	return call;
}

#ifdef LATTICE_HAVE_GST

static gboolean
draws(
	Client      *c,
	const gchar *what
){
	g_hash_table_remove_all(c->self->labels);
	frames(c, 1280, 800, 2);
	return drew(c, what);
}

static void
test_recording_under_call(void)
{
	static const gchar tone[] = "audiotestsrc is-live=true";
	Client c;
	LatticeCall *call;
	LatticeLrgPane *pane;
	gint64 until;

	if (no_font())
		return;
	client_up(&c);
	lattice_lrg_open_room(c.self, LATTICE_DEMO_CALL_ROOM_ID);
	pane = c.self->pane;
	frames(&c, 1280, 800, 2);
	lattice_lrg_voice_record(c.self, tone);
	for (until = g_get_monotonic_time() + G_USEC_PER_SEC; g_get_monotonic_time() < until; g_usleep(1000))
		frames(&c, 1280, 800, 1);
	if (!lattice_lrg_voice_is_recording(pane))
	{
		g_test_skip("no Opus encoder in GStreamer here");
		client_down(&c);
		return;
	}
	g_assert_true(draws(&c, "Recording"));

	/* the call takes the bar's place */
	call = join(&c);
	g_assert_true(lattice_lrg_call_is_shown(pane));
	g_assert_false(lrg_widget_get_visible(LRG_WIDGET(pane->bar)));
	/* what is under it is kept, and no key throws it away or sends it */
	g_assert_true(lattice_lrg_voice_is_recording(pane));
	g_assert_false(lattice_lrg_voice_key(c.self, "ESC"));
	g_assert_false(lattice_lrg_voice_key(c.self, "RET"));
	g_assert_true(lattice_lrg_voice_is_recording(pane));
	lattice_call_hang_up(call);
	UNTIL(&c, !lattice_lrg_call_is_shown(pane));
	/* it had ended: there is a message to send, not a red light */
	UNTIL(&c, !draws(&c, "Recording"));
	g_assert_true(drew(&c, "0:0"));
	g_assert_true(lattice_lrg_voice_is_recording(pane));
	g_assert_true(lattice_lrg_voice_key(c.self, "ESC"));
	g_assert_false(lattice_lrg_voice_is_recording(pane));

	/* none begins where nobody would see it */
	call = join(&c);
	lattice_lrg_voice_record(c.self, tone);
	g_assert_false(lattice_lrg_voice_is_recording(pane));
	g_assert_nonnull(strstr(c.self->status, "in sight"));
	/* beside the chat it may, until the call is back */
	pane->call_aside = TRUE;
	lattice_lrg_shell_relayout(c.self);
	frames(&c, 1280, 800, 2);
	lattice_lrg_voice_record(c.self, tone);
	g_assert_true(lattice_lrg_voice_is_recording(pane));
	for (until = g_get_monotonic_time() + G_USEC_PER_SEC; g_get_monotonic_time() < until; g_usleep(1000))
		frames(&c, 1280, 800, 1);
	g_assert_true(draws(&c, "Recording"));
	lattice_lrg_call_return(c.self);
	for (until = g_get_monotonic_time() + G_USEC_PER_SEC; g_get_monotonic_time() < until; g_usleep(1000))
		frames(&c, 1280, 800, 1);
	pane->call_aside = TRUE;
	lattice_lrg_shell_relayout(c.self);
	g_assert_false(draws(&c, "Recording"));
	g_assert_true(lattice_lrg_voice_is_recording(pane));
	client_down(&c);
}

/* Without a recorder that starts, the bar goes and the reason is said. */
static void
test_recording_fails(void)
{
	Client c;

	if (no_font())
		return;
	client_up(&c);
	lattice_lrg_open_room(c.self, PLAIN);
	lattice_lrg_voice_record(c.self, "no-such-microphone");
	UNTIL(&c, !lattice_lrg_voice_is_recording(c.self->pane));
	g_assert_nonnull(c.self->status);
	/* one that goes away: what there is stays */
	lattice_lrg_voice_record(c.self, "audiotestsrc is-live=true num-buffers=40");
	UNTIL(&c, c.self->status != NULL && strstr(c.self->status, "broke off") != NULL);
	g_assert_true(lattice_lrg_voice_is_recording(c.self->pane));
	g_assert_false(draws(&c, "Recording"));
	client_down(&c);
}

#endif

/* ── a notifier that only remembers ───────────────────────────────────── */

#define TEST_TYPE_NOTIFIER (test_notifier_get_type())
G_DECLARE_FINAL_TYPE(TestNotifier, test_notifier, TEST, NOTIFIER, GObject)

struct _TestNotifier
{
	GObject  parent_instance;
	guint    shown;
	gchar   *title;
	gchar   *body;
};

static gboolean
test_notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	TestNotifier *self = TEST_NOTIFIER(notifier);

	(void)error;
	self->shown++;
	g_free(self->title);
	g_free(self->body);
	self->title = g_strdup(lattice_notification_get_title(notification));
	self->body = g_strdup(lattice_notification_get_body(notification));
	return TRUE;
}

static void
test_notifier_withdraw(
	LatticeNotifier *notifier,
	const gchar     *account_id,
	const gchar     *room_id
){
	(void)notifier;
	(void)account_id;
	(void)room_id;
}

static void
test_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = test_notifier_show;
	iface->withdraw = test_notifier_withdraw;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestNotifier, test_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, test_notifier_iface_init))

static void
test_notifier_finalize(
	GObject *object
){
	g_free(TEST_NOTIFIER(object)->title);
	g_free(TEST_NOTIFIER(object)->body);
	G_OBJECT_CLASS(test_notifier_parent_class)->finalize(object);
}

static void
test_notifier_class_init(
	TestNotifierClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_notifier_finalize;
}

static void
test_notifier_init(
	TestNotifier *self
){
	(void)self;
}

static void
test_call_breaks_off(void)
{
	Client c;
	LatticeCall *call;
	GObject *own;
	TestNotifier *told = g_object_new(TEST_TYPE_NOTIFIER, NULL);

	if (no_font())
	{
		g_object_unref(told);
		return;
	}
	client_up(&c);
	own = c.self->notifier;
	c.self->notifier = G_OBJECT(told);

	/* looked at: the line is enough */
	lattice_lrg_set_focused(c.self, TRUE);
	call = join(&c);
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, "the call server went away");
	frames(&c, 1280, 800, 3);
	g_assert_cmpstr(c.self->status, ==, "The call ended: the call server went away");
	g_assert_cmpuint(told->shown, ==, 0);

	/* another window has the focus: a notification, with neither the room nor the reason */
	call = join(&c);
	lattice_lrg_set_focused(c.self, FALSE);
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, "secret.example is gone");
	frames(&c, 1280, 800, 3);
	g_assert_cmpuint(told->shown, ==, 1);
	g_assert_cmpstr(told->title, ==, "Your call ended");
	g_assert_null(strstr(told->body, "secret.example"));

	/* hung up is no failure */
	call = join(&c);
	lattice_lrg_set_status(c.self, "nothing");
	lattice_call_hang_up(call);
	frames(&c, 1280, 800, 3);
	g_assert_cmpstr(c.self->status, ==, "nothing");

	/* a join that fails says so itself, before or after the call is seen to be over */
	call = join(&c);
	lattice_lrg_set_status(c.self, "nothing");
	c.self->call_joining = call;
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, "no");
	frames(&c, 1280, 800, 3);
	c.self->call_joining = NULL;
	g_assert_cmpstr(c.self->status, ==, "nothing");
	call = join(&c);
	lattice_lrg_set_status(c.self, "nothing");
	c.self->call_end_told = TRUE;
	lattice_call_set_state_internal(call, LATTICE_CALL_STATE_FAILED, "no");
	frames(&c, 1280, 800, 3);
	g_assert_cmpstr(c.self->status, ==, "nothing");
	g_assert_false(c.self->call_end_told);
	g_assert_cmpuint(told->shown, ==, 1);

	c.self->notifier = own;
	g_object_unref(told);
	client_down(&c);
}

/* The window goes in the middle of a call: the leave is waited for. */
static void
test_call_left_at_the_end(void)
{
	Client c;
	g_autoptr(LatticeCall) call = NULL;

	if (no_font())
		return;
	client_up(&c);
	call = g_object_ref(join(&c));
	lattice_lrg_teardown(c.self);
	g_assert_cmpuint(c.self->leaving, ==, 1);
	lattice_lrg_finish(c.self);
	g_assert_cmpuint(c.self->leaving, ==, 0);
	g_assert_false(lattice_call_get_joined(call));
	g_clear_object(&c.self);
	g_clear_object(&c.app);
	g_clear_object(&c.config);
}

static gboolean
has_poster(
	Client              *c,
	LatticeTimelineItem *item
){
	g_autofree gchar *state = lattice_lrg_video_describe(c->self, item);

	return state != NULL && strstr(state, "poster") != NULL;
}

static void
test_poster_again(void)
{
	Client c;
	GListModel *list;
	g_autoptr(LatticeTimelineItem) item = NULL;
	GHashTableIter iter;
	gpointer key;
	g_autofree gchar *film = NULL;
	guint i;

	if (no_font())
		return;
	client_up(&c);
	g_assert_true(lattice_config_set_string(c.config, "media.video.thumbnails", "always", NULL));
	lattice_lrg_open_room(c.self, PLAIN);
	list = G_LIST_MODEL(c.self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list) && item == NULL; i++)
	{
		g_autoptr(LatticeTimelineItem) one = g_list_model_get_item(list, i);

		if (lattice_lrg_video_height(c.self, one, 300.0f) > 0.0f)
			item = g_object_ref(one);
	}
	g_assert_nonnull(item);
	/* the row has to be drawn: that is what asks */
	lrg_flow_list_scroll_to(c.self->pane->timeline_list, i - 1, 0.5f, FALSE);
	UNTIL(&c, has_poster(&c, item));
	g_hash_table_iter_init(&iter, c.self->textures);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		if (g_str_has_prefix(key, "film:"))
			film = g_strdup(key);
	g_assert_nonnull(film);
	/* many pictures later */
	g_assert_true(g_hash_table_remove(c.self->textures, film));
	UNTIL(&c, g_hash_table_contains(c.self->textures, film));
	g_assert_true(has_poster(&c, item));
	/* one that is there but could not be decoded is left alone */
	frames(&c, 1280, 800, 5);
	g_assert_true(has_poster(&c, item));
	client_down(&c);
}

static void
test_board_after_growing(void)
{
	Client c;
	GListModel *list;
	LatticeGame *game = NULL;
	LatticeLrgForm *form;
	gdouble low;
	gdouble tall;
	guint i;

	if (no_font())
		return;
	client_up(&c);
	lattice_lrg_open_room(c.self, LATTICE_DEMO_GAMES_ROOM_ID);
	frames(&c, 1280, 600, 3);
	list = G_LIST_MODEL(c.self->pane->timeline);
	for (i = 0; i < g_list_model_get_n_items(list) && game == NULL; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i);

		game = lattice_timeline_item_get_game(item);
		if (game != NULL && lattice_game_get_kind(game) != LATTICE_GAME_KIND_CHESS)
			game = NULL;
	}
	g_assert_nonnull(game);
	lattice_lrg_open_game(c.self, game, LATTICE_DEMO_GAMES_ROOM_ID);
	form = lattice_lrg_form_top(c.self);
	frames(&c, 1280, 600, 5);
	low = lattice_lrg_form_find(form->rows, "board")->height;
	/* the squares end where the row does, in the very frame the window is larger in and after */
	for (i = 0; i < 6; i++)
	{
		LatticeLrgView *view = c.self->form_view;
		gfloat top = G_MAXFLOAT;
		gfloat bottom = 0.0f;
		guint h;

		frames(&c, 1280, 1000, 1);
		for (h = 0; h < view->hits->len; h++)
		{
			const LatticeLrgHit *hit = &g_array_index(view->hits, LatticeLrgHit, h);

			if (hit->id < LATTICE_LRG_FORM_HIT || hit->id >= LATTICE_LRG_FORM_HIT + 64)
				continue;
			top = MIN(top, hit->y);
			bottom = MAX(bottom, hit->y + hit->height);
		}
		g_assert_cmpfloat(bottom, >, top);
		g_assert_cmpfloat(bottom - top, <=, (gfloat)MAX(low, lattice_lrg_form_find(form->rows, "board")->height));
		if (i == 0)
			g_assert_cmpfloat(bottom - top, <=, (gfloat)low);
	}
	tall = lattice_lrg_form_find(form->rows, "board")->height;
	g_assert_cmpfloat(tall, >, low + 100.0);
	client_down(&c);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
#ifdef LATTICE_HAVE_GST
	g_test_add_func("/lrgui-media/recording-under-call", test_recording_under_call);
	g_test_add_func("/lrgui-media/recording-fails", test_recording_fails);
#endif
	g_test_add_func("/lrgui-media/call-breaks-off", test_call_breaks_off);
	g_test_add_func("/lrgui-media/call-left-at-the-end", test_call_left_at_the_end);
	g_test_add_func("/lrgui-media/poster-again", test_poster_again);
	g_test_add_func("/lrgui-media/board-after-growing", test_board_after_growing);
	return g_test_run();
}
