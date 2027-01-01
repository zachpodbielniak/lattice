/* lattice-demo-source.c - an offline demo account with sample rooms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `lattice --demo` (or LATTICE_DEMO=1) signs in to nothing: this source
 * fills a LatticeRoomListModel and one LatticeTimelineModel per room with
 * a realistic conversation, through exactly the plain-data inputs the
 * matrix-glib bridge will use (LatticeRoomData, LatticeEventData).  The
 * frontends therefore draw the demo with the code paths real rooms take,
 * and screenshots and smoke tests have something to show.
 *
 * The showcase room covers every row the frontends draw: several senders,
 * runs across a day boundary, a reply, an edit, reactions (some the own
 * user's), an image with a BlurHash, a file, an emote, notices, a code
 * block, a big-emoji message, a message from an unverified device, the
 * unread marker, read receipts and a local echo that failed to send.
 * The direct chat with Bob shows the end-to-end encryption rows: a
 * message that could not be decrypted, an identity-reset warning, and a
 * composer that asks before sending to his unverified session.  Room and
 * member shields, avatars and image thumbnails (generated here, PNG) come
 * from the same place real rooms take them.
 *
 * It also plays the server for LatticeChatController::outgoing:
 * a message is confirmed after LATTICE_DEMO_ACK_DELAY_MS (its local echo
 * becomes SENT in place), and edits, reactions and redactions are echoed
 * back at once.  Nothing leaves the process.
 */

#include "lattice.h"
#include "plugin/lattice-media-picker-private.h"
#include "account/lattice-account-private.h"
#include "sticker/lattice-sticker-private.h"
#include "model/lattice-demo-threads-private.h"
#include "model/lattice-demo-polls-private.h"
#include "model/lattice-demo-games-private.h"
#include "call/lattice-call-private.h"

#include <math.h>
#include <string.h>

#ifdef LATTICE_HAVE_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

typedef struct
{
	const gchar       *id;
	const gchar       *name;
	const gchar       *avatar;
	LatticeTrustLevel  trust;
} DemoUser;

static const DemoUser user_you = { LATTICE_DEMO_OWN_USER_ID, "You", NULL, LATTICE_TRUST_LEVEL_VERIFIED };
static const DemoUser user_alice = { "@alice:lattice.demo", "Alice Chen", "mxc://lattice.demo/avatar-alice",
                                     LATTICE_TRUST_LEVEL_VERIFIED };
static const DemoUser user_bob = { "@bob:matrix.org", "Bob Martin", "mxc://lattice.demo/avatar-bob",
                                   LATTICE_TRUST_LEVEL_IDENTITY_CHANGED };
static const DemoUser user_carol = { "@carol:lattice.demo", "Carol Diaz", "mxc://lattice.demo/avatar-carol",
                                     LATTICE_TRUST_LEVEL_VERIFIED };
static const DemoUser user_dana = { "@dana:lattice.demo", "Dana Kim", NULL, LATTICE_TRUST_LEVEL_UNVERIFIED };
static const DemoUser user_ci = { "@ci-bot:lattice.demo", "CI Bot", NULL, LATTICE_TRUST_LEVEL_NONE };
static const DemoUser user_eve = { "@eve:matrix.org", "Eve Novak", NULL, LATTICE_TRUST_LEVEL_NONE };

/* The demo DM whose composer asks before sending (Bob's new session). */
#define DEMO_UNVERIFIED_ROOM "!dm-bob:lattice.demo"

/* The woltapp/blurhash reference hashes: valid, and pleasant to look at. */
#define DEMO_BLURHASH_A "LEHV6nWB2yk8pyo0adR*.7kCMdnj"
#define DEMO_BLURHASH_B "LKO2?U%2Tw=w]~RBVZRi};RPxuwH"

/* The demo's custom emoji (lattice_demo_source_get_emote_packs()). */
#define DEMO_EMOTE_PREFIX  "mxc://lattice.demo/emote-"
#define DEMO_EMOTE_LATTICE DEMO_EMOTE_PREFIX "lattice"
#define DEMO_EMOTE_PARTY   DEMO_EMOTE_PREFIX "party"
#define DEMO_EMOTE_SHIP    DEMO_EMOTE_PREFIX "ship"

/**
 * LatticeDemoSource:
 *
 * The offline demo account: sample rooms, timelines and members, and a
 * pretend server for the chat controllers attached to it.
 */
struct _LatticeDemoSource
{
	GObject               parent_instance;

	gint64                now_ms;
	LatticeRoomListModel *rooms;
	GHashTable           *room_data;  /* room id -> LatticeRoomData */
	GHashTable           *timelines;  /* room id -> LatticeTimelineModel */
	GHashTable           *members;    /* room id -> GListStore of LatticeMember */
	GHashTable           *details;    /* room id -> offline LatticeRoom, made on demand */
	LatticeDemoThreads   *threads;    /* thread lists, summaries and views */
	LatticeDemoPolls     *polls;      /* polls, locations, live shares (lattice-demo-polls.c) */
	LatticeDemoGames     *games;      /* "Game night" and /game (lattice-demo-games.c) */
	guint                 next_event;
	GListStore           *emotes;     /* LatticeStickerPack: the demo's custom emoji, on demand */
	GHashTable           *calls;      /* room id -> LatticeCall, on demand */
};

G_DEFINE_FINAL_TYPE(LatticeDemoSource, lattice_demo_source, G_TYPE_OBJECT)

/* ── building blocks ─────────────────────────────────────────────────── */

/*
 * message:
 *
 * An event from @who.  @markdown, when given, is rendered the way the
 * sender's client would have (body plus formatted_body).
 */
/* The demo users' display names, for pills. */
static GHashTable *
demo_names(void)
{
	static const DemoUser *const everyone[] = {
		&user_you, &user_alice, &user_bob, &user_carol, &user_dana, &user_ci, &user_eve, NULL
	};
	GHashTable *names;
	guint i;

	names = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; everyone[i] != NULL; i++)
		g_hash_table_insert(names, (gpointer)everyone[i]->id, (gpointer)everyone[i]->name);
	return names;
}

static LatticeEventData *
message(
	const gchar             *event_id,
	const DemoUser          *who,
	gint64                   ts,
	LatticeTimelineItemKind  kind,
	const gchar             *markdown,
	gboolean                 encrypted
){
	LatticeEventData *data;

	data = lattice_event_data_new(event_id, who->id, ts, kind);
	lattice_event_data_set_sender_profile(data, who->name, who->avatar);
	if (markdown != NULL)
	{
		g_autofree gchar *body = NULL;
		g_autofree gchar *formatted = NULL;
		g_auto(GStrv) mentions = NULL;
		g_autoptr(GHashTable) names = demo_names();

		/* the demo's people are pills with their names, as a real sender's client sends them */
		if (!lattice_markdown_render_mentions(markdown, names, &body, &formatted, &mentions))
			g_clear_pointer(&formatted, g_free);
		lattice_event_data_set_body(data, body != NULL ? body : markdown, formatted);
	}
	lattice_event_data_set_encryption(data, encrypted,
	                                  encrypted ? LATTICE_VERIFICATION_VERIFIED : LATTICE_VERIFICATION_NONE);
	return data;
}

/* Appends and frees. */
static void
post(
	LatticeTimelineModel *timeline,
	LatticeEventData     *data
){
	lattice_timeline_model_append_event(timeline, data);
	lattice_event_data_free(data);
}

static void
react(
	LatticeTimelineModel *timeline,
	const gchar          *event_id,
	const gchar          *target,
	const DemoUser       *who,
	const gchar          *key,
	gint64                ts
){
	LatticeEventData *data;

	data = lattice_event_data_new(event_id, who->id, ts, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_ANNOTATION, target, key);
	post(timeline, data);
}

/* A room in the list, with its timeline and members. */
static LatticeTimelineModel *
add_room(
	LatticeDemoSource    *self,
	const gchar          *room_id,
	const gchar          *name,
	const gchar          *alias,
	const gchar          *topic,
	LatticeRoomFlags      flags,
	const DemoUser *const *members
){
	LatticeRoomData *data;
	LatticeTimelineModel *timeline;
	GListStore *store;
	guint i;

	data = lattice_room_data_new(room_id, name);
	lattice_room_data_set_alias(data, alias);
	lattice_room_data_set_details(data, NULL, topic);
	lattice_room_data_set_flags(data, flags);
	g_hash_table_insert(self->room_data, g_strdup(room_id), data);

	timeline = lattice_timeline_model_new(LATTICE_DEMO_OWN_USER_ID);
	g_hash_table_insert(self->timelines, g_strdup(room_id), timeline);

	store = g_list_store_new(LATTICE_TYPE_MEMBER);
	for (i = 0; members[i] != NULL; i++)
	{
		g_autoptr(LatticeMember) m = lattice_member_new(members[i]->id, members[i]->name, members[i]->avatar);

		if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
			lattice_member_set_trust(m, members[i]->trust);
		g_list_store_append(store, m);
	}
	g_hash_table_insert(self->members, g_strdup(room_id), store);
	return timeline;
}

/* Sets a room's activity, counts and preview, and publishes it. */
static void
publish_room(
	LatticeDemoSource *self,
	const gchar       *room_id,
	gint64             last_ms,
	const gchar       *preview,
	guint              unread,
	guint              highlight
){
	LatticeRoomData *data;

	data = g_hash_table_lookup(self->room_data, room_id);
	lattice_room_data_set_activity(data, last_ms, preview);
	lattice_room_data_set_counts(data, unread, highlight);
	lattice_room_list_model_update_room(self->rooms, data);
}

/* ── spaces ──────────────────────────────────────────────────────────── */

/* The demo's spaces: which rooms each holds (sub-spaces nest). */
static const gchar *const demo_space_project[] = {
	LATTICE_DEMO_ROOM_ID, "!releases:lattice.demo", LATTICE_DEMO_SPACE_UPSTREAM, NULL
};
static const gchar *const demo_space_upstream[] = { "!hq:matrix.org", "!gtk:lattice.demo", NULL };
static const gchar *const demo_space_friends[] = {
	"!weekend:lattice.demo", "!dm-alice:lattice.demo", NULL
};

/* Files @room_id under @space_id (the room's LatticeRoomData.spaces). */
static void
demo_room_in_space(
	LatticeDemoSource *self,
	const gchar       *room_id,
	const gchar       *space_id
){
	LatticeRoomData *data;
	g_autoptr(GPtrArray) spaces = NULL;
	guint i;

	data = g_hash_table_lookup(self->room_data, room_id);
	if (data == NULL)
		return;
	spaces = g_ptr_array_new();
	for (i = 0; data->spaces != NULL && data->spaces[i] != NULL; i++)
		g_ptr_array_add(spaces, data->spaces[i]);
	g_ptr_array_add(spaces, (gpointer)space_id);
	g_ptr_array_add(spaces, NULL);
	lattice_room_data_set_spaces(data, (const gchar * const *)spaces->pdata);
	lattice_room_list_model_update_room(self->rooms, data);
}

/* One space room, with its children. */
static void
add_demo_space(
	LatticeDemoSource    *self,
	const gchar          *space_id,
	const gchar          *name,
	const gchar          *topic,
	const gchar *const   *children,
	gint64                ts
){
	static const DemoUser *const nobody[] = { &user_you, NULL };
	guint i;

	add_room(self, space_id, name, NULL, topic, LATTICE_ROOM_FLAGS_SPACE, nobody);
	publish_room(self, space_id, ts, NULL, 0, 0);
	for (i = 0; children[i] != NULL; i++)
		demo_room_in_space(self, children[i], space_id);
}

