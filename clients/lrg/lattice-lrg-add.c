/* lattice-lrg-add.c - what else can go into a conversation: files, a poll, a place, a game; and sticker packs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The composer's "+" (M-x add), and the pages behind it.  A page keeps the
 * chat controller of the conversation it was opened in: that is where its
 * poll or its place goes, whichever room is shown by then.  What is typed is
 * handed to the library as it is, which checks and sends it.
 */

#include "lattice-lrg-private.h"

#include "../lattice-locate-client.h"

#include <string.h>

/* The longest a place is shared live, in minutes, and what is offered first */
#define LIVE_MINUTES     (LATTICE_LIVE_LOCATION_MAX_MS / 60000)
#define LIVE_MINUTES_NOW (15)

/* ── a poll ───────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeChatController *controller;
	gchar                 *question;
	GPtrArray             *answers;    /* the last one is empty: for the next */
	gboolean               hidden;
	guint                  votes;
	gchar                 *sessions;   /* the unverified ones the question names */
} Poll;

static void
poll_free(
	gpointer data
){
	Poll *p = data;

	g_object_unref(p->controller);
	g_free(p->question);
	g_free(p->sessions);
	g_ptr_array_unref(p->answers);
	g_free(p);
}

static guint
poll_written(
	Poll *p
){
	guint n = 0;
	guint i;

	for (i = 0; i < p->answers->len; i++)
		if (*(const gchar *)g_ptr_array_index(p->answers, i) != '\0')
			n++;
	return n;
}

static void
poll_fill(
	LatticeLrgForm *form
){
	Poll *p = form->data;
	guint written = poll_written(p);
	g_autofree gchar *votes = NULL;
	LatticeLrgFormRow *row;
	guint i;

	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "question", "Question", NULL, p->question)->draft = TRUE;
	for (i = 0; i < p->answers->len; i++)
	{
		g_autofree gchar *id = g_strdup_printf("answer:%u", i);
		g_autofree gchar *title = g_strdup_printf("Answer %u", i + 1);

		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, id, title, NULL, g_ptr_array_index(p->answers, i))->draft = TRUE;
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "hidden", "Hide the results until the poll ends", NULL,
	                           p->hidden ? "true" : "false");
	p->votes = CLAMP(p->votes, 1, MAX(1, written));
	votes = g_strdup_printf("%u", p->votes);
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "votes", "Answers a person may choose", NULL, votes);
	row->min = 1.0;
	row->max = MAX(1, written);
	row->step = 1.0;
	row->draft = TRUE;
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "create", "Ask the room", NULL, "Create");
	row->enabled = *p->question != '\0' && written >= LATTICE_POLL_MIN_ANSWERS;
}

static void
poll_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Poll *p = form->data;
	guint at;

	if (strcmp(id, "question") == 0)
	{
		g_free(p->question);
		p->question = g_strstrip(g_strdup(value));
	}
	else if (strcmp(id, "hidden") == 0)
		p->hidden = strcmp(value, "true") == 0;
	else if (strcmp(id, "votes") == 0)
		p->votes = (guint)MAX(1, atoi(value));
	else if (g_str_has_prefix(id, "answer:") && (at = (guint)atoi(id + 7)) < p->answers->len)
	{
		g_free(g_ptr_array_index(p->answers, at));
		g_ptr_array_index(p->answers, at) = g_strdup(value);
		lattice_lrg_poll_answers_settle(p->answers);
	}
	lattice_lrg_form_update(form);
}

static void poll_act(LatticeLrgForm *form, const gchar *id);
static void place_act(LatticeLrgForm *form, const gchar *id);

/* "Send anyway" for the poll of the form @user_data (the question goes with it). */
static void
on_poll_anyway(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;

	(void)self;
	if (!yes)
		return;
	(void)lattice_chat_controller_accept_unverified_seen(((Poll *)form->data)->controller, ((Poll *)form->data)->sessions);
	poll_act(form, "create");
}

