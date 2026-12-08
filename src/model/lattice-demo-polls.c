/* lattice-demo-polls.c - the offline demo's polls and locations
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Part of LatticeDemoSource (`lattice --demo`): the showcase room holds a
 * running poll (Carol's release-name vote, with our own vote in it), a
 * location pin from Bob and Alice's live location on her way to the
 * meetup.  It also plays the server for the chat controllers' ::poll and
 * ::location actions: a vote moves the counts in place, ending a poll
 * shows its final results, a new poll or location appears as a row, and
 * a live share of our own appears in the room's live list.  Nothing
 * leaves the process; no map is ever fetched.
 */

#include "lattice.h"
#include "model/lattice-demo-polls-private.h"

#include <string.h>

#define DEMO_POLL_ID      "$dev-poll"
#define DEMO_LOCATION_ID  "$dev-location"
#define DEMO_SHARE_ID     "$dev-share-alice"

/* One demo poll: the LatticePoll and the votes of everyone but us. */
typedef struct
{
	LatticePoll *poll;
	GHashTable  *others;          /* answer id -> GUINT votes by others */
	guint        others_voters;
} DemoPoll;

struct _LatticeDemoPolls
{
	gchar      *own;
	GHashTable *polls;   /* event id -> DemoPoll */
	GHashTable *live;    /* room id -> GListStore of LatticeLiveLocation */
	guint       next;
};

static void
demo_poll_free(
	gpointer data
){
	DemoPoll *dp;

	dp = data;
	g_object_unref(dp->poll);
	g_hash_table_unref(dp->others);
	g_free(dp);
}

LatticeDemoPolls *
lattice_demo_polls_new(
	const gchar *own_user_id
){
	LatticeDemoPolls *self;

	self = g_new0(LatticeDemoPolls, 1);
	self->own = g_strdup(own_user_id);
	self->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, demo_poll_free);
	self->live = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self;
}

void
lattice_demo_polls_free(
	LatticeDemoPolls *self
){
	if (self == NULL)
		return;
	g_hash_table_unref(self->polls);
	g_hash_table_unref(self->live);
	g_free(self->own);
	g_free(self);
}

/* The poll's shown counts: the others' votes plus our own selection. */
static void
demo_poll_publish(
	DemoPoll *dp
){
	GListModel *answers;
	g_auto(GStrv) mine = NULL;
	guint i;
	guint n;

	mine = lattice_poll_dup_own_selections(dp->poll);
	answers = lattice_poll_get_answers(dp->poll);
	n = g_list_model_get_n_items(answers);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePollAnswer) a = g_list_model_get_item(answers, i);
		const gchar *id = lattice_poll_answer_get_id(a);
		guint count = GPOINTER_TO_UINT(g_hash_table_lookup(dp->others, id));

		if (g_strv_contains((const gchar * const *)mine, id))
			count++;
		lattice_poll_set_answer_count(dp->poll, id, count);
	}
	lattice_poll_set_state(dp->poll, dp->others_voters + (mine[0] != NULL ? 1 : 0), lattice_poll_get_ended(dp->poll),
	                       lattice_poll_get_kind(dp->poll) == LATTICE_POLL_KIND_DISCLOSED ||
	                       lattice_poll_get_ended(dp->poll));
}

/* A demo poll registered on @timeline (its start row must be posted too). */
static DemoPoll *
add_poll(
	LatticeDemoPolls     *self,
	LatticeTimelineModel *timeline,
	LatticePoll          *poll
){
	DemoPoll *dp;

	dp = g_new0(DemoPoll, 1);
	dp->poll = g_object_ref(poll);
	dp->others = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_hash_table_replace(self->polls, g_strdup(lattice_poll_get_event_id(poll)), dp);
	lattice_poll_set_can_end(poll, g_strcmp0(lattice_poll_get_sender(poll), self->own) == 0);
	demo_poll_publish(dp);
	lattice_timeline_model_set_poll(timeline, poll);
	return dp;
}

/* The room's live list, made on first use. */
static GListStore *
live_store(
	LatticeDemoPolls *self,
	const gchar      *room_id
){
	GListStore *store;

	store = g_hash_table_lookup(self->live, room_id);
	if (store == NULL)
	{
		store = g_list_store_new(LATTICE_TYPE_LIVE_LOCATION);
		g_hash_table_insert(self->live, g_strdup(room_id), store);
	}
	return store;
}

