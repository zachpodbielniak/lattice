/* lattice-bridge-polls.c - one room's polls and live locations, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Polls (MSC3381).  matrix-glib counts the votes: for every poll start
 * the timeline shows, the room's MatrixPollTally (it follows the room's
 * timeline: responses, ends, the rules of who may end a poll and when
 * results are visible) becomes a LatticePoll, registered on the room's
 * LatticeTimelineModel so the start row carries it.  The tally's
 * ::changed updates the LatticePoll in place, which redraws the row.
 * Whether the own user may end the poll is decided here: its creator,
 * or anyone allowed to redact other people's events.
 *
 * Live location (MSC3489).  The running shares are the room's
 * beacon_info state (matrix_room_get_live_locations()); positions are
 * beacon events in the timeline, remembered per share (newest wins) and
 * applied to the share's LatticeLiveLocation.  The list is rebuilt when
 * beacon_info state changes and keeps the objects of shares that still
 * run, so their positions survive.
 *
 * Sending.  The chat controller's ::poll and ::location actions arrive
 * here, already validated by the library: starts, votes and ends go
 * through matrix_room_send_poll_*(), a pin through
 * matrix_room_send_location_asset(), live shares through
 * matrix_room_start_live_location_async() / _send_beacon() /
 * _stop_live_location_async().  Failures are reported on the account
 * (LatticeAccount::action-failed), one plain line, never content.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-bridge-polls-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

typedef struct
{
	LatticePoll     *poll;
	MatrixPollTally *tally;
	gulong           changed_id;
} PollLink;

typedef struct
{
	gchar  *geo_uri;
	gint64  ts;
} Position;

struct _LatticeBridgePolls
{
	LatticeAccount       *account;    /* not a reference: the account owns the bridge */
	MatrixRoom           *room;       /* ref */
	gchar                *own;
	LatticeTimelineModel *main;       /* the room's model, or NULL (not a reference) */
	GHashTable           *polls;      /* start event id -> PollLink */
	GListStore           *live;       /* LatticeLiveLocation */
	GHashTable           *positions;  /* share id -> Position (newest beacon) */
	gboolean              live_built;
	gchar                *own_share;  /* the own running share's id, if known */
	GCancellable         *cancellable;
};

static void
poll_link_free(
	gpointer data
){
	PollLink *link;

	link = data;
	g_clear_signal_handler(&link->changed_id, link->tally);
	g_clear_object(&link->tally);
	g_clear_object(&link->poll);
	g_free(link);
}

static void
position_free(
	gpointer data
){
	Position *p;

	p = data;
	g_free(p->geo_uri);
	g_free(p);
}

/* Reports a failed send on the account, one clean line. */
static void
report(
	LatticeBridgePolls *self,
	const gchar        *what,
	const GError       *error
){
	g_autofree gchar *line = lattice_convert_clean_line(error != NULL ? error->message : "failed", 160);
	g_autofree gchar *text = g_strdup_printf("%s: %s", what, line);

	if (self->account != NULL)
		lattice_account_report_internal(self->account, text);
}

LatticeBridgePolls *
lattice_bridge_polls_new(
	LatticeAccount *account,
	MatrixRoom     *room,
	const gchar    *own_user_id
){
	LatticeBridgePolls *self;

	self = g_new0(LatticeBridgePolls, 1);
	self->account = account;
	self->room = g_object_ref(room);
	self->own = g_strdup(own_user_id);
	self->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, poll_link_free);
	self->live = g_list_store_new(LATTICE_TYPE_LIVE_LOCATION);
	self->positions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, position_free);
	self->cancellable = g_cancellable_new();
	return self;
}

void
lattice_bridge_polls_free(
	LatticeBridgePolls *self
){
	if (self == NULL)
		return;
	g_cancellable_cancel(self->cancellable);
	g_object_unref(self->cancellable);
	g_hash_table_unref(self->polls);
	g_hash_table_unref(self->positions);
	g_object_unref(self->live);
	g_object_unref(self->room);
	g_free(self->own);
	g_free(self->own_share);
	g_free(self);
}

/* ── polls ───────────────────────────────────────────────────────────── */