static void
poll_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Poll *p = form->data;
	g_autoptr(GPtrArray) texts = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	guint i;

	(void)id;
	for (i = 0; i < p->answers->len; i++)
		if (*(gchar *)g_ptr_array_index(p->answers, i) != '\0')
			g_ptr_array_add(texts, g_ptr_array_index(p->answers, i));
	g_ptr_array_add(texts, NULL);
	if (lattice_chat_controller_send_poll(p->controller, p->question, (const gchar * const *)texts->pdata,
	                                      p->hidden ? LATTICE_POLL_KIND_UNDISCLOSED : LATTICE_POLL_KIND_DISCLOSED, p->votes, &error))
		lattice_lrg_close_form(form);
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_free(p->sessions);
		p->sessions = g_strdup(lattice_chat_controller_get_unverified_key(p->controller));
		lattice_lrg_ask_full(form, "Send to unverified devices?", error->message, "Send anyway", on_poll_anyway, form, NULL);
	}
	else
		lattice_lrg_form_say(form, error->message);
}

static const LatticeLrgFormFuncs poll_funcs = { .name = "new-poll", .fill = poll_fill, .set = poll_set, .act = poll_act };

/* Polls and places belong to the room: threads show neither. */
static gboolean
in_a_room(
	LatticeLrgBackend *self,
	const gchar       *what
){
	g_autofree gchar *text = NULL;

	if (self->pane->controller == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return FALSE;
	}
	if (self->pane->thread_root == NULL)
		return TRUE;
	text = g_strdup_printf("%s from the room, not from a thread", what);
	lattice_lrg_set_status(self, text);
	return FALSE;
}

void
lattice_lrg_open_new_poll(
	LatticeLrgBackend *self
){
	Poll *p;
	LatticeLrgForm *form;

	if (!in_a_room(self, "Start polls"))
		return;
	p = g_new0(Poll, 1);
	p->controller = g_object_ref(self->pane->controller);
	p->question = g_strdup("");
	p->answers = g_ptr_array_new_with_free_func(g_free);
	p->votes = 1;
	lattice_lrg_poll_answers_settle(p->answers);
	form = lattice_lrg_open_form(self, &poll_funcs, "New poll", p, poll_free);
	if (form != NULL)
		form->small = TRUE;
}

/* ── a place ──────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeChatController *controller;
	LatticeLocator        *locator;
	gchar                 *where;
	gchar                 *what;
	gboolean               live;
	guint                  minutes;
	gchar                 *sessions;   /* the unverified ones the question names */
} Place;

static void
place_free(
	gpointer data
){
	Place *p = data;

	lattice_locator_free(p->locator);
	g_object_unref(p->controller);
	g_free(p->where);
	g_free(p->what);
	g_free(p->sessions);
	g_free(p);
}

static void
place_fill(
	LatticeLrgForm *form
){
	Place *p = form->data;
	g_autofree gchar *minutes = g_strdup_printf("%u", p->minutes);
	LatticeLrgFormRow *row;

	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "where", "Latitude and longitude",
	                     "For example 52.5163, 13.3777. No map is loaded: the room gets a link it can open.", p->where)->draft = TRUE;
	if (lattice_locator_can_ask(p->locator))
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "locate", "Where this computer is",
		                           "Your desktop is asked once, and may ask you.", "Use my location");
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "what", "Description", "If you like.", p->what)->draft = TRUE;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "live", "Share it live",
	                           "The others see the position until the time runs out, or you stop it.", p->live ? "true" : "false");
	if (p->live)
	{
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "minutes", "For how many minutes", NULL, minutes);
		row->min = 1.0;
		row->max = LIVE_MINUTES;
		row->step = 1.0;
		row->draft = TRUE;
	}
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "share", "Send it to the room", NULL, "Share");
	/* a live one may start without a first position */
	row->enabled = p->live || *p->where != '\0';
}