void
lattice_demo_polls_fill_showcase(
	LatticeDemoPolls     *self,
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	gint64                now_ms,
	gint64                today,
	gint64                span
){
	LatticeEventData *data;
	g_autoptr(LatticePoll) poll = NULL;
	g_autoptr(LatticeLiveLocation) share = NULL;
	g_autoptr(LatticeLocation) where = NULL;
	static const gchar * const mine[] = { "a1", NULL };
	DemoPoll *dp;

	/* Carol's poll: disclosed, six voters, our vote on the first answer */
	data = lattice_event_data_new(DEMO_POLL_ID, "@carol:lattice.demo", today + span * 86 / 100,
	                              LATTICE_TIMELINE_ITEM_KIND_POLL);
	lattice_event_data_set_sender_profile(data, "Carol Diaz", "mxc://lattice.demo/avatar-carol");
	lattice_event_data_set_body(data, "Which code name for the 0.7 release?", NULL);
	lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_VERIFIED);
	lattice_timeline_model_append_event(timeline, data);
	lattice_event_data_free(data);
	poll = lattice_poll_new(DEMO_POLL_ID, "@carol:lattice.demo", "Which code name for the 0.7 release?",
	                        LATTICE_POLL_KIND_DISCLOSED, 1);
	lattice_poll_add_answer(poll, "a1", "Ironwood");
	lattice_poll_add_answer(poll, "a2", "Kestrel");
	lattice_poll_add_answer(poll, "a3", "Lagoon");
	lattice_poll_set_own_selections(poll, mine);
	dp = add_poll(self, timeline, poll);
	g_hash_table_replace(dp->others, g_strdup("a1"), GUINT_TO_POINTER(2));
	g_hash_table_replace(dp->others, g_strdup("a2"), GUINT_TO_POINTER(1));
	g_hash_table_replace(dp->others, g_strdup("a3"), GUINT_TO_POINTER(2));
	dp->others_voters = 5;
	demo_poll_publish(dp);

	/* Bob's pin for the meetup */
	data = lattice_event_data_new(DEMO_LOCATION_ID, "@bob:matrix.org", today + span * 88 / 100,
	                              LATTICE_TIMELINE_ITEM_KIND_LOCATION);
	lattice_event_data_set_sender_profile(data, "Bob Martin", "mxc://lattice.demo/avatar-bob");
	lattice_event_data_set_body(data, "Meetup: Brandenburg Gate", NULL);
	lattice_event_data_set_geo_uri(data, "geo:52.516275,13.377704;u=25");
	lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_VERIFIED);
	lattice_timeline_model_append_event(timeline, data);
	lattice_event_data_free(data);

	/* Alice shares her live location on the way (last position 3 min ago) */
	share = lattice_live_location_new(DEMO_SHARE_ID, "@alice:lattice.demo", "Alice Chen", "On my way to the meetup",
	                                  now_ms - 12 * 60 * 1000, 45 * 60 * 1000, FALSE);
	where = lattice_location_new(52.51900, 13.38820, 15.0, NULL, NULL);
	lattice_live_location_set_position(share, where, now_ms - 3 * 60 * 1000);
	g_list_store_append(live_store(self, room_id), share);
}

GListModel *
lattice_demo_polls_get_live(
	LatticeDemoPolls *self,
	const gchar      *room_id
){
	return G_LIST_MODEL(live_store(self, room_id));
}

/* ── the pretend server ──────────────────────────────────────────────── */