/* Copies the tally into the LatticePoll (which emits ::changed once per change). */
static void
sync_poll(
	LatticeBridgePolls *self,
	PollLink           *link
){
	GListModel *answers;
	g_auto(GStrv) mine = NULL;
	guint i;
	guint n;
	gboolean can_end;

	answers = lattice_poll_get_answers(link->poll);
	n = g_list_model_get_n_items(answers);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePollAnswer) a = g_list_model_get_item(answers, i);

		lattice_poll_set_answer_count(link->poll, lattice_poll_answer_get_id(a),
		                              matrix_poll_tally_get_count(link->tally, lattice_poll_answer_get_id(a)));
	}
	mine = matrix_poll_tally_get_my_selections(link->tally);
	lattice_poll_set_own_selections(link->poll, (const gchar * const *)mine);
	lattice_poll_set_state(link->poll, matrix_poll_tally_get_n_voters(link->tally),
	                       matrix_poll_tally_is_ended(link->tally), matrix_poll_tally_get_results_visible(link->tally));
	/* MSC3381: the creator, or whoever may redact other people's events */
	can_end = g_strcmp0(lattice_poll_get_sender(link->poll), self->own) == 0 ||
	          matrix_room_can_user(self->room, self->own, MATRIX_ROOM_ACTION_REDACT_OTHERS, NULL);
	lattice_poll_set_can_end(link->poll, can_end);
}

static void
on_tally_changed(
	MatrixPollTally *tally,
	gpointer         user_data
){
	PollLink *link;
	LatticeBridgePolls *self;

	link = user_data;
	self = g_object_get_data(G_OBJECT(tally), "lattice-bridge-polls");
	if (self != NULL)
		sync_poll(self, link);
}

static void
on_tally_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	/* the history (/relations) is a bonus: the live tally already counts */
	if (!matrix_poll_tally_load_finish(MATRIX_POLL_TALLY(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_debug("poll history: %s", error->message);
}

/* The LatticePoll for a poll start event, made once and registered on the model. */
static void
ensure_poll(
	LatticeBridgePolls   *self,
	MatrixEvent          *event,
	MatrixPollStartEvent *start
){
	PollLink *link;
	const gchar *event_id;
	g_auto(GStrv) ids = NULL;
	MatrixPollTally *tally;
	guint i;

	event_id = matrix_event_get_event_id(event);
	if (event_id == NULL || matrix_event_is_local_echo(event))
		return;
	link = g_hash_table_lookup(self->polls, event_id);
	if (link == NULL)
	{
		tally = matrix_room_get_poll_tally(self->room, event_id);
		if (tally == NULL)
			return;
		link = g_new0(PollLink, 1);
		link->tally = tally;
		link->poll = lattice_poll_new(event_id, matrix_event_get_sender(event),
		                              matrix_poll_start_event_get_question(start),
		                              matrix_poll_start_event_get_kind(start) == MATRIX_POLL_KIND_UNDISCLOSED
		                              ? LATTICE_POLL_KIND_UNDISCLOSED : LATTICE_POLL_KIND_DISCLOSED,
		                              matrix_poll_start_event_get_max_selections(start));
		ids = matrix_poll_start_event_get_answer_ids(start);
		for (i = 0; ids != NULL && ids[i] != NULL; i++)
			lattice_poll_add_answer(link->poll, ids[i], matrix_poll_start_event_get_answer_text(start, ids[i]));
		g_object_set_data(G_OBJECT(tally), "lattice-bridge-polls", self);
		link->changed_id = g_signal_connect(tally, "changed", G_CALLBACK(on_tally_changed), link);
		g_hash_table_insert(self->polls, g_strdup(event_id), link);
		sync_poll(self, link);
		matrix_poll_tally_load_async(tally, self->cancellable, on_tally_loaded, NULL);
	}
	if (self->main != NULL)
		lattice_timeline_model_set_poll(self->main, link->poll);
}

void
lattice_bridge_polls_attach_main(
	LatticeBridgePolls   *self,
	LatticeTimelineModel *timeline
){
	GHashTableIter it;
	gpointer value;

	self->main = timeline;
	g_hash_table_iter_init(&it, self->polls);
	while (g_hash_table_iter_next(&it, NULL, &value))
		lattice_timeline_model_set_poll(timeline, ((PollLink *)value)->poll);
}

/* ── live location ───────────────────────────────────────────────────── */

/* Applies the newest known beacon of @share to it. */
static void
apply_position(
	LatticeBridgePolls  *self,
	LatticeLiveLocation *share
){
	Position *p;
	g_autoptr(LatticeLocation) location = NULL;

	p = g_hash_table_lookup(self->positions, lattice_live_location_get_share_id(share));
	if (p == NULL)
		return;
	location = lattice_location_new_from_geo_uri(p->geo_uri, NULL, NULL);
	if (location != NULL)
		lattice_live_location_set_position(share, location, p->ts);
}

/* Remembers a beacon (newest per share wins) and updates its share. */
static void
note_beacon(
	LatticeBridgePolls *self,
	MatrixBeaconEvent  *beacon
){
	const gchar *share_id;
	const gchar *geo;
	Position *p;
	gint64 ts;
	guint i;
	guint n;

	share_id = matrix_beacon_event_get_beacon_info_id(beacon);
	geo = matrix_beacon_event_get_geo_uri(beacon);
	if (share_id == NULL || geo == NULL)
		return;
	ts = matrix_beacon_event_get_ts(beacon);
	if (ts <= 0)
		ts = matrix_event_get_origin_server_ts(MATRIX_EVENT(beacon));
	p = g_hash_table_lookup(self->positions, share_id);
	if (p != NULL && p->ts > ts)
		return;
	if (p == NULL)
	{
		p = g_new0(Position, 1);
		g_hash_table_insert(self->positions, g_strdup(share_id), p);
	}
	g_free(p->geo_uri);
	p->geo_uri = g_strdup(geo);
	p->ts = ts;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->live));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeLiveLocation) share = g_list_model_get_item(G_LIST_MODEL(self->live), i);

		if (g_strcmp0(lattice_live_location_get_share_id(share), share_id) == 0)
			apply_position(self, share);
	}
}