/*
 * add_demo_spaces:
 *
 * Two spaces and a sub-space: "Lattice Project" (the dev room, release
 * notes and the "Upstream" sub-space with Matrix HQ and the GTK invite)
 * and "Friends" (weekend plans and Alice).  The spaces sidebar and the
 * space filter of the room list draw these.
 */
static void
add_demo_spaces(
	LatticeDemoSource *self,
	gint64             ts
){
	add_demo_space(self, LATTICE_DEMO_SPACE_UPSTREAM, "Upstream", "Projects lattice builds on",
	               demo_space_upstream, ts);
	add_demo_space(self, LATTICE_DEMO_SPACE_PROJECT, "Lattice Project", "Everything about lattice",
	               demo_space_project, ts);
	add_demo_space(self, LATTICE_DEMO_SPACE_FRIENDS, "Friends", NULL, demo_space_friends, ts);
}

/* ── the sample conversations ────────────────────────────────────────── */

static const gchar code_sample[] =
	"Morning! Here is the repro for the scroll jump I mentioned:\n"
	"\n"
	"```c\n"
	"/* keep the reader where they were */\n"
	"if (!lattice_follow_get_following(follow))\n"
	"\treturn;\n"
	"gtk_list_view_scroll_to(view, n - 1, GTK_LIST_SCROLL_NONE, NULL);\n"
	"```";

/*
 * fill_showcase:
 *
 * #lattice-dev: every kind of row, across yesterday evening and today.
 */