static void
place_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Place *p = form->data;

	if (strcmp(id, "where") == 0)
	{
		g_free(p->where);
		p->where = g_strstrip(g_strdup(value));
	}
	else if (strcmp(id, "what") == 0)
	{
		g_free(p->what);
		p->what = g_strstrip(g_strdup(value));
	}
	else if (strcmp(id, "live") == 0)
		p->live = strcmp(value, "true") == 0;
	else if (strcmp(id, "minutes") == 0)
		p->minutes = (guint)CLAMP(atoi(value), 1, LIVE_MINUTES);
	lattice_lrg_form_update(form);
}

/* "Send anyway" for the place of the form @user_data. */
static void
on_place_anyway(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;

	(void)self;
	if (!yes)
		return;
	(void)lattice_chat_controller_accept_unverified_seen(((Place *)form->data)->controller, ((Place *)form->data)->sessions);
	place_act(form, "send");
}

static void
place_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Place *p = form->data;
	const gchar *what = *p->what != '\0' ? p->what : NULL;
	g_autoptr(LatticeLocation) location = NULL;
	g_autoptr(GError) error = NULL;
	gboolean sent = FALSE;

	if (strcmp(id, "locate") == 0)
	{
		lattice_locator_ask(p->locator);
		lattice_lrg_form_say(form, "Asking your desktop\xe2\x80\xa6");
		lattice_lrg_form_update(form);
		return;
	}
	if (*p->where != '\0' || !p->live)
		location = lattice_location_parse_coordinates(p->where, what, &error);
	if (error == NULL)
		sent = p->live ? lattice_chat_controller_start_live_location(p->controller, what, (gint64)p->minutes * 60 * 1000, location, &error)
		               : lattice_chat_controller_share_location(p->controller, location, &error);
	if (sent)
		lattice_lrg_close_form(form);
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_free(p->sessions);
		p->sessions = g_strdup(lattice_chat_controller_get_unverified_key(p->controller));
		lattice_lrg_ask_full(form, "Send to unverified devices?", error->message, "Send anyway", on_place_anyway, form, NULL);
	}
	else
		lattice_lrg_form_say(form, error->message);
}

static const LatticeLrgFormFuncs place_funcs = { .name = "share-place", .fill = place_fill, .set = place_set, .act = place_act };

static void
on_portal(
	gpointer user_data
){
	lattice_lrg_form_update(user_data);
	lattice_lrg_wake(((LatticeLrgForm *)user_data)->self);
}

static void
on_located(
	const gchar *coordinates,
	gpointer     user_data
){
	LatticeLrgForm *form = user_data;
	Place *p = form->data;

	if (coordinates != NULL)
	{
		g_free(p->where);
		p->where = g_strdup(coordinates);
	}
	lattice_lrg_form_say(form, coordinates != NULL ? NULL : "Your location is not available; type the coordinates instead");
	lattice_lrg_form_update(form);
	lattice_lrg_wake(form->self);
}