/* Rebuilds the list of running shares from the room's beacon_info state. */
static void
rebuild_live(
	LatticeBridgePolls *self
){
	g_autoptr(GListModel) infos = NULL;
	g_autoptr(GPtrArray) next = NULL;
	guint i;
	guint n;

	infos = matrix_room_get_live_locations(self->room);
	next = g_ptr_array_new_with_free_func(g_object_unref);
	g_clear_pointer(&self->own_share, g_free);
	n = (infos != NULL) ? g_list_model_get_n_items(infos) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixBeaconInfoEvent) info = g_list_model_get_item(infos, i);
		LatticeLiveLocation *share;
		const gchar *share_id;
		const gchar *user;
		guint j;

		share_id = matrix_event_get_event_id(MATRIX_EVENT(info));
		user = matrix_event_get_sender(MATRIX_EVENT(info));
		if (share_id == NULL || user == NULL)
			continue;
		share = NULL;
		for (j = 0; j < g_list_model_get_n_items(G_LIST_MODEL(self->live)); j++)
		{
			LatticeLiveLocation *old = g_list_model_get_item(G_LIST_MODEL(self->live), j);

			if (g_strcmp0(lattice_live_location_get_share_id(old), share_id) == 0)
			{
				share = old;
				break;
			}
			g_object_unref(old);
		}
		if (share == NULL)
		{
			g_autofree gchar *name = lattice_convert_sender_name(self->room, user);

			share = lattice_live_location_new(share_id, user, name,
			                                  matrix_beacon_info_event_get_description(info),
			                                  matrix_beacon_info_event_get_start_ts(info),
			                                  matrix_beacon_info_event_get_timeout(info),
			                                  g_strcmp0(user, self->own) == 0);
			apply_position(self, share);
		}
		if (g_strcmp0(user, self->own) == 0)
		{
			g_free(self->own_share);
			self->own_share = g_strdup(share_id);
		}
		g_ptr_array_add(next, share);
	}
	g_list_store_splice(self->live, 0, g_list_model_get_n_items(G_LIST_MODEL(self->live)), next->pdata, next->len);
}

/* Reads every beacon the loaded timeline holds, then the shares. */
static void
build_live(
	LatticeBridgePolls *self
){
	MatrixTimeline *timeline;
	guint i;
	guint n;

	if (self->live_built)
		return;
	self->live_built = TRUE;
	timeline = matrix_room_get_timeline(self->room);
	n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixEvent) event = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		MatrixEvent *effective = lattice_convert_effective_event(event);

		if (MATRIX_IS_BEACON_EVENT(effective))
			note_beacon(self, MATRIX_BEACON_EVENT(effective));
	}
	rebuild_live(self);
}

GListModel *
lattice_bridge_polls_get_live(
	LatticeBridgePolls *self
){
	build_live(self);
	return G_LIST_MODEL(self->live);
}

void
lattice_bridge_polls_state_changed(
	LatticeBridgePolls *self,
	const gchar        *event_type
){
	if (self->live_built && event_type != NULL && strstr(event_type, "beacon_info") != NULL)
		rebuild_live(self);
}

void
lattice_bridge_polls_feed(
	LatticeBridgePolls *self,
	MatrixEvent        *event
){
	MatrixEvent *effective;

	effective = lattice_convert_effective_event(event);
	if (MATRIX_IS_POLL_START_EVENT(effective) && !matrix_event_is_redacted(event))
		ensure_poll(self, event, MATRIX_POLL_START_EVENT(effective));
	else if (MATRIX_IS_BEACON_EVENT(effective) && self->live_built)
		note_beacon(self, MATRIX_BEACON_EVENT(effective));
}

/* ── sending ─────────────────────────────────────────────────────────── */