static void
fill_showcase(
	LatticeDemoSource *self,
	gint64             yesterday,
	gint64             today,
	gint64             span
){
	static const DemoUser *const members[] = {
		&user_you, &user_alice, &user_bob, &user_carol, &user_dana, &user_ci, NULL
	};
	LatticeTimelineModel *tl;
	LatticeEventData *data;
	const gint64 min = 60 * 1000;

	tl = add_room(self, LATTICE_DEMO_ROOM_ID, "Lattice Dev", "#lattice-dev:lattice.demo",
	              "Building a library-first Matrix client \xc2\xb7 gnu89, GTK4, ncurses",
	              LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_FAVOURITE | LATTICE_ROOM_FLAGS_UNVERIFIED,
	              members);

	/* yesterday evening */
	post(tl, message("$dev-01", &user_alice, yesterday, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Evening all! I pushed the **timeline model** branch: runs, day dividers and the "
	                 "unread marker are all in.", TRUE));
	post(tl, message("$dev-02", &user_alice, yesterday + 1 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Reviews welcome, especially on the `items-changed` diffing.", TRUE));
	post(tl, message("$dev-03", &user_bob, yesterday + 4 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Nice. Looking at it after dinner \xf0\x9f\x8d\x9d", TRUE));
	post(tl, message("$dev-04", &user_you, yesterday + 6 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Thanks Alice! I'll take the GTK half tomorrow.", TRUE));
	post(tl, message("$dev-05", &user_ci, yesterday + 9 * min, LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	                 "\xe2\x9c\x85 Build #481 passed on `feat/models` (3m 12s)", FALSE));
	react(tl, "$r-01", "$dev-01", &user_bob, "\xf0\x9f\x91\x8d", yesterday + 2 * min);
	react(tl, "$r-02", "$dev-01", &user_you, "\xf0\x9f\x91\x8d", yesterday + 3 * min);
	react(tl, "$r-03", "$dev-01", &user_carol, "\xf0\x9f\x91\x8d", yesterday + 5 * min);
	react(tl, "$r-04", "$dev-01", &user_carol, "\xf0\x9f\x9a\x80", yesterday + 5 * min);

	/* today */
	post(tl, message("$dev-06", &user_carol, today + span * 2 / 100, LATTICE_TIMELINE_ITEM_KIND_EMOTE,
	                 "waves good morning \xe2\x98\x95", TRUE));
	post(tl, message("$dev-07", &user_bob, today + span * 10 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 code_sample, TRUE));
	react(tl, "$r-05", "$dev-07", &user_alice, "\xf0\x9f\x91\x80", today + span * 11 / 100);

	data = message("$dev-08", &user_alice, today + span * 14 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Ah, that is the focus trap from AGENTS.md: parent the popover to the *scroller*, "
	               "not the list.", TRUE);
	lattice_event_data_set_reply(data, "$dev-07", NULL);
	post(tl, data);

	data = message("$dev-09", &user_alice, today + span * 15 / 100, LATTICE_TIMELINE_ITEM_KIND_IMAGE,
	               NULL, TRUE);
	lattice_event_data_set_body(data, "timeline-redesign.png", NULL);
	lattice_event_data_set_media(data, "mxc://lattice.demo/timeline-redesign", "image/png",
	                             245760, 1600, 1000, DEMO_BLURHASH_A);
	post(tl, data);
	react(tl, "$r-06", "$dev-09", &user_bob, "\xf0\x9f\x8e\x89", today + span * 16 / 100);
	react(tl, "$r-07", "$dev-09", &user_carol, "\xf0\x9f\x8e\x89", today + span * 16 / 100);
	react(tl, "$r-08", "$dev-09", &user_you, "\xf0\x9f\x8e\x89", today + span * 17 / 100);
	react(tl, "$r-20", "$dev-09", &user_bob, DEMO_EMOTE_PARTY, today + span * 17 / 100);
	react(tl, "$r-09", "$dev-09", &user_dana, "\xf0\x9f\x98\x8d", today + span * 18 / 100);

	data = message("$dev-10", &user_dana, today + span * 30 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Writing from my new phone; I have not verified this session yet, sorry!", TRUE);
	data->verification = LATTICE_VERIFICATION_UNVERIFIED;
	post(tl, data);

	post(tl, message("$dev-11", &user_you, today + span * 40 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Looks great \xf0\x9f\x8e\x89 @alice:lattice.demo can you share the release tarball "
	                 "in #releases:lattice.demo?", TRUE));
	react(tl, "$r-10", "$dev-11", &user_alice, "\xe2\x9d\xa4\xef\xb8\x8f", today + span * 41 / 100);

	data = message("$dev-12", &user_alice, today + span * 50 / 100, LATTICE_TIMELINE_ITEM_KIND_FILE, NULL, TRUE);
	lattice_event_data_set_body(data, "lattice-0.2.0.tar.xz", NULL);
	lattice_event_data_set_media(data, "mxc://lattice.demo/lattice-0.2.0", "application/x-xz",
	                             1234567, 0, 0, NULL);
	post(tl, data);

	/* an edit: the typo in the path is fixed a minute later */
	post(tl, message("$dev-13", &user_alice, today + span * 52 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Release notes are in docs/rendring", TRUE));
	data = message("$dev-13e", &user_alice, today + span * 53 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Release notes are in `docs/rendering/index.org` \xf0\x9f\x93\x84", TRUE);
	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REPLACE, "$dev-13", NULL);
	post(tl, data);

	post(tl, message("$dev-14", &user_ci, today + span * 70 / 100, LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	                 "\xe2\x9c\x85 Build #482 passed on `main` (3m 05s)", FALSE));
	post(tl, message("$dev-15", &user_bob, today + span * 80 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "\xf0\x9f\x9a\x80", TRUE));

	/* custom emoji from the demo's image pack, inline (MSC2545) */
	data = message("$dev-16", &user_carol, today + span * 85 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT, NULL, TRUE);
	lattice_event_data_set_body(data, "Two green builds in a row :lattice: :party:",
	                            "Two green builds in a row "
	                            "<img data-mx-emoticon src=\"" DEMO_EMOTE_LATTICE "\" alt=\":lattice:\" "
	                            "title=\":lattice:\" height=\"32\"> "
	                            "<img data-mx-emoticon src=\"" DEMO_EMOTE_PARTY "\" alt=\":party:\" "
	                            "title=\":party:\" height=\"32\">");
	post(tl, data);

	/* a poll, a location pin and a live share (lattice-demo-polls.c) */
	lattice_demo_polls_fill_showcase(self->polls, LATTICE_DEMO_ROOM_ID, tl, self->now_ms, today, span);

	/* a message of ours that the server refused */
	data = message(NULL, &user_you, today + span * 95 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Pushing the screenshots now. @carol:lattice.demo, did the CI runner come back?", TRUE);
	lattice_event_data_set_txn_id(data, "lattice.demo.failed");
	lattice_timeline_model_add_local_echo(tl, data);
	lattice_event_data_free(data);
	lattice_timeline_model_set_send_state(tl, "lattice.demo.failed", LATTICE_SEND_STATE_FAILED);

	lattice_timeline_model_set_fully_read(tl, "$dev-13");
	lattice_timeline_model_set_receipt(tl, user_alice.id, "$dev-15");
	lattice_timeline_model_set_receipt(tl, user_bob.id, "$dev-15");
	lattice_timeline_model_set_receipt(tl, user_carol.id, "$dev-14");

	publish_room(self, LATTICE_DEMO_ROOM_ID, today + span * 95 / 100,
	             "You: Pushing the screenshots now. Carol Diaz, did the CI runner come back?", 2, 0);
}

/*
 * fill_threads:
 *
 * Two threads in the showcase room: a finished review discussion under
 * Alice's request from yesterday, and today's thread under our question
 * with one unread reply that mentions us.
 */
static void
fill_threads(
	LatticeDemoSource *self,
	gint64             yesterday,
	gint64             today,
	gint64             span
){
	LatticeTimelineModel *tl;
	LatticeEventData *data;
	const gint64 min = 60 * 1000;

	tl = g_hash_table_lookup(self->timelines, LATTICE_DEMO_ROOM_ID);
	if (tl == NULL)
		return;
	data = message("$thr-01", &user_bob, yesterday + 20 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Is the diff exact? I worried a move would show up as remove + add.", TRUE);
	lattice_event_data_set_reply(data, NULL, "$dev-02");
	lattice_demo_threads_add_reply(self->threads, LATTICE_DEMO_ROOM_ID, tl, data, FALSE);
	lattice_event_data_free(data);
	data = message("$thr-02", &user_alice, yesterday + 24 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Exact for appends and in-place edits. A move *is* remove + add, and GTK copes.", TRUE);
	lattice_event_data_set_reply(data, NULL, "$dev-02");
	lattice_demo_threads_add_reply(self->threads, LATTICE_DEMO_ROOM_ID, tl, data, FALSE);
	lattice_event_data_free(data);
	data = message("$thr-03", &user_you, yesterday + 31 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Read it through, LGTM \xf0\x9f\x91\x8d", TRUE);
	lattice_event_data_set_reply(data, NULL, "$dev-02");
	lattice_demo_threads_add_reply(self->threads, LATTICE_DEMO_ROOM_ID, tl, data, FALSE);
	lattice_event_data_free(data);

	data = message("$thr-04", &user_carol, today + span * 44 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "Alice is uploading it; the checksums go in the release notes.", TRUE);
	lattice_event_data_set_reply(data, NULL, "$dev-11");
	lattice_demo_threads_add_reply(self->threads, LATTICE_DEMO_ROOM_ID, tl, data, FALSE);
	lattice_event_data_free(data);
	data = message("$thr-05", &user_dana, today + span * 88 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "@you:lattice.demo verified the tarball on my side, `sha256sum -c` is happy \xe2\x9c\x85", TRUE);
	lattice_event_data_set_reply(data, NULL, "$dev-11");
	lattice_demo_threads_add_reply(self->threads, LATTICE_DEMO_ROOM_ID, tl, data, TRUE);
	lattice_event_data_free(data);
}

/*
 * demo_voice:
 *
 * A voice message with a waveform made up from @seed (speech-like bursts
 * and pauses); its mxc:// URI is the demo's and plays nothing.
 */
static LatticeEventData *
demo_voice(
	const gchar    *event_id,
	const DemoUser *who,
	gint64          ts,
	gint64          duration_ms,
	guint           seed
){
	LatticeEventData *data;
	guint16 wave[LATTICE_VOICE_WAVEFORM_POINTS];
	guint i;

	for (i = 0; i < G_N_ELEMENTS(wave); i++)
	{
		gdouble burst = 0.5 + 0.5 * sin((gdouble)(i + seed) * 0.21);
		gdouble ripple = 0.5 + 0.5 * sin((gdouble)(i * seed) * 0.9);
		gdouble pause = ((i / 17 + seed) % 5 == 0) ? 0.08 : 1.0;

		wave[i] = (guint16)CLAMP((0.15 + 0.85 * burst * (0.6 + 0.4 * ripple)) * pause * LATTICE_VOICE_WAVEFORM_MAX,
		                         0, LATTICE_VOICE_WAVEFORM_MAX);
	}
	data = message(event_id, who, ts, LATTICE_TIMELINE_ITEM_KIND_AUDIO, NULL, TRUE);
	lattice_event_data_set_body(data, "Voice message", NULL);
	{
		/* the demo serves it as a WAV of that length */
		g_autofree gchar *mxc = g_strdup_printf("mxc://lattice.demo/voice-note-%" G_GINT64_FORMAT, duration_ms / 1000);

		lattice_event_data_set_media(data, mxc, "audio/wav", 48000, 0, 0, NULL);
	}
	lattice_event_data_set_voice(data, duration_ms, wave, G_N_ELEMENTS(wave));
	return data;
}

/* ── demo audio: a WAV made on demand ────────────────────────────────── */

#define DEMO_AUDIO_MXC     "mxc://lattice.demo/standup-recording"
#define DEMO_WAV_RATE      (8000)
#define DEMO_AUDIO_SECONDS (20)

static void
put_le(
	guint8  *p,
	guint32  value,
	guint    n
){
	guint i;

	for (i = 0; i < n; i++)
		p[i] = (guint8)((value >> (8 * i)) & 0xff);
}

/*
 * demo_wav:
 *
 * @seconds of 8 kHz 16-bit mono PCM in a WAV: soft chimes of a
 * pentatonic scale, a new note every half second, each fading out.
 * Something to hear (and seek in) without a file on disk.
 */
static GBytes *
demo_wav(
	guint seconds,
	guint seed
){
	static const gdouble scale[] = { 440.0, 523.25, 587.33, 659.25, 783.99, 880.0 };
	guint n = DEMO_WAV_RATE * seconds;
	gsize size = 44 + (gsize)n * 2;
	guint8 *wav = g_malloc0(size);
	guint i;

	memcpy(wav, "RIFF", 4);
	put_le(wav + 4, (guint32)(size - 8), 4);
	memcpy(wav + 8, "WAVEfmt ", 8);
	put_le(wav + 16, 16, 4);               /* fmt chunk size */
	put_le(wav + 20, 1, 2);                /* PCM */
	put_le(wav + 22, 1, 2);                /* mono */
	put_le(wav + 24, DEMO_WAV_RATE, 4);
	put_le(wav + 28, DEMO_WAV_RATE * 2, 4);
	put_le(wav + 32, 2, 2);
	put_le(wav + 34, 16, 2);
	memcpy(wav + 36, "data", 4);
	put_le(wav + 40, n * 2, 4);
	for (i = 0; i < n; i++)
	{
		guint note = i / (DEMO_WAV_RATE / 2);
		gdouble t = (gdouble)(i % (DEMO_WAV_RATE / 2)) / DEMO_WAV_RATE;
		gdouble f = scale[(note * 7 + seed) % G_N_ELEMENTS(scale)];
		gdouble v = sin(2.0 * G_PI * f * t) * exp(-6.0 * t) * 0.35;

		put_le(wav + 44 + (gsize)i * 2, (guint32)(guint16)(gint16)(v * 32767.0), 2);
	}
	return g_bytes_new_take(wav, size);
}

/* ── demo video: an uncompressed AVI made on demand ──────────────────── */

#define DEMO_VIDEO_MXC     "mxc://lattice.demo/lattice-weave"
#define DEMO_VIDEO_W       (128)
#define DEMO_VIDEO_H       (72)
#define DEMO_VIDEO_FPS     (10)
#define DEMO_VIDEO_SECONDS (10)

/* a four-byte code and a little-endian size: a RIFF chunk's header */
static guint8 *
avi_chunk(
	guint8      *p,
	const gchar *fourcc,
	guint32      size
){
	memcpy(p, fourcc, 4);
	put_le(p + 4, size, 4);
	return p + 8;
}

/*
 * demo_avi:
 *
 * Ten seconds of 128x72 uncompressed RGB video (no sound) in an AVI
 * with an index: a lattice of diagonal stripes weaving by.  Something
 * the video player can download, play, seek and pop out without a file
 * on disk or a codec (GStreamer's avidemux reads it).
 */
/* the AVI's size in bytes, without making it (the event says it) */
static gsize
demo_avi_size(void)
{
	const guint frames = DEMO_VIDEO_FPS * DEMO_VIDEO_SECONDS;
	const guint frame_size = DEMO_VIDEO_W * DEMO_VIDEO_H * 3;
	const guint hdrl = 4 + (8 + 56) + (8 + 4 + (8 + 56) + (8 + 40));
	const guint movi = 4 + frames * (8 + frame_size);

	return 12 + (8 + hdrl) + (8 + movi) + (8 + 16 * (gsize)frames);
}

static GBytes *
demo_avi(void)
{
	const guint frames = DEMO_VIDEO_FPS * DEMO_VIDEO_SECONDS;
	const guint frame_size = DEMO_VIDEO_W * DEMO_VIDEO_H * 3;   /* rows of 384 bytes: no padding */
	const guint hdrl = 4 + (8 + 56) + (8 + 4 + (8 + 56) + (8 + 40));
	const guint movi = 4 + frames * (8 + frame_size);
	const gsize size = demo_avi_size();
	guint8 *avi = g_malloc0(size);
	guint8 *p = avi;
	guint8 *h;
	guint f;

	/* RIFF 'AVI ' */
	memcpy(p, "RIFF", 4);
	put_le(p + 4, (guint32)(size - 8), 4);
	memcpy(p + 8, "AVI ", 4);
	p += 12;
	/* LIST 'hdrl': the main header, one video stream */
	p = avi_chunk(p, "LIST", hdrl);
	memcpy(p, "hdrl", 4);
	h = avi_chunk(p + 4, "avih", 56);
	put_le(h, 1000000 / DEMO_VIDEO_FPS, 4);          /* microseconds a frame */
	put_le(h + 4, frame_size * DEMO_VIDEO_FPS, 4);   /* bytes a second */
	put_le(h + 12, 0x10, 4);                          /* AVIF_HASINDEX */
	put_le(h + 16, frames, 4);
	put_le(h + 24, 1, 4);                             /* streams */
	put_le(h + 28, frame_size, 4);
	put_le(h + 32, DEMO_VIDEO_W, 4);
	put_le(h + 36, DEMO_VIDEO_H, 4);
	p = h + 56;
	p = avi_chunk(p, "LIST", 4 + (8 + 56) + (8 + 40));
	memcpy(p, "strl", 4);
	h = avi_chunk(p + 4, "strh", 56);
	memcpy(h, "vids", 4);
	memcpy(h + 4, "DIB ", 4);
	put_le(h + 20, 1, 4);                             /* scale */
	put_le(h + 24, DEMO_VIDEO_FPS, 4);                /* rate */
	put_le(h + 32, frames, 4);                        /* length */
	put_le(h + 36, frame_size, 4);
	put_le(h + 40, 0xffffffffu, 4);                   /* quality: default */
	put_le(h + 52, DEMO_VIDEO_W, 2);
	put_le(h + 54, DEMO_VIDEO_H, 2);
	h = avi_chunk(h + 56, "strf", 40);
	put_le(h, 40, 4);                                 /* BITMAPINFOHEADER */
	put_le(h + 4, DEMO_VIDEO_W, 4);
	put_le(h + 8, DEMO_VIDEO_H, 4);                   /* positive: bottom-up rows */
	put_le(h + 12, 1, 2);
	put_le(h + 14, 24, 2);
	put_le(h + 20, frame_size, 4);
	p = h + 40;
	/* LIST 'movi': the frames, BGR */
	p = avi_chunk(p, "LIST", movi);
	memcpy(p, "movi", 4);
	p += 4;
	for (f = 0; f < frames; f++)
	{
		guint x;
		guint y;

		p = avi_chunk(p, "00db", frame_size);
		for (y = 0; y < DEMO_VIDEO_H; y++)
			for (x = 0; x < DEMO_VIDEO_W; x++)
			{
				/* two sets of stripes crossing, drifting apart */
				gboolean a = ((x + y + f * 2) / 10) % 2 == 0;
				gboolean b = ((x + DEMO_VIDEO_H - y + f) / 14) % 2 == 0;
				guint8 *px = p + ((gsize)(DEMO_VIDEO_H - 1 - y) * DEMO_VIDEO_W + x) * 3;

				px[0] = (guint8)(a ? 0xd0 : 0x50);        /* blue */
				px[1] = (guint8)(b ? 0x90 : 0x30);        /* green */
				px[2] = (guint8)(a && b ? 0xe0 : 0x40);   /* red */
			}
		p += frame_size;
	}
	/* 'idx1': every frame a key frame, offsets from the 'movi' code */
	p = avi_chunk(p, "idx1", 16 * frames);
	for (f = 0; f < frames; f++)
	{
		memcpy(p, "00db", 4);
		put_le(p + 4, 0x10, 4);                            /* AVIIF_KEYFRAME */
		put_le(p + 8, 4 + f * (8 + frame_size), 4);
		put_le(p + 12, frame_size, 4);
		p += 16;
	}
	return g_bytes_new_take(avi, size);
}

/* the demo's animated GIF (a lattice of diamonds drifting by), no file behind it */
#define DEMO_GIF_MXC    "mxc://lattice.demo/lattice-drift"
#define DEMO_GIF_W      (240)
#define DEMO_GIF_H      (150)
#define DEMO_GIF_FRAMES (12)

/*
 * A looping GIF89a written here: a 128-colour palette and, per frame,
 * an uncompressed LZW stream (7-bit minimum code size, so every code is
 * one byte, with a clear code every 126 pixels so the table never grows).
 * Large for its size, but simple and dependency-free; the demo shows
 * animated images without a network or an image encoder.
 */
static GBytes *
demo_gif(void)
{
	return lattice_demo_gif_internal(0);
}

/*
 * lattice_demo_gif_internal:
 *
 * demo_gif() in a variant: @seed shifts the palette and the drift, so the
 * demo media picker shows different (generated, offline) GIFs.
 */
GBytes *
lattice_demo_gif_internal(
	guint seed
){
	GByteArray *out;
	guint8 hdr[13];
	guint i;
	guint k;

	out = g_byte_array_new();
	memcpy(hdr, "GIF89a", 6);
	put_le(hdr + 6, DEMO_GIF_W, 2);
	put_le(hdr + 8, DEMO_GIF_H, 2);
	hdr[10] = 0xF6; /* a global table of 128 colours */
	hdr[11] = 0;
	hdr[12] = 0;
	g_byte_array_append(out, hdr, 13);

	/* the palette: a dusk gradient (0-63) and a teal one (64-127) */
	for (i = 0; i < 128; i++)
	{
		guint8 rgb[3];
		guint t = i % 64;

		if (i < 64)
		{
			rgb[0] = (guint8)(30 + t + (seed * 37) % 90);
			rgb[1] = (guint8)(24 + t / 2 + (seed * 11) % 60);
			rgb[2] = (guint8)(60 + t * 2 - (seed * 7) % 40);
		}
		else
		{
			rgb[0] = (guint8)(40 + t + (seed * 53) % 120);
			rgb[1] = (guint8)(150 + t - (seed * 29) % 100);
			rgb[2] = (guint8)(140 + t - (seed * 17) % 90);
		}
		g_byte_array_append(out, rgb, 3);
	}
	g_byte_array_append(out, (const guint8 *)"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19);

	for (k = 0; k < DEMO_GIF_FRAMES; k++)
	{
		static const guint8 gce[8] = { 0x21, 0xF9, 0x04, 0x00, 8, 0, 0x00, 0x00 }; /* 80 ms */
		g_autoptr(GByteArray) lzw = g_byte_array_new();
		guint8 desc[10] = { 0x2C, 0, 0, 0, 0, 0, 0, 0, 0, 0x00 };
		guint8 code;
		guint x;
		guint y;
		gsize p;

		g_byte_array_append(out, gce, 8);
		put_le(desc + 5, DEMO_GIF_W, 2);
		put_le(desc + 7, DEMO_GIF_H, 2);
		g_byte_array_append(out, desc, 10);
		code = 7;
		g_byte_array_append(out, &code, 1);

		/* diamonds (|dx| + |dy| inside a 30 px cell) drifting right */
		p = 0;
		for (y = 0; y < DEMO_GIF_H; y++)
			for (x = 0; x < DEMO_GIF_W; x++, p++)
			{
				gint cx = (gint)((x + (seed % 2 == 0 ? k : DEMO_GIF_FRAMES - k) * 30 / DEMO_GIF_FRAMES) % 30) - 15;
				gint cy = (gint)(y % 30) - 15;

				if (p % 126 == 0)
				{
					code = 128;
					g_byte_array_append(lzw, &code, 1);
				}
				if (ABS(cx) + ABS(cy) < 11)
					code = (guint8)(64 + (y * 63) / DEMO_GIF_H);
				else
					code = (guint8)((y * 63) / DEMO_GIF_H);
				g_byte_array_append(lzw, &code, 1);
			}
		code = 129;
		g_byte_array_append(lzw, &code, 1);

		/* as sub-blocks of at most 255 bytes, then the terminator */
		for (p = 0; p < lzw->len; p += code)
		{
			code = (guint8)MIN((gsize)255, lzw->len - p);
			g_byte_array_append(out, &code, 1);
			g_byte_array_append(out, lzw->data + p, code);
		}
		code = 0;
		g_byte_array_append(out, &code, 1);
	}
	g_byte_array_append(out, (const guint8 *)"\x3b", 1);
	return g_byte_array_free_to_bytes(out);
}

/* The other rooms: a few lines each, so switching rooms shows something. */
static void
fill_rooms(
	LatticeDemoSource *self,
	gint64             yesterday,
	gint64             today,
	gint64             span
){
	static const DemoUser *const dm_alice[] = { &user_you, &user_alice, NULL };
	static const DemoUser *const dm_bob[] = { &user_you, &user_bob, NULL };
	static const DemoUser *const hq[] = { &user_you, &user_eve, &user_bob, &user_carol, NULL };
	static const DemoUser *const weekend[] = { &user_you, &user_carol, &user_dana, NULL };
	static const DemoUser *const releases[] = { &user_you, &user_ci, NULL };
	static const DemoUser *const gtk[] = { &user_you, &user_eve, NULL };
	static const DemoUser *const design[] = { &user_you, &user_alice, &user_carol, &user_eve, NULL };
	static const DemoUser *const games[] = { &user_you, &user_alice, &user_bob, &user_carol, NULL };
	LatticeTimelineModel *tl;
	const gint64 min = 60 * 1000;

	tl = add_room(self, "!dm-alice:lattice.demo", "Alice Chen", NULL, NULL,
	              LATTICE_ROOM_FLAGS_DM | LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_VERIFIED, dm_alice);
	/* a direct chat shows the other person's avatar */
	lattice_room_data_set_details(g_hash_table_lookup(self->room_data, "!dm-alice:lattice.demo"), user_alice.avatar,
	                              NULL);
	post(tl, message("$a-1", &user_you, yesterday - 30 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Did the theme refactor land?", TRUE));
	post(tl, message("$a-2", &user_alice, today + span * 60 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Are you around for a quick call about the composer?", TRUE));
	post(tl, message("$a-3", &user_alice, today + span * 61 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "No rush, whenever you are free.", TRUE));
	{
		LatticeEventData *data;

		/* a captioned image (spec v1.10): the body is the caption, the
		 * file keeps its name */
		data = message("$a-4", &user_alice, today + span * 62 / 100, LATTICE_TIMELINE_ITEM_KIND_IMAGE, NULL, TRUE);
		lattice_event_data_set_body(data, "From the hike last weekend \xe2\x9b\xb0\xef\xb8\x8f", NULL);
		lattice_event_data_set_media(data, "mxc://lattice.demo/ridge-at-dusk", "image/png", 412337, 1600, 1000,
		                             DEMO_BLURHASH_B);
		lattice_event_data_set_media_filename(data, "ridge-at-dusk.png");
		post(tl, data);
	}
	{
		LatticeEventData *data;

		/* a video file (m.video): plays in its card, like a linked video */
		data = message("$a-4v", &user_alice, today + span * 62 / 100 + 1, LATTICE_TIMELINE_ITEM_KIND_VIDEO, NULL,
		               TRUE);
		lattice_event_data_set_body(data, "Weaving test pattern \xf0\x9f\xa7\xb5", NULL);
		lattice_event_data_set_media(data, DEMO_VIDEO_MXC, "video/x-msvideo", demo_avi_size(), DEMO_VIDEO_W,
		                             DEMO_VIDEO_H, DEMO_BLURHASH_A);
		lattice_event_data_set_media_filename(data, "lattice-weave.avi");
		post(tl, data);
	}
	{
		LatticeEventData *data;
		g_autoptr(GBytes) gif = demo_gif();

		/* an animated GIF (ui.gif_autoplay): plays in GTK and the web page.
		 * Below the video, whose card is tall: it is in view when the
		 * room opens (make gui-drive, the GIF screenshot) */
		data = message("$a-4g", &user_alice, today + span * 62 / 100 + 2, LATTICE_TIMELINE_ITEM_KIND_IMAGE, NULL,
		               TRUE);
		lattice_event_data_set_body(data, "lattice-drift.gif", NULL);
		lattice_event_data_set_media(data, DEMO_GIF_MXC, "image/gif", g_bytes_get_size(gif), DEMO_GIF_W, DEMO_GIF_H,
		                             DEMO_BLURHASH_A);
		lattice_event_data_set_media_filename(data, "lattice-drift.gif");
		post(tl, data);
	}
	{
		LatticeEventData *data;

		/* an audio file (not a voice message): plays in the chat */
		data = message("$a-5", &user_alice, today + span * 63 / 100, LATTICE_TIMELINE_ITEM_KIND_AUDIO, NULL, TRUE);
		lattice_event_data_set_body(data, "standup-recording.wav", NULL);
		lattice_event_data_set_media(data, DEMO_AUDIO_MXC, "audio/wav",
		                             DEMO_WAV_RATE * 2 * DEMO_AUDIO_SECONDS + 44, 0, 0, NULL);
		data->audio_duration_ms = DEMO_AUDIO_SECONDS * 1000;
		post(tl, data);
	}
	/* voice messages (MSC3245) with made-up waveforms: one each way */
	post(tl, demo_voice("$a-6", &user_alice, today + span * 64 / 100, 12000, 7));
	post(tl, demo_voice("$a-7", &user_you, today + span * 65 / 100, 5000, 3));
	lattice_timeline_model_set_fully_read(tl, "$a-1");
	publish_room(self, "!dm-alice:lattice.demo", today + span * 65 / 100,
	             "You: Voice message", 5, 0);

	tl = add_room(self, "!weekend:lattice.demo", "Weekend plans", NULL, "Saturday hike, Sunday brunch",
	              LATTICE_ROOM_FLAGS_FAVOURITE, weekend);
	post(tl, message("$w-1", &user_carol, yesterday - 120 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Hiking Saturday? \xe2\x9b\xb0\xef\xb8\x8f", FALSE));
	/* a video link: its player plays the demo's test pattern (media.video),
	 * from 0:12, where the link says (&t=12) */
	post(tl, message("$w-1v", &user_carol, yesterday - 110 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "The trail, from last year: https://www.youtube.com/watch?v=lattice-demo&t=12", FALSE));
	post(tl, message("$w-2", &user_dana, yesterday - 100 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "In! I'll bring snacks.", FALSE));
	publish_room(self, "!weekend:lattice.demo", yesterday - 100 * min, "Dana Kim: In! I'll bring snacks.", 0, 0);

	tl = add_room(self, "!hq:matrix.org", "Matrix HQ", "#matrix:matrix.org",
	              "The Official Matrix HQ \xc2\xb7 please read the room rules", LATTICE_ROOM_FLAGS_NONE, hq);
	post(tl, message("$h-1", &user_eve, today + span * 20 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Has anyone tried simplified sliding sync on a small homeserver?", FALSE));
	post(tl, message("$h-2", &user_eve, today + span * 45 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "@you:lattice.demo you were asking about MSC4186, this thread is for you", FALSE));
	publish_room(self, "!hq:matrix.org", today + span * 45 / 100,
	             "Eve Novak: you were asking about MSC4186, this thread is for you", 12, 1);

	tl = add_room(self, DEMO_UNVERIFIED_ROOM, "Bob Martin", NULL, NULL,
	              LATTICE_ROOM_FLAGS_DM | LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_UNVERIFIED |
	              LATTICE_ROOM_FLAGS_IDENTITY_CHANGED, dm_bob);
	lattice_room_data_set_details(g_hash_table_lookup(self->room_data, DEMO_UNVERIFIED_ROOM), user_bob.avatar, NULL);
	post(tl, message("$b-1", &user_bob, yesterday - 300 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Sent you the keyboard layout file", TRUE));
	post(tl, message("$b-2", &user_you, yesterday - 290 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Got it, thanks!", TRUE));
	{
		LatticeEventData *data;

		/* a message whose key never arrived */
		data = message("$b-3", &user_bob, yesterday - 200 * min, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE,
		               NULL, TRUE);
		lattice_event_data_set_body(data, "Unable to decrypt this message", NULL);
		lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_UNDECRYPTABLE);
		lattice_event_data_set_verification_detail(data, "The sender did not share the key with this session "
		                                                 "(it may not be verified)");
		post(tl, data);

		/* then Bob reset his identity on a new phone */
		data = lattice_event_data_new("$lattice.identity.demo", user_bob.id, yesterday - 120 * min,
		                              LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING);
		lattice_event_data_set_sender_profile(data, user_bob.name, user_bob.avatar);
		lattice_event_data_set_body(data, "Bob Martin's encryption identity changed. You had verified them: "
		                                  "verify them again before trusting new messages.", NULL);
		lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_NONE);
		post(tl, data);

		data = message("$b-4", &user_bob, yesterday - 110 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
		               "New phone, who dis \xf0\x9f\x93\xb1", TRUE);
		data->verification = LATTICE_VERIFICATION_UNVERIFIED;
		post(tl, data);
	}
	publish_room(self, DEMO_UNVERIFIED_ROOM, yesterday - 110 * min, "Bob Martin: New phone, who dis", 0, 0);
	/* presence of the direct chats' people: Alice online, Bob away */
	lattice_room_list_model_set_presence(self->rooms, "!dm-alice:lattice.demo", LATTICE_PRESENCE_ONLINE,
	                                     "Out on the trail");
	lattice_room_list_model_set_presence(self->rooms, DEMO_UNVERIFIED_ROOM, LATTICE_PRESENCE_UNAVAILABLE, NULL);

	/* games under way against the demo's people (lattice-demo-games.c) */
	tl = add_room(self, LATTICE_DEMO_GAMES_ROOM_ID, "Game night", NULL, "Chess, Battleship and cards, end to end",
	              LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_VERIFIED, games);
	post(tl, message("$g-1", &user_alice, today + span * 30 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Rematch? I'm white this time \xe2\x99\x9f", TRUE));
	lattice_demo_games_fill_showcase(self->games, LATTICE_DEMO_GAMES_ROOM_ID, tl, self->now_ms);
	publish_room(self, LATTICE_DEMO_GAMES_ROOM_ID, today + span * 31 / 100, "Alice Chen started a game: Chess", 4, 0);

	tl = add_room(self, "!gtk:lattice.demo", "GTK Developers", "#gtk:lattice.demo", "GTK4 and libadwaita",
	              LATTICE_ROOM_FLAGS_INVITE, gtk);
	publish_room(self, "!gtk:lattice.demo", today + span * 5 / 100, "Eve Novak invited you", 0, 0);

	tl = add_room(self, "!releases:lattice.demo", "Release notes", NULL, "Automated release notices",
	              LATTICE_ROOM_FLAGS_LOW_PRIORITY, releases);
	post(tl, message("$rel-1", &user_ci, yesterday - 600 * min, LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	                 "**lattice 0.2.0** released: rendering and chat view-models", FALSE));
	/* a table (sent as a GitHub pipe table) and a long quoted line */
	post(tl, message("$rel-1t", &user_ci, yesterday - 596 * min, LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	                 "# Release 0.2.0\n\n### Frontends\n\n| Frontend | Status | Tests |\n| --- | --- | ---: |\n| GTK | **ready** | 412 |\n"
	                 "| Terminal | ready | 187 |\n| Web | `beta` | 96 |", FALSE));
	post(tl, message("$rel-1q", &user_alice, yesterday - 594 * min, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "> The web frontend stays in beta until it has the same keyboard navigation, read receipts "
	                 "and quote rendering as the GTK and terminal frontends.\n\nFair, that matches the roadmap.",
	                 FALSE));
	/* a link with a preview (shown when security.url_previews is on) */
	{
		LatticeEventData *notes;

		/* before the Markdown one, which /read opens */
		notes = message("$rel-1p", &user_ci, yesterday - 594 * min + 20000, LATTICE_TIMELINE_ITEM_KIND_FILE, NULL, FALSE);
		lattice_event_data_set_body(notes, "release-notes.pdf", NULL);
		lattice_event_data_set_media(notes, LATTICE_DEMO_PDF_MXC, "application/pdf", 7400, 0, 0, NULL);
		post(tl, notes);
		notes = message("$rel-1h", &user_ci, yesterday - 594 * min + 40000, LATTICE_TIMELINE_ITEM_KIND_FILE, NULL, FALSE);
		lattice_event_data_set_body(notes, "release-notes.html", NULL);
		lattice_event_data_set_media(notes, LATTICE_DEMO_PAGE_MXC, "text/html", 1100, 0, 0, NULL);
		post(tl, notes);
		notes = message("$rel-1f", &user_ci, yesterday - 592 * min, LATTICE_TIMELINE_ITEM_KIND_FILE, NULL, FALSE);
		lattice_event_data_set_body(notes, "release-notes.md", NULL);
		lattice_event_data_set_media(notes, LATTICE_DEMO_NOTES_MXC, "text/markdown", 620, 0, 0, NULL);
		post(tl, notes);
	}
	post(tl, message("$rel-2", &user_ci, yesterday - 590 * min, LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	                 "Release notes: https://lattice.demo/releases/0.2.0", FALSE));
	publish_room(self, "!releases:lattice.demo", yesterday - 590 * min,
	             "CI Bot: Release notes: https://lattice.demo/releases/0.2.0", 0, 0);

	/* a call in progress (lattice-call-demo.c plays its participants) */
	tl = add_room(self, LATTICE_DEMO_CALL_ROOM_ID, "Design sync", NULL, "Weekly design review",
	              LATTICE_ROOM_FLAGS_ENCRYPTED | LATTICE_ROOM_FLAGS_VERIFIED | LATTICE_ROOM_FLAGS_CALL, design);
	post(tl, message("$d-1", &user_carol, today + span * 22 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Mockups for the call grid are in the shared folder.", TRUE));
	post(tl, message("$d-2", &user_eve, today + span * 24 / 100, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	                 "Rounded tiles and a name pill, nice. Let's talk it through.", TRUE));
	{
		LatticeEventData *data;

		data = message("$d-3", &user_alice, today + span * 26 / 100, LATTICE_TIMELINE_ITEM_KIND_CALL, NULL, TRUE);
		lattice_event_data_set_body(data, "Alice Chen started a video call", NULL);
		post(tl, data);
		data = message("$d-4", &user_carol, today + span * 26 / 100 + min, LATTICE_TIMELINE_ITEM_KIND_CALL, NULL,
		               TRUE);
		lattice_event_data_set_body(data, "Carol Diaz joined the call", NULL);
		post(tl, data);
		data = message("$d-5", &user_eve, today + span * 26 / 100 + 2 * min, LATTICE_TIMELINE_ITEM_KIND_CALL, NULL,
		               TRUE);
		lattice_event_data_set_body(data, "Eve Novak joined the call", NULL);
		post(tl, data);
	}
	publish_room(self, LATTICE_DEMO_CALL_ROOM_ID, today + span * 26 / 100 + 2 * min, "Eve Novak joined the call",
	             0, 0);

	add_demo_spaces(self, yesterday - 30 * min);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_demo_source_dispose(
	GObject *object
){
	LatticeDemoSource *self;

	self = LATTICE_DEMO_SOURCE(object);
	g_clear_object(&self->rooms);
	g_clear_object(&self->emotes);
	g_clear_pointer(&self->timelines, g_hash_table_unref);
	g_clear_pointer(&self->members, g_hash_table_unref);
	g_clear_pointer(&self->room_data, g_hash_table_unref);
	g_clear_pointer(&self->details, g_hash_table_unref);
	g_clear_pointer(&self->calls, g_hash_table_unref);
	g_clear_pointer(&self->threads, lattice_demo_threads_free);
	g_object_set_data(object, "lattice-demo-polls", NULL);
	g_clear_pointer(&self->polls, lattice_demo_polls_free);
	g_object_set_data(object, "lattice-demo-games", NULL);
	g_clear_pointer(&self->games, lattice_demo_games_free);
	G_OBJECT_CLASS(lattice_demo_source_parent_class)->dispose(object);
}

static void
lattice_demo_source_class_init(
	LatticeDemoSourceClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_demo_source_dispose;
}

static void
lattice_demo_source_init(
	LatticeDemoSource *self
){
	self->rooms = lattice_room_list_model_new();
	self->room_data = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                        (GDestroyNotify)lattice_room_data_free);
	self->timelines = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->details = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->threads = lattice_demo_threads_new(LATTICE_DEMO_OWN_USER_ID);
	self->polls = lattice_demo_polls_new(LATTICE_DEMO_OWN_USER_ID);
	self->games = lattice_demo_games_new(LATTICE_DEMO_OWN_USER_ID);
}

/**
 * lattice_demo_source_new:
 * @now_ms: the time the sample conversations end at, in milliseconds
 *   since the epoch; 0 for the clock
 *
 * The offline demo account, filled.  Its messages are placed relative to
 * the given time, a run yesterday evening and a conversation over the last
 * hours of today (or since midnight, early in the morning), so the day
 * dividers read "Yesterday" and "Today".
 *
 * Returns: (transfer full): a new demo source
 */
LatticeDemoSource *
lattice_demo_source_new(
	gint64 now_ms
){
	LatticeDemoSource *self;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) midnight = NULL;
	gint64 midnight_ms;
	gint64 span;

	self = g_object_new(LATTICE_TYPE_DEMO_SOURCE, NULL);
	self->now_ms = (now_ms > 0) ? now_ms : g_get_real_time() / 1000;

	/* local midnight: yesterday's run is at 18:00 the day before */
	now = g_date_time_new_from_unix_local_usec(self->now_ms * 1000);
	midnight = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
	                                 g_date_time_get_day_of_month(now), 0, 0, 0.0);
	midnight_ms = g_date_time_to_unix(midnight) * 1000;

	/* today's messages span the last three hours, never before midnight */
	span = MIN(self->now_ms - midnight_ms, (gint64)3 * 60 * 60 * 1000);
	if (span < 60 * 1000)
		span = 60 * 1000;
	fill_showcase(self, midnight_ms - (gint64)6 * 60 * 60 * 1000, self->now_ms - span, span);
	fill_threads(self, midnight_ms - (gint64)6 * 60 * 60 * 1000, self->now_ms - span, span);
	fill_rooms(self, midnight_ms - (gint64)6 * 60 * 60 * 1000, self->now_ms - span, span);
	return self;
}

/**
 * lattice_demo_source_get_own_user_id:
 * @self: a #LatticeDemoSource
 *
 * Returns: (transfer none): %LATTICE_DEMO_OWN_USER_ID
 */
const gchar *
lattice_demo_source_get_own_user_id(
	LatticeDemoSource *self
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	return LATTICE_DEMO_OWN_USER_ID;
}

/**
 * lattice_demo_source_get_rooms:
 * @self: a #LatticeDemoSource
 *
 * Returns: (transfer none): the demo's room list
 */
LatticeRoomListModel *
lattice_demo_source_get_rooms(
	LatticeDemoSource *self
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	return self->rooms;
}

/**
 * lattice_demo_source_get_timeline:
 * @self: a #LatticeDemoSource
 * @room_id: a room of the demo
 *
 * Returns: (transfer none) (nullable): the room's timeline
 */
LatticeTimelineModel *
lattice_demo_source_get_timeline(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->timelines, room_id);
}

/**
 * lattice_demo_source_get_members:
 * @self: a #LatticeDemoSource
 * @room_id: a room of the demo
 *
 * Returns: (transfer none) (nullable): a #GListModel of #LatticeMember
 */
GListModel *
lattice_demo_source_get_members(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->members, room_id);
}

/**
 * lattice_demo_source_get_room:
 * @self: a #LatticeDemoSource
 * @room_id: a demo room id
 *
 * The room's details for a settings page: an offline #LatticeRoom whose
 * actions all fail with %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: (transfer none) (nullable): the room
 */
LatticeRoom *
lattice_demo_source_get_room(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	LatticeRoom *room;
	LatticeRoomData *data;

	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL)
		return NULL;
	room = g_hash_table_lookup(self->details, room_id);
	if (room != NULL)
		return room;
	data = g_hash_table_lookup(self->room_data, room_id);
	if (data == NULL)
		return NULL;
	room = lattice_room_new_offline_internal(data->room_id, data->name, data->canonical_alias, data->topic,
	                                         data->flags, g_hash_table_lookup(self->members, room_id));
	lattice_room_set_offline_source_internal(room, lattice_demo_source_get_timeline(self, room_id), self);
	g_hash_table_insert(self->details, g_strdup(room_id), room);
	/* the showcase has two pinned messages: the welcome and the release
	 * tarball (the banner's newest), so its banner shows */
	if (g_strcmp0(room_id, LATTICE_DEMO_ROOM_ID) == 0)
	{
		lattice_room_set_pinned_async(room, "$dev-01", TRUE, NULL, NULL, NULL);
		lattice_room_set_pinned_async(room, "$dev-12", TRUE, NULL, NULL, NULL);
	}
	return room;
}

/* ── the pretend server ──────────────────────────────────────────────── */

typedef struct
{
	LatticeDemoSource *self;
	gchar             *room_id;
	LatticeEventData  *data;
} DemoAck;

static void
demo_ack_free(
	gpointer data
){
	DemoAck *ack;

	ack = data;
	g_object_unref(ack->self);
	g_free(ack->room_id);
	lattice_event_data_free(ack->data);
	g_free(ack);
}

/* The first line of @text, cut to a preview's length. */
static gchar *
preview_line(
	const gchar *text
){
	g_autofree gchar *first = NULL;
	gchar *nl;

	first = g_strdup(text != NULL ? text : "");
	nl = strchr(first, '\n');
	if (nl != NULL)
		*nl = '\0';
	if (g_utf8_strlen(first, -1) > 120)
	{
		gchar *cut;

		cut = g_utf8_substring(first, 0, 120);
		g_free(first);
		first = cut;
	}
	return g_steal_pointer(&first);
}

/*
 * demo_ack:
 *
 * The "server" confirms: the event gets an id and today's time and is
 * appended, which takes the local echo over (or applies the relation).
 * A confirmed message also becomes the room's preview.
 */
static gboolean
demo_ack(
	gpointer user_data
){
	DemoAck *ack;
	LatticeTimelineModel *timeline;
	LatticeRoomData *room;
	g_autofree gchar *event_id = NULL;

	ack = user_data;
	if (ack->self->timelines == NULL)
		return G_SOURCE_REMOVE;
	timeline = g_hash_table_lookup(ack->self->timelines, ack->room_id);
	room = g_hash_table_lookup(ack->self->room_data, ack->room_id);
	if (timeline == NULL || room == NULL)
		return G_SOURCE_REMOVE;

	ack->self->next_event++;
	event_id = g_strdup_printf("$demo-%u", ack->self->next_event);
	g_free(ack->data->event_id);
	ack->data->event_id = g_steal_pointer(&event_id);
	lattice_event_data_set_sender_profile(ack->data, user_you.name, NULL);
	if (ack->data->thread_root != NULL && ack->data->relation == LATTICE_EVENT_RELATION_NONE)
	{
		/* a thread reply: into its thread view, the summary follows */
		lattice_demo_threads_add_reply(ack->self->threads, ack->room_id, timeline, ack->data, FALSE);
		return G_SOURCE_REMOVE;
	}
	lattice_timeline_model_append_event(timeline, ack->data);

	if (ack->data->relation == LATTICE_EVENT_RELATION_NONE)
	{
		g_autofree gchar *line = preview_line(ack->data->body);
		g_autofree gchar *preview = NULL;

		preview = (ack->data->kind == LATTICE_TIMELINE_ITEM_KIND_EMOTE)
		          ? g_strdup_printf("* You %s", line)
		          : g_strdup_printf("You: %s", line);
		lattice_room_data_set_activity(room, ack->data->timestamp_ms, preview);
		lattice_room_data_set_counts(room, 0, 0);
		lattice_room_list_model_update_room(ack->self->rooms, room);
	}
	return G_SOURCE_REMOVE;
}

static void
on_outgoing(
	LatticeChatController  *controller,
	const LatticeEventData *data,
	const gchar            *local_path,
	gpointer                user_data
){
	DemoAck *ack;

	/* nothing is uploaded: the echo keeps its file name; a voice recording is wiped */
	if (data->voice)
		lattice_voice_recording_discard_in_background(local_path);
	ack = g_new0(DemoAck, 1);
	ack->self = g_object_ref(LATTICE_DEMO_SOURCE(user_data));
	ack->room_id = g_strdup(lattice_chat_controller_get_room_id(controller));
	ack->data = lattice_event_data_copy(data);
	if (data->relation == LATTICE_EVENT_RELATION_NONE)
		g_timeout_add_full(G_PRIORITY_DEFAULT, LATTICE_DEMO_ACK_DELAY_MS, demo_ack, ack, demo_ack_free);
	else
		g_idle_add_full(G_PRIORITY_DEFAULT, demo_ack, ack, demo_ack_free);
}

/**
 * lattice_demo_source_attach:
 * @self: a #LatticeDemoSource
 * @controller: a controller for one of the demo's rooms
 *
 * Plays the server for @controller: its messages are confirmed after
 * %LATTICE_DEMO_ACK_DELAY_MS on the default main context, and its edits,
 * reactions and redactions are echoed back on the next idle.
 */
void
lattice_demo_source_attach(
	LatticeDemoSource     *self,
	LatticeChatController *controller
){
	LatticeRoomData *room;

	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	g_return_if_fail(LATTICE_IS_CHAT_CONTROLLER(controller));
	room = g_hash_table_lookup(self->room_data, lattice_chat_controller_get_room_id(controller));
	if (room != NULL)
		lattice_chat_controller_set_encrypted(controller, (room->flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0);
	lattice_chat_controller_set_own_name(controller, user_you.name);
	if (g_strcmp0(lattice_chat_controller_get_room_id(controller), DEMO_UNVERIFIED_ROOM) == 0)
		lattice_chat_controller_set_unverified(controller, "@bob:matrix.org|BOBPHONE2",
		                                       "1 session in this room is not verified: Bob Martin (1). "
		                                       "Send anyway, or verify first?");
	g_signal_connect_object(controller, "outgoing", G_CALLBACK(on_outgoing), self, 0);
	lattice_demo_polls_attach(self->polls, G_OBJECT(self), controller);
	lattice_demo_games_attach(self->games, G_OBJECT(self), controller);
	lattice_chat_controller_set_custom_emoji(controller, lattice_demo_source_get_emote_packs(self));
}

#ifdef LATTICE_HAVE_PIXBUF
/* A small scene: sky, sun, two ridges, a lake (the demo "screenshot"). */
static void
paint_scene(
	guint8 *px,
	gint    w,
	gint    h,
	gint    stride
){
	gint x;
	gint y;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
		{
			gdouble fx = (gdouble)x / w;
			gdouble fy = (gdouble)y / h;
			gdouble r = 255 * (0.98 - 0.45 * fy);
			gdouble g = 255 * (0.62 - 0.25 * fy + 0.2 * fx * fy);
			gdouble b = 255 * (0.45 + 0.35 * fy);
			gdouble sun = hypot(fx - 0.7, fy - 0.33);
			gdouble ridge1 = 0.55 + 0.08 * sin(fx * 9.0) + 0.04 * sin(fx * 23.0);
			gdouble ridge2 = 0.68 + 0.05 * sin(fx * 5.0 + 1.0) + 0.03 * sin(fx * 17.0);
			guint8 *p = px + y * stride + x * 4;

			if (sun < 0.09)
			{
				r = 255;
				g = 236;
				b = 170;
			}
			if (fy > ridge1)
			{
				r = 72 + 30 * fx;
				g = 62;
				b = 110;
			}
			if (fy > ridge2)
			{
				r = 40;
				g = 44 + 20 * fx;
				b = 78;
			}
			if (fy > 0.84)
			{
				/* the lake mirrors the sky, darker, with the sun's path on it */
				gdouble glint = (fabs(fx - 0.7) < 0.05 + 0.02 * sin(fy * 90.0)) ? 50.0 : 0.0;

				r = 120 - 50 * (fy - 0.84) / 0.16 + glint;
				g = 90 - 20 * (fy - 0.84) / 0.16 + glint * 0.8;
				b = 140 + glint * 0.4;
			}
			p[0] = (guint8)CLAMP(r, 0, 255);
			p[1] = (guint8)CLAMP(g, 0, 255);
			p[2] = (guint8)CLAMP(b, 0, 255);
			p[3] = 255;
		}
}

/* An avatar: a soft two-colour gradient with a ring, seeded by @seed. */
static void
paint_avatar(
	guint8 *px,
	gint    w,
	gint    h,
	gint    stride,
	guint   seed
){
	static const guint8 palette[][6] = {
		{ 245, 169, 127, 203, 100, 160 },
		{ 116, 199, 236, 30, 102, 245 },
		{ 166, 227, 161, 64, 160, 43 },
	};
	const guint8 *c;
	gint x;
	gint y;

	c = palette[seed % G_N_ELEMENTS(palette)];
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
		{
			gdouble t = ((gdouble)x + y) / (w + h);
			gdouble d = hypot((gdouble)x / w - 0.5, (gdouble)y / h - 0.38);
			guint8 *p = px + y * stride + x * 4;
			gdouble k = (d < 0.18) ? 1.25 : ((y > h * 0.62 && fabs((gdouble)x / w - 0.5) < 0.32) ? 1.2 : 1.0);

			p[0] = (guint8)CLAMP((c[0] * (1 - t) + c[3] * t) * k, 0, 255);
			p[1] = (guint8)CLAMP((c[1] * (1 - t) + c[4] * t) * k, 0, 255);
			p[2] = (guint8)CLAMP((c[2] * (1 - t) + c[5] * t) * k, 0, 255);
			p[3] = 255;
		}
}
#endif

/* One object of the PDF below; where it begins goes into @offsets. */
static void
pdf_object(
	GString     *pdf,
	GArray      *offsets,
	const gchar *text
){
	gsize at = pdf->len;

	g_array_append_val(offsets, at);
	g_string_append_printf(pdf, "%u 0 obj\n%s\nendobj\n", offsets->len, text);
}

/* A small PDF: four pages with a title, some lines and a coloured box. */
static GBytes *
demo_pdf(void)
{
	static const gchar * const titles[] = { "Lattice 0.2.0", "What is new", "A page on its side", "Thanks" };
	GString *pdf = g_string_new("%PDF-1.4\n");
	g_autoptr(GArray) offsets = g_array_new(FALSE, FALSE, sizeof(gsize));
	gsize table;
	guint i;

	pdf_object(pdf, offsets, "<< /Type /Catalog /Pages 2 0 R >>");
	pdf_object(pdf, offsets, "<< /Type /Pages /Kids [4 0 R 6 0 R 8 0 R 10 0 R] /Count 4 >>");
	pdf_object(pdf, offsets, "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
	for (i = 0; i < G_N_ELEMENTS(titles); i++)
	{
		g_autoptr(GString) content = g_string_new(NULL);
		g_autofree gchar *page = NULL;
		g_autofree gchar *stream = NULL;
		guint line;

		g_string_append_printf(content, "0.%u 0.45 0.6 rg 60 690 475 6 re f\n0 g BT /F 28 Tf 60 715 Td (%s) Tj ET\n",
		                       i * 2, titles[i]);
		for (line = 0; line < 20; line++)
			g_string_append_printf(content, "BT /F 12 Tf 60 %u Td (Page %u, line %u of the release notes.) Tj ET\n",
			                       660 - line * 24, i + 1, line + 1);
		page = g_strdup_printf("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Rotate %d /Contents %u 0 R "
		                       "/Resources << /Font << /F 3 0 R >> >> >>", i == 2 ? 90 : 0, offsets->len + 2);
		pdf_object(pdf, offsets, page);
		stream = g_strdup_printf("<< /Length %" G_GSIZE_FORMAT " >>\nstream\n%s\nendstream", content->len,
		                         content->str);
		pdf_object(pdf, offsets, stream);
	}
	table = pdf->len;
	g_string_append_printf(pdf, "xref\n0 %u\n0000000000 65535 f \n", offsets->len + 1);
	for (i = 0; i < offsets->len; i++)
		g_string_append_printf(pdf, "%010" G_GSIZE_FORMAT " 00000 n \n", g_array_index(offsets, gsize, i));
	g_string_append_printf(pdf, "trailer\n<< /Size %u /Root 1 0 R >>\nstartxref\n%" G_GSIZE_FORMAT "\n%%%%EOF\n",
	                       offsets->len + 1, table);
	return g_string_free_to_bytes(pdf);
}

/**
 * lattice_demo_source_get_media:
 * @self: a #LatticeDemoSource
 * @mxc_uri: an `mxc://lattice.demo/...` address from the demo
 * @error: return location for a #GError
 *
 * The demo's media, generated on the spot as PNG: the image in the
 * showcase room and the avatars; the animated GIF (written here, needs
 * no image library); the release file is a short stand-in
 * (an xz header and a note).  Unknown addresses fail with
 * %LATTICE_ERROR_NOT_FOUND; without gdk-pixbuf every address does
 * (%LATTICE_ERROR_NOT_SUPPORTED).
 *
 * Returns: (transfer full): the bytes (PNG for images), or %NULL
 */
GBytes *
lattice_demo_source_get_media(
	LatticeDemoSource  *self,
	const gchar        *mxc_uri,
	GError            **error
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	g_return_val_if_fail(mxc_uri != NULL, NULL);
	/* the release "tarball": an xz header and a note, not a real archive */
	if (g_strcmp0(mxc_uri, DEMO_AUDIO_MXC) == 0)
		return demo_wav(DEMO_AUDIO_SECONDS, 0);
	if (g_strcmp0(mxc_uri, DEMO_GIF_MXC) == 0)
		return demo_gif();
	if (g_strcmp0(mxc_uri, DEMO_VIDEO_MXC) == 0)
		return demo_avi();
	if (g_str_has_prefix(mxc_uri, "mxc://lattice.demo/voice-note-"))
	{
		guint64 seconds = g_ascii_strtoull(mxc_uri + strlen("mxc://lattice.demo/voice-note-"), NULL, 10);

		return demo_wav((guint)CLAMP(seconds, 1, 60), 3);
	}
	if (g_strcmp0(mxc_uri, LATTICE_DEMO_PDF_MXC) == 0)
		return demo_pdf();
	if (g_strcmp0(mxc_uri, LATTICE_DEMO_PAGE_MXC) == 0)
	{
		static const gchar demo_page[] =
			"<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n<title>Lattice 0.2.0</title>\n"
			"<style>body { font-family: serif; } .new { color: teal; }</style>\n"
			"<script>document.title = \"never run\";</script>\n</head>\n<body>\n"
			"<header><h1>Lattice 0.2.0</h1></header>\n<main>\n"
			"<section><h2>What is new</h2>\n<ul>\n<li>Themes: <code>ui.theme</code> takes a name</li>\n"
			"<li>A <strong>terminal</strong> frontend</li>\n</ul></section>\n"
			"<section><h2>State</h2>\n<table><tr><th>Part</th><th>State</th></tr>\n"
			"<tr><td>Themes</td><td>done</td></tr>\n<tr><td>Calls</td><td>later</td></tr></table></section>\n"
			"<figure><img src=\"https://example.org/screenshot.png\" alt=\"a screenshot\">"
			"<figcaption>The room list</figcaption></figure>\n"
			"<p>More in <a href=\"https://example.org/docs\">the documentation</a>.</p>\n"
			"</main>\n<footer>AGPL-3.0-or-later</footer>\n</body>\n</html>\n";

		return g_bytes_new_static(demo_page, sizeof demo_page - 1);
	}
	if (g_strcmp0(mxc_uri, LATTICE_DEMO_NOTES_MXC) == 0)
	{
		static const gchar demo_notes[] =
			"# Lattice 0.2.0\n\nThe **second** release, with *themes* and a terminal frontend.\n\n"
			"## What is new\n\n- Themes: `ui.theme` takes a name\n- A terminal frontend\n"
			"- Links: [the documentation](https://example.org/docs)\n\n"
			"> Back up your configuration first.\n\n"
			"## Try it\n\n```sh\nmake GTK=0 TUI=1 clean all install-local LOCAL_BINDIR=$HOME/bin "
			"LOCAL_DATADIR=$HOME/.local/share\nlattice --backend tui   # in a terminal\n```\n\n"
			"| Part | State |\n|---|---|\n| Themes | done |\n| Calls | later |\n\n"
			"a_long_word_that_no_line_of_a_phone_can_ever_hold_without_being_cut_somewhere\n";

		return g_bytes_new_static(demo_notes, sizeof demo_notes - 1);
	}
	if (g_strcmp0(mxc_uri, "mxc://lattice.demo/lattice-0.2.0") == 0)
	{
		static const gchar demo_tarball[] = "\xfd" "7zXZ" "\n(the lattice demo has no real release here)\n";

		return g_bytes_new_static(demo_tarball, sizeof demo_tarball - 1);
	}
#ifdef LATTICE_HAVE_PIXBUF
	{
		g_autoptr(GdkPixbuf) pixbuf = NULL;
		gchar *buffer;
		gsize size;
		gint w;
		gint h;
		guint seed;

		if (g_strcmp0(mxc_uri, "mxc://lattice.demo/timeline-redesign") == 0 ||
		    g_strcmp0(mxc_uri, "mxc://lattice.demo/ridge-at-dusk") == 0)
		{
			w = 800;
			h = 500;
			seed = 0;
		}
		else if (g_str_has_prefix(mxc_uri, "mxc://lattice.demo/avatar-"))
		{
			w = h = 96;
			seed = (guint)g_str_hash(mxc_uri);
		}
		else if (g_str_has_prefix(mxc_uri, DEMO_EMOTE_PREFIX))
		{
			w = h = 64;
			seed = (guint)g_str_hash(mxc_uri) * 7u;
		}
		else
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the demo has no such media");
			return NULL;
		}
		pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
		if (w == 800)
			paint_scene(gdk_pixbuf_get_pixels(pixbuf), w, h, gdk_pixbuf_get_rowstride(pixbuf));
		else
			paint_avatar(gdk_pixbuf_get_pixels(pixbuf), w, h, gdk_pixbuf_get_rowstride(pixbuf), seed);
		if (!gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, "png", error, NULL))
			return NULL;
		return g_bytes_new_take(buffer, size);
	}
#else
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this build cannot make images");
	return NULL;
#endif
}

/**
 * lattice_demo_source_set_url_previews:
 * @self: a #LatticeDemoSource
 * @enabled: security.url_previews
 *
 * The demo's link previews follow the option like a real account's
 * would: on, the release room's link shows its (made-up, offline)
 * preview; off, none.  The demo never fetches anything.
 */
void
lattice_demo_source_set_url_previews(
	LatticeDemoSource *self,
	gboolean           enabled
){
	LatticeTimelineModel *tl;
	g_autoptr(LatticeUrlPreview) preview = NULL;

	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	tl = g_hash_table_lookup(self->timelines, "!releases:lattice.demo");
	if (tl == NULL)
		return;
	if (enabled)
		preview = lattice_url_preview_new("https://lattice.demo/releases/0.2.0", "lattice 0.2.0: rendering and chat "
		                                  "view-models",
		                                  "The allowlist sanitizer, Markdown out, BlurHash, run grouping and the "
		                                  "timeline model land in the library, with headless tests.",
		                                  "lattice.demo", "mxc://lattice.demo/ridge-at-dusk", 800, 500);
	lattice_timeline_model_set_url_preview(tl, "$rel-2", preview);
}

/* One of the user's own messages with media, for the function below. */
static void
post_own_media(
	LatticeTimelineModel    *tl,
	const gchar             *event_id,
	gint64                   ts,
	LatticeTimelineItemKind  kind,
	const gchar             *mxc,
	const gchar             *mimetype,
	guint                    width,
	guint                    height,
	const gchar             *filename
){
	LatticeEventData *data = message(event_id, &user_you, ts, kind, NULL, FALSE);

	lattice_event_data_set_body(data, filename, NULL);
	lattice_event_data_set_media(data, mxc, mimetype, g_str_has_prefix(mimetype, "text/") ? 2645 : 2812345, width,
	                             height, NULL);
	lattice_event_data_set_media_filename(data, filename);
	lattice_event_data_set_reply(data, "$w-1v", NULL);
	post(tl, data);
}

/**
 * lattice_demo_source_add_own_previews:
 * @self: a #LatticeDemoSource
 *
 * Adds the user's own messages with everything that shows a preview to the
 * weekend room: a video link, a link with a preview (long words, a
 * picture), an image, an animation, a video, an audio file, a file and a
 * voice message, most of them replies.  An own message has the least room,
 * so it is the first that does not fit a phone; the demo itself only has
 * other people's.  For the frontends' checks (make gui-smoke).
 */
void
lattice_demo_source_add_own_previews(
	LatticeDemoSource *self
){
	static const gchar page[] = "https://lattice.demo/a_page_whose_address_goes_on_and_on_without_any_place_to_break_it";
	static const gchar long_name[] = "a_photo_from_the_trail_with_a_name_no_phone_can_show_on_one_line.png";
	LatticeTimelineModel *tl;
	LatticeEventData *data;
	g_autoptr(LatticeUrlPreview) preview = NULL;
	gint64 ts;

	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	tl = g_hash_table_lookup(self->timelines, "!weekend:lattice.demo");
	if (tl == NULL)
		return;
	ts = self->now_ms - 60000;
	data = message("$own-link", &user_you, ts, LATTICE_TIMELINE_ITEM_KIND_TEXT,
	               "https://www.youtube.com/watch?v=lattice-demo", FALSE);
	lattice_event_data_set_reply(data, "$w-1v", NULL);
	post(tl, data);
	data = message("$own-page", &user_you, ts + 1000, LATTICE_TIMELINE_ITEM_KIND_TEXT, page, FALSE);
	lattice_event_data_set_reply(data, "$w-1v", NULL);
	post(tl, data);
	preview = lattice_url_preview_new(page, "Donaudampfschifffahrtselektrizitaetenhauptbetriebswerk",
	                                  "https://lattice.demo/another_address_that_goes_on_and_on_without_a_break",
	                                  "a.very.long.name.of.a.site.lattice.demo", "mxc://lattice.demo/ridge-at-dusk",
	                                  800, 500);
	lattice_timeline_model_set_url_preview(tl, "$own-page", preview);
	post_own_media(tl, "$own-image", ts + 2000, LATTICE_TIMELINE_ITEM_KIND_IMAGE, "mxc://lattice.demo/ridge-at-dusk",
	               "image/png", 1600, 1000, long_name);
	post_own_media(tl, "$own-tall", ts + 3000, LATTICE_TIMELINE_ITEM_KIND_IMAGE, "mxc://lattice.demo/ridge-at-dusk",
	               "image/png", 0, 0, long_name);
	post_own_media(tl, "$own-gif", ts + 4000, LATTICE_TIMELINE_ITEM_KIND_IMAGE, DEMO_GIF_MXC, "image/gif", DEMO_GIF_W,
	               DEMO_GIF_H, "lattice-drift.gif");
	post_own_media(tl, "$own-video", ts + 5000, LATTICE_TIMELINE_ITEM_KIND_VIDEO, DEMO_VIDEO_MXC, "video/x-msvideo",
	               DEMO_VIDEO_W, DEMO_VIDEO_H, long_name);
	post_own_media(tl, "$own-audio", ts + 6000, LATTICE_TIMELINE_ITEM_KIND_AUDIO, DEMO_AUDIO_MXC, "audio/wav", 0, 0,
	               long_name);
	post_own_media(tl, "$own-file", ts + 7000, LATTICE_TIMELINE_ITEM_KIND_FILE, "mxc://lattice.demo/lattice-0.2.0",
	               "application/x-xz", 0, 0, long_name);
	post(tl, demo_voice("$own-voice", &user_you, ts + 8000, 3605000, 5));
	post_own_media(tl, "$own-notes", ts + 9000, LATTICE_TIMELINE_ITEM_KIND_FILE, LATTICE_DEMO_NOTES_MXC,
	               "text/markdown", 0, 0, "release-notes.md");
	post_own_media(tl, "$own-html", ts + 10000, LATTICE_TIMELINE_ITEM_KIND_FILE, LATTICE_DEMO_PAGE_MXC,
	               "text/html", 0, 0, "release-notes.html");
	post_own_media(tl, "$own-pdf", ts + 11000, LATTICE_TIMELINE_ITEM_KIND_FILE, LATTICE_DEMO_PDF_MXC,
	               "application/pdf", 0, 0, "release-notes.pdf");
}

/**
 * lattice_demo_source_get_threads:
 * @self: a #LatticeDemoSource
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the room's threads, a
 *   #GListModel of #LatticeThread (newest activity first), or %NULL for a
 *   room the demo does not have
 */
GListModel *
lattice_demo_source_get_threads(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL || !g_hash_table_contains(self->timelines, room_id))
		return NULL;
	return lattice_demo_threads_get_list(self->threads, room_id);
}

/**
 * lattice_demo_source_get_thread_timeline:
 * @self: a #LatticeDemoSource
 * @room_id: a room id
 * @root_id: the event id of a message in that room
 *
 * The thread view of @root_id (made on first use: any message can start
 * a thread).
 *
 * Returns: (transfer none) (nullable): the thread's timeline
 */
LatticeTimelineModel *
lattice_demo_source_get_thread_timeline(
	LatticeDemoSource *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL)
		return NULL;
	return lattice_demo_threads_get_view(self->threads, room_id, root_id,
	                                     g_hash_table_lookup(self->timelines, room_id));
}

/**
 * lattice_demo_source_mark_read:
 * @self: a #LatticeDemoSource
 * @room_id: a demo room
 *
 * The room was read: its unread and highlight counts go to zero (the demo
 * keeps no receipts).
 */
void
lattice_demo_source_mark_read(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	LatticeRoomData *data;

	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	data = (room_id != NULL) ? g_hash_table_lookup(self->room_data, room_id) : NULL;
	if (data == NULL)
		return;
	lattice_room_data_set_counts(data, 0, 0);
	lattice_room_list_model_update_room(self->rooms, data);
}

/**
 * lattice_demo_source_set_room_tags:
 * @self: a #LatticeDemoSource
 * @room_id: a room id
 * @tags: (array zero-terminated=1) (nullable): the room's tags now
 *
 * The demo's stand-in for m.tag: the room's tags (its group) change in
 * memory, and with them its favourite and low-priority flags.
 */
void
lattice_demo_source_set_room_tags(
	LatticeDemoSource   *self,
	const gchar         *room_id,
	const gchar * const *tags
){
	LatticeRoomData *data;
	LatticeRoomFlags flags;

	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	data = (room_id != NULL) ? g_hash_table_lookup(self->room_data, room_id) : NULL;
	if (data == NULL)
		return;
	lattice_room_data_set_tags(data, tags != NULL ? tags : (const gchar * const []){ NULL });
	flags = data->flags & ~(LATTICE_ROOM_FLAGS_FAVOURITE | LATTICE_ROOM_FLAGS_LOW_PRIORITY);
	if (tags != NULL && g_strv_contains(tags, LATTICE_ROOM_GROUP_FAVOURITES))
		flags |= LATTICE_ROOM_FLAGS_FAVOURITE;
	if (tags != NULL && g_strv_contains(tags, LATTICE_ROOM_GROUP_LOW_PRIORITY))
		flags |= LATTICE_ROOM_FLAGS_LOW_PRIORITY;
	lattice_room_data_set_flags(data, flags);
	lattice_room_list_model_update_room(self->rooms, data);
}

/**
 * lattice_demo_source_mark_thread_read:
 * @self: a #LatticeDemoSource
 * @room_id: a room id
 * @root_id: a thread root
 *
 * The thread was read: its unread counts go to zero.
 */
void
lattice_demo_source_mark_thread_read(
	LatticeDemoSource *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	g_return_if_fail(LATTICE_IS_DEMO_SOURCE(self));
	if (room_id != NULL && root_id != NULL)
		lattice_demo_threads_mark_read(self->threads, room_id, root_id);
}

/**
 * lattice_demo_source_get_emote_packs:
 * @self: a #LatticeDemoSource
 *
 * The demo account's image pack ("Lattice": :lattice:, :party:, :ship:),
 * as an account's personal pack, for the custom emoji in completion, the
 * sticker picker and the inline emoji of the showcase room.
 *
 * Returns: (transfer none): a #GListModel of #LatticeStickerPack
 */
GListModel *
lattice_demo_source_get_emote_packs(
	LatticeDemoSource *self
){
	static const struct
	{
		const gchar *code;
		const gchar *url;
		const gchar *body;
	} emotes[] = {
		{ "lattice", DEMO_EMOTE_LATTICE, "The lattice logo" },
		{ "party", DEMO_EMOTE_PARTY, "Party" },
		{ "ship", DEMO_EMOTE_SHIP, "Ship it" },
	};
	g_autoptr(LatticeStickerPack) pack = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (self->emotes != NULL)
		return G_LIST_MODEL(self->emotes);
	self->emotes = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	pack = lattice_sticker_pack_new("user", "Lattice", NULL);
	lattice_sticker_pack_set_usage(pack, LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER);
	lattice_sticker_pack_set_source_internal(pack, LATTICE_STICKER_PACK_SOURCE_USER, NULL, NULL);
	for (i = 0; i < G_N_ELEMENTS(emotes); i++)
	{
		g_autoptr(LatticeSticker) sticker = lattice_sticker_new(emotes[i].code, NULL);

		lattice_sticker_set_url(sticker, emotes[i].url, NULL);
		lattice_sticker_set_body(sticker, emotes[i].body);
		lattice_sticker_set_info(sticker, "image/png", 64, 64, 0);
		lattice_sticker_pack_add_sticker(pack, sticker, NULL);
	}
	g_list_store_append(self->emotes, pack);
	return G_LIST_MODEL(self->emotes);
}

/**
 * lattice_demo_source_get_live_locations:
 * @self: a #LatticeDemoSource
 * @room_id: a demo room id
 *
 * Returns: (transfer none): the room's live-location shares, a
 *   #GListModel of #LatticeLiveLocation
 */
GListModel *
lattice_demo_source_get_live_locations(
	LatticeDemoSource *self,
	const gchar       *room_id
){
	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	return lattice_demo_polls_get_live(self->polls, room_id);
}

/* ── calls (lattice-call-demo.c) ─────────────────────────────────────── */

/* The people already in the demo's call (Design sync). */
static const LatticeCallDemoPerson demo_call_people[] = {
	{ "@alice:lattice.demo", "Alice Chen", "mxc://lattice.demo/avatar-alice",
	  "pattern=ball background-color=0xff1e1e2e foreground-color=0xff89b4fa", FALSE, TRUE, NULL },
	{ "@eve:matrix.org", "Eve Novak", NULL, "pattern=smpte", TRUE, FALSE, NULL },
	/* camera off, presenting: her shared screen is a test pattern */
	{ "@carol:lattice.demo", "Carol Diaz", "mxc://lattice.demo/avatar-carol", NULL, FALSE, FALSE,
	  "pattern=colors" },
};

/*
 * lattice_demo_source_get_call_internal:
 *
 * The demo room's LatticeCall, made on first use with @config: Design
 * sync has three people in it; every other room starts empty (joining
 * shows "waiting for others").  NULL for a room the demo does not have.
 */
LatticeCall *
lattice_demo_source_get_call_internal(
	LatticeDemoSource *self,
	const gchar       *room_id,
	LatticeConfig     *config
){
	LatticeCall *call;
	LatticeRoomData *data;
	gboolean with_people;

	g_return_val_if_fail(LATTICE_IS_DEMO_SOURCE(self), NULL);
	if (room_id == NULL)
		return NULL;
	call = g_hash_table_lookup(self->calls, room_id);
	if (call != NULL)
		return call;
	data = g_hash_table_lookup(self->room_data, room_id);
	if (data == NULL || (data->flags & (LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE)) != 0)
		return NULL;
	with_people = g_strcmp0(room_id, LATTICE_DEMO_CALL_ROOM_ID) == 0;
	call = lattice_call_new_demo_internal(room_id, config, (data->flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0,
	                                      (data->flags & LATTICE_ROOM_FLAGS_DM) != 0,
	                                      with_people ? demo_call_people : NULL,
	                                      with_people ? G_N_ELEMENTS(demo_call_people) : 0);
	g_hash_table_insert(self->calls, g_strdup(room_id), call);
	return call;
}

/*
 * lattice_demo_source_ring_internal:
 *
 * Makes @room_id's call ring as if its first other member called (a video
 * call).  Returns the call, or NULL.
 */
LatticeCall *
lattice_demo_source_ring_internal(
	LatticeDemoSource *self,
	const gchar       *room_id,
	LatticeConfig     *config
){
	LatticeCall *call;
	GListStore *members;
	guint i;
	guint n;

	call = lattice_demo_source_get_call_internal(self, room_id, config);
	members = g_hash_table_lookup(self->members, room_id);
	if (call == NULL || members == NULL)
		return NULL;
	n = g_list_model_get_n_items(G_LIST_MODEL(members));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(G_LIST_MODEL(members), i);

		if (g_strcmp0(lattice_member_get_user_id(m), LATTICE_DEMO_OWN_USER_ID) == 0)
			continue;
		lattice_call_demo_ring(call, lattice_member_get_user_id(m), lattice_member_get_display_name(m));
		return call;
	}
	return NULL;
}