void
lattice_lrg_open_share_place(
	LatticeLrgBackend *self
){
	Place *p;
	LatticeLrgForm *form;

	if (!in_a_room(self, "Share places"))
		return;
	p = g_new0(Place, 1);
	p->controller = g_object_ref(self->pane->controller);
	p->where = g_strdup("");
	p->what = g_strdup("");
	p->minutes = LIVE_MINUTES_NOW;
	form = lattice_lrg_open_form(self, &place_funcs, "Share a place", p, place_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	/* freed with the page: it never outlives what it answers to */
	p->locator = lattice_locator_new(NULL, on_portal, on_located, form);
}

/* ── sticker packs ────────────────────────────────────────────────────── */

typedef struct
{
	gchar     *room_id;      /* where a pack of this computer can be put, or NULL */
	GPtrArray *packs;        /* those the page shows, in its order */
} Packs;

static void
packs_free(
	gpointer data
){
	Packs *p = data;

	g_free(p->room_id);
	g_ptr_array_unref(p->packs);
	g_free(p);
}

static void
packs_fill(
	LatticeLrgForm *form
){
	LatticeApp *app = form->self->app;
	Packs *p = form->data;
	LatticeAccount *account = lattice_app_get_active_account(app);
	g_autoptr(GListModel) packs = lattice_app_get_sticker_packs(app, p->room_id,
	                                                            LATTICE_STICKER_USAGE_STICKER | LATTICE_STICKER_USAGE_EMOTICON);
	guint i;

	g_ptr_array_set_size(p->packs, 0);
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		LatticeStickerPack *pack = g_list_model_get_item(packs, i);
		LatticeStickerPackSource source = lattice_sticker_pack_get_source(pack);
		g_autofree gchar *publish = g_strdup_printf("publish:%u", i);
		g_autofree gchar *here = g_strdup_printf("here:%u", i);
		g_autofree gchar *everywhere = g_strdup_printf("everywhere:%u", i);
		g_autofree gchar *delete = g_strdup_printf("delete:%u", i);
		LatticeLrgFormRow *row;

		g_ptr_array_add(p->packs, pack);
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, lattice_sticker_pack_get_display_name(pack),
		                           source == LATTICE_STICKER_PACK_SOURCE_LOCAL ? "On this computer."
		                           : source == LATTICE_STICKER_PACK_SOURCE_USER ? "Your account's: on every device." : "A room's.", NULL);
		/* the demo has nowhere to publish to */
		if (account == NULL)
			continue;
		if (source == LATTICE_STICKER_PACK_SOURCE_LOCAL)
		{
			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, publish, "Use it on every device",
			                           "Puts it into your account, in place of the one there.", "Publish");
			if (p->room_id != NULL && lattice_account_can_publish_room_pack(account, p->room_id))
				(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, here, "Give it to this room", "For everybody in it.",
				                           "Publish");
		}
		else if (source == LATTICE_STICKER_PACK_SOURCE_ROOM)
		{
			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, everywhere, "Offer it in every room", NULL,
			                           lattice_account_get_emote_room_enabled(account, lattice_sticker_pack_get_room_id(pack),
			                                                                  lattice_sticker_pack_get_state_key(pack)) ? "true" : "false");
			if (lattice_account_can_publish_room_pack(account, lattice_sticker_pack_get_room_id(pack)))
			{
				row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, delete, "Take it from its room",
				                           "Its stickers and emoji disappear for everybody there.", "Delete\xe2\x80\xa6");
				row->danger = TRUE;
			}
		}
	}
	if (p->packs->len == 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
		                           "No packs yet. Put one into ~/.local/share/lattice/stickers, or open a room that has one.", NULL, NULL);
}

/* The pack a row is about, with a reference, or NULL. */
static LatticeStickerPack *
pack_of(
	LatticeLrgForm *form,
	const gchar    *id
){
	Packs *p = form->data;
	const gchar *number = strchr(id, ':');
	guint at = number != NULL ? (guint)atoi(number + 1) : G_MAXUINT;

	return at < p->packs->len ? g_object_ref(g_ptr_array_index(p->packs, at)) : NULL;
}

static void
on_published(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_account_publish_sticker_pack_finish(LATTICE_ACCOUNT(source), result, &error)
	                     ? "Done" : error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_everywhere(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_account_set_emote_room_enabled_finish(LATTICE_ACCOUNT(source), result, &error)
	                     ? "Saved" : error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
packs_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);
	g_autoptr(LatticeStickerPack) pack = pack_of(form, id);

	if (account == NULL || pack == NULL)
		return;
	lattice_account_set_emote_room_enabled_async(account, lattice_sticker_pack_get_room_id(pack),
	                                             lattice_sticker_pack_get_state_key(pack), strcmp(value, "true") == 0, NULL,
	                                             on_everywhere, lattice_lrg_form_ref(form));
}

typedef struct
{
	LatticeLrgForm     *form;
	LatticeAccount     *account;     /* the one that was asked about */
	LatticeStickerPack *pack;
} Deleting;