void
lattice_bridge_polls_run_poll(
	LatticeBridgePolls  *self,
	LatticePollAction    action,
	LatticePoll         *poll,
	const gchar * const *answer_ids
){
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;

	switch (action)
	{
	case LATTICE_POLL_ACTION_START:
	{
		GListModel *answers = lattice_poll_get_answers(poll);
		g_autoptr(GPtrArray) texts = g_ptr_array_new();
		guint i;

		for (i = 0; i < g_list_model_get_n_items(answers); i++)
		{
			g_autoptr(LatticePollAnswer) a = g_list_model_get_item(answers, i);

			g_ptr_array_add(texts, (gpointer)lattice_poll_answer_get_text(a));
		}
		g_ptr_array_add(texts, NULL);
		echo = matrix_room_send_poll_start(self->room, lattice_poll_get_question(poll),
		                                   (const gchar * const *)texts->pdata,
		                                   lattice_poll_get_kind(poll) == LATTICE_POLL_KIND_UNDISCLOSED
		                                   ? MATRIX_POLL_KIND_UNDISCLOSED : MATRIX_POLL_KIND_DISCLOSED,
		                                   lattice_poll_get_max_selections(poll), &error);
		if (echo == NULL)
			report(self, "Poll not sent", error);
		break;
	}
	case LATTICE_POLL_ACTION_VOTE:
	{
		static const gchar * const none[] = { NULL };

		echo = matrix_room_send_poll_response(self->room, lattice_poll_get_event_id(poll),
		                                      answer_ids != NULL ? answer_ids : none, &error);
		if (echo == NULL)
			report(self, "Vote not sent", error);
		break;
	}
	case LATTICE_POLL_ACTION_END:
	default:
		echo = matrix_room_send_poll_end(self->room, lattice_poll_get_event_id(poll), LATTICE_BRIDGE_POLL_END_TEXT,
		                                 &error);
		if (echo == NULL)
			report(self, "Poll not ended", error);
		break;
	}
}

typedef struct
{
	LatticeBridgePolls *self;
	LatticeLocation    *first;   /* a position to send once the share runs, or NULL */
} StartData;

static void
on_live_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	StartData *data;
	g_autofree gchar *share_id = NULL;
	g_autoptr(GError) error = NULL;

	data = user_data;
	share_id = matrix_room_start_live_location_finish(MATRIX_ROOM(source), result, &error);
	if (share_id == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			report(data->self, "Live location not started", error);
	}
	else
	{
		g_free(data->self->own_share);
		data->self->own_share = g_strdup(share_id);
		if (data->first != NULL)
		{
			g_autofree gchar *geo = lattice_location_dup_geo_uri(data->first);
			g_autoptr(MatrixEvent) echo = matrix_room_send_beacon(MATRIX_ROOM(source), share_id, geo, &error);

			if (echo == NULL)
				report(data->self, "Position not sent", error);
		}
	}
	g_clear_object(&data->first);
	g_free(data);
}

static void
on_live_stopped(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!matrix_room_stop_live_location_finish(MATRIX_ROOM(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		report(user_data, "Live location not stopped", error);
}

void
lattice_bridge_polls_run_location(
	LatticeBridgePolls    *self,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms
){
	g_autoptr(MatrixEvent) echo = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *geo = NULL;

	switch (action)
	{
	case LATTICE_LOCATION_ACTION_SHARE:
	{
		g_autofree gchar *body = lattice_location_describe(location);

		geo = lattice_location_dup_geo_uri(location);
		echo = matrix_room_send_location_asset(self->room, body, geo, MATRIX_LOCATION_ASSET_PIN, &error);
		if (echo == NULL)
			report(self, "Location not sent", error);
		break;
	}
	case LATTICE_LOCATION_ACTION_START_LIVE:
	{
		StartData *data = g_new0(StartData, 1);

		data->self = self;
		data->first = (location != NULL) ? g_object_ref(location) : NULL;
		matrix_room_start_live_location_async(self->room, description, duration_ms, self->cancellable,
		                                      on_live_started, data);
		break;
	}
	case LATTICE_LOCATION_ACTION_UPDATE_LIVE:
		build_live(self);
		if (self->own_share == NULL)
		{
			g_autoptr(GError) none = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
			                                              "you are not sharing your live location here");

			report(self, "Position not sent", none);
			break;
		}
		geo = lattice_location_dup_geo_uri(location);
		echo = matrix_room_send_beacon(self->room, self->own_share, geo, &error);
		if (echo == NULL)
			report(self, "Position not sent", error);
		break;
	case LATTICE_LOCATION_ACTION_STOP_LIVE:
	default:
		matrix_room_stop_live_location_async(self->room, self->cancellable, on_live_stopped, self);
		break;
	}
}