static gboolean
on_poll(
	LatticeChatController *controller,
	LatticePollAction      action,
	LatticePoll           *poll,
	GStrv                  answer_ids,
	gpointer               user_data
){
	LatticeDemoPolls *self;
	DemoPoll *dp;

	self = g_object_get_data(G_OBJECT(user_data), "lattice-demo-polls");
	if (self == NULL)
		return FALSE;
	if (action == LATTICE_POLL_ACTION_START)
	{
		g_autofree gchar *id = g_strdup_printf("$demo-poll-%u", ++self->next);
		g_autoptr(LatticePoll) fresh = NULL;
		LatticeEventData *data;
		GListModel *answers;
		guint i;

		data = lattice_event_data_new(id, self->own, g_get_real_time() / 1000, LATTICE_TIMELINE_ITEM_KIND_POLL);
		lattice_event_data_set_sender_profile(data, "You", NULL);
		lattice_event_data_set_body(data, lattice_poll_get_question(poll), NULL);
		lattice_timeline_model_append_event(lattice_chat_controller_get_timeline(controller), data);
		lattice_event_data_free(data);
		fresh = lattice_poll_new(id, self->own, lattice_poll_get_question(poll), lattice_poll_get_kind(poll),
		                         lattice_poll_get_max_selections(poll));
		answers = lattice_poll_get_answers(poll);
		for (i = 0; i < g_list_model_get_n_items(answers); i++)
		{
			g_autoptr(LatticePollAnswer) a = g_list_model_get_item(answers, i);

			lattice_poll_add_answer(fresh, lattice_poll_answer_get_id(a), lattice_poll_answer_get_text(a));
		}
		add_poll(self, lattice_chat_controller_get_timeline(controller), fresh);
		return TRUE;
	}
	dp = g_hash_table_lookup(self->polls, lattice_poll_get_event_id(poll));
	if (dp == NULL)
		return FALSE;
	if (action == LATTICE_POLL_ACTION_VOTE)
		lattice_poll_set_own_selections(dp->poll, (const gchar * const *)answer_ids);
	else
		lattice_poll_set_state(dp->poll, lattice_poll_get_n_voters(dp->poll), TRUE, TRUE);
	demo_poll_publish(dp);
	return TRUE;
}

static gboolean
on_location(
	LatticeChatController *controller,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms,
	gpointer               user_data
){
	LatticeDemoPolls *self;
	GListStore *store;
	gint64 now;
	guint i;

	self = g_object_get_data(G_OBJECT(user_data), "lattice-demo-polls");
	if (self == NULL)
		return FALSE;
	now = g_get_real_time() / 1000;
	store = live_store(self, lattice_chat_controller_get_room_id(controller));
	switch (action)
	{
	case LATTICE_LOCATION_ACTION_SHARE:
	{
		g_autofree gchar *id = g_strdup_printf("$demo-location-%u", ++self->next);
		g_autofree gchar *geo = lattice_location_dup_geo_uri(location);
		g_autofree gchar *body = lattice_location_describe(location);
		LatticeEventData *data;

		data = lattice_event_data_new(id, self->own, now, LATTICE_TIMELINE_ITEM_KIND_LOCATION);
		lattice_event_data_set_sender_profile(data, "You", NULL);
		lattice_event_data_set_body(data, lattice_location_get_description(location) != NULL
		                                  ? lattice_location_get_description(location) : body, NULL);
		lattice_event_data_set_geo_uri(data, geo);
		lattice_timeline_model_append_event(lattice_chat_controller_get_timeline(controller), data);
		lattice_event_data_free(data);
		return TRUE;
	}
	case LATTICE_LOCATION_ACTION_START_LIVE:
	{
		g_autofree gchar *id = g_strdup_printf("$demo-share-%u", ++self->next);
		g_autoptr(LatticeLiveLocation) share = NULL;

		share = lattice_live_location_new(id, self->own, "You", description, now, duration_ms, TRUE);
		if (location != NULL)
			lattice_live_location_set_position(share, location, now);
		g_list_store_append(store, share);
		return TRUE;
	}
	case LATTICE_LOCATION_ACTION_UPDATE_LIVE:
	case LATTICE_LOCATION_ACTION_STOP_LIVE:
	default:
		for (i = g_list_model_get_n_items(G_LIST_MODEL(store)); i > 0; i--)
		{
			g_autoptr(LatticeLiveLocation) share = g_list_model_get_item(G_LIST_MODEL(store), i - 1);

			if (!lattice_live_location_get_own(share))
				continue;
			if (action == LATTICE_LOCATION_ACTION_UPDATE_LIVE)
				lattice_live_location_set_position(share, location, now);
			else
				g_list_store_remove(store, i - 1);
			return TRUE;
		}
		/* no own share: like the server, there is nothing to update */
		return TRUE;
	}
}

void
lattice_demo_polls_attach(
	LatticeDemoPolls      *self,
	GObject               *owner,
	LatticeChatController *controller
){
	g_object_set_data(owner, "lattice-demo-polls", self);
	g_signal_connect_object(controller, "poll", G_CALLBACK(on_poll), owner, 0);
	g_signal_connect_object(controller, "location", G_CALLBACK(on_location), owner, 0);
}