static void
deleting_free(
	gpointer data
){
	Deleting *d = data;

	lattice_lrg_form_unref(d->form);
	g_object_unref(d->account);
	g_object_unref(d->pack);
	g_free(d);
}

static void
on_delete(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Deleting *d = user_data;

	(void)self;
	(void)yes;
	lattice_account_delete_room_pack_async(d->account, lattice_sticker_pack_get_room_id(d->pack),
	                                       lattice_sticker_pack_get_state_key(d->pack), NULL, on_published,
	                                       lattice_lrg_form_ref(d->form));
	deleting_free(d);
}

static void
packs_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);
	g_autoptr(LatticeStickerPack) pack = pack_of(form, id);
	Packs *p = form->data;

	if (account == NULL || pack == NULL)
		return;
	if (g_str_has_prefix(id, "delete:"))
	{
		Deleting *d = g_new0(Deleting, 1);

		d->form = lattice_lrg_form_ref(form);
		d->account = g_object_ref(account);
		d->pack = g_steal_pointer(&pack);
		lattice_lrg_ask_full(form, "Delete this pack?", "Its stickers and emoji disappear for everybody in the room.", "Delete", on_delete,
		                     d, deleting_free);
		return;
	}
	lattice_lrg_form_say(form, "Uploading its pictures\xe2\x80\xa6");
	lattice_account_publish_sticker_pack_async(account, pack, g_str_has_prefix(id, "here:") ? p->room_id : NULL,
	                                           lattice_sticker_pack_get_id(pack), NULL, on_published, lattice_lrg_form_ref(form));
}

static const LatticeLrgFormFuncs packs_funcs = { .name = "sticker-packs", .fill = packs_fill, .set = packs_set, .act = packs_act };

void
lattice_lrg_open_sticker_packs(
	LatticeLrgBackend *self
){
	Packs *p = g_new0(Packs, 1);

	p->room_id = g_strdup(self->pane->room_id);
	p->packs = g_ptr_array_new_with_free_func(g_object_unref);
	(void)lattice_lrg_open_form(self, &packs_funcs, "Sticker packs", p, packs_free);
}

/* ── later ────────────────────────────────────────────────────────────── */

static const struct { const gchar *id; const gchar *title; } whens[] = {
	{ "30m", "In 30 minutes" }, { "1h", "In an hour" }, { "tomorrow 9:00", "Tomorrow at 9:00" }, { "mon 9:00", "Monday at 9:00" }
};

static void
later_fill(
	LatticeLrgForm *form
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(whens); i++)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, whens[i].id, whens[i].title, NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "when", "Or at", "18:30, fri 9:00, 2026-12-24 18:00", NULL);
}

static void later_at(LatticeLrgForm *form, const gchar *when);

typedef struct
{
	LatticeLrgForm *form;
	gchar          *when;
	gchar          *sessions;   /* the unverified ones the question names */
} LaterAsk;

static void
later_ask_free(
	gpointer data
){
	g_free(((LaterAsk *)data)->when);
	g_free(((LaterAsk *)data)->sessions);
	g_free(data);
}

/* "Send anyway" for the message that is to go later. */
static void
on_later_anyway(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LaterAsk *ask = user_data;

	(void)self;
	if (yes)
	{
		(void)lattice_chat_controller_accept_unverified_seen(ask->form->data, ask->sessions);
		later_at(ask->form, ask->when);
	}
	later_ask_free(ask);
}

/* Puts what is written away until @when. */
static void
later_at(
	LatticeLrgForm *form,
	const gchar    *when
){
	LatticeLrgBackend *self = form->self;
	LatticeChatController *controller = form->data;
	LatticeLrgPane *pane = lattice_lrg_pane_with(self, controller);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *rest = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;

	if (pane == NULL)
		return;
	if (!lattice_when_parse(when, now, &at, &rest, &error))
	{
		lattice_lrg_form_say(form, error->message);
		return;
	}
	if (rest != NULL && *g_strstrip(rest) != '\0')
	{
		lattice_lrg_form_say(form, "Only the time goes here");
		return;
	}
	text = g_strstrip(g_strdup(lrg_text_area_get_text(pane->entry)));
	if (!lattice_chat_controller_schedule_text(controller, text, g_date_time_to_unix(at) * 1000, &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			LaterAsk *ask = g_new0(LaterAsk, 1);

			ask->form = form;
			ask->when = g_strdup(when);
			ask->sessions = g_strdup(lattice_chat_controller_get_unverified_key(controller));
			lattice_lrg_ask_full(form, "Send to unverified devices?", error->message, "Send anyway", on_later_anyway, ask,
			                     later_ask_free);
			return;
		}
		lattice_lrg_form_say(form, error->message);
		return;
	}
	lrg_text_area_replace_range(pane->entry, 0, G_MAXSIZE, "");
	lattice_app_set_typing(self->app, pane->room_id, FALSE);
	said = lattice_when_describe(at, now);
	line = g_strdup_printf("Scheduled for %s", said);
	lattice_lrg_close_form(form);
	lattice_lrg_set_status(self, line);
}

static void
later_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	(void)id;
	if (*value != '\0')
		later_at(form, value);
}

static const LatticeLrgFormFuncs later_funcs = { .name = "send-later", .fill = later_fill, .set = later_set, .act = later_at };

void
lattice_lrg_open_send_later(
	LatticeLrgBackend *self
){
	g_autofree gchar *text = self->pane->controller != NULL ? g_strstrip(g_strdup(lrg_text_area_get_text(self->pane->entry))) : NULL;
	LatticeLrgForm *form;

	if (text == NULL || *text == '\0')
	{
		lattice_lrg_set_status(self, text == NULL ? "Open a room first" : "Write the message first, then choose when to send it");
		return;
	}
	form = lattice_lrg_open_form(self, &later_funcs, "Send later", g_object_ref(self->pane->controller), g_object_unref);
	if (form != NULL)
		form->small = TRUE;
}

/* ── "+" ──────────────────────────────────────────────────────────────── */

static void
add_fill(
	LatticeLrgForm *form
){
	gboolean room = form->self->pane->thread_root == NULL;
	LatticeLrgFormRow *row;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "files", "Files", "Pictures, videos, documents.", NULL);
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "poll", "A poll",
	                           room ? "A question, and answers to choose from." : "From the room, not from a thread.", NULL);
	row->enabled = room;
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "place", "A place",
	                           room ? "Once, or live for a while." : "From the room, not from a thread.", NULL);
	row->enabled = room;
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "game", "A game",
	                           room ? "Chess, Battleship, blackjack, hold'em." : "From the room, not from a thread.", NULL);
	row->enabled = room;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "later", "Send later", "What is written, at a time you choose.", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "packs", "Sticker packs", "Publish yours, or use a room's everywhere.",
	                           NULL);
}

static void
add_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	g_autofree gchar *what = g_strdup(id);

	lattice_lrg_close_form(form);
	if (strcmp(what, "files") == 0)
		lattice_lrg_attach_choose(self);
	else if (strcmp(what, "poll") == 0)
		lattice_lrg_open_new_poll(self);
	else if (strcmp(what, "place") == 0)
		lattice_lrg_open_share_place(self);
	else if (strcmp(what, "game") == 0)
		lattice_lrg_open_new_game(self);
	else if (strcmp(what, "later") == 0)
		lattice_lrg_open_send_later(self);
	else
		lattice_lrg_open_sticker_packs(self);
}

static const LatticeLrgFormFuncs add_funcs = { .name = "add", .fill = add_fill, .act = add_act };

void
lattice_lrg_open_add(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form;

	if (self->pane->controller == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return;
	}
	form = lattice_lrg_open_form(self, &add_funcs, "Add", NULL, NULL);
	if (form != NULL)
		form->small = TRUE;
}
