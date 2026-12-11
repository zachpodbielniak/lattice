/* lattice-pinned-messages.c - a room's pinned messages, as rows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a frontend's "Pinned messages" banner and list show: the room's
 * pinned messages (m.room.pinned_events, through LatticeRoom), newest
 * pin first, as LatticeTimelineItem rows.
 *
 *   - A pinned message loaded in the room's timeline is that row itself,
 *     so an edit or a reaction shows as it does in the timeline.
 *   - One that is not loaded (pinned long ago) is fetched once
 *     (lattice_app_fetch_event_async(): the homeserver, decrypted); until
 *     it arrives it is not listed, and #LatticePinnedMessages:loading is
 *     set.  One that cannot be fetched stays out.
 *   - A removed (redacted) message is not listed, even if still pinned.
 *
 * Everything runs on the main loop and never waits: fetches are async,
 * and a burst of changes (the pins, the timeline) is folded into one
 * refresh on the next idle.
 */

#include "lattice.h"

#include <string.h>

struct _LatticePinnedMessages
{
	GObject               parent_instance;
	LatticeApp           *app;        /* ref */
	gchar                *room_id;
	LatticeRoom          *room;       /* ref, nullable */
	LatticeTimelineModel *timeline;   /* ref, nullable */
	gulong                room_id_changed;
	gulong                timeline_changed;
	GListStore           *items;      /* LatticeTimelineItem, newest pin first */
	guint                 n_pinned;
	GHashTable           *fetched;    /* event id -> LatticeTimelineItem, or NULL when it failed */
	GHashTable           *fetching;   /* event id -> TRUE */
	GCancellable         *cancellable;
	guint                 idle_id;
};

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_N_PINNED,
	PROP_LOADING,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticePinnedMessages, lattice_pinned_messages, G_TYPE_OBJECT)

static void refresh(LatticePinnedMessages *self);

/* a fetched row, or NULL (a fetch that failed) */
static void
unref_row(
	gpointer data
){
	if (data != NULL)
		g_object_unref(data);
}

static gboolean
on_idle_refresh(
	gpointer data
){
	LatticePinnedMessages *self = data;

	self->idle_id = 0;
	refresh(self);
	return G_SOURCE_REMOVE;
}

static void
refresh_soon(
	LatticePinnedMessages *self
){
	if (self->idle_id == 0)
		self->idle_id = g_idle_add(on_idle_refresh, self);
}

static void
on_room_changed(
	LatticeRoom *room,
	gpointer     user_data
){
	(void)room;
	refresh_soon(user_data);
}

static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	refresh_soon(user_data);
}

typedef struct
{
	LatticePinnedMessages *self;  /* ref */
	gchar                 *event_id;
} Fetch;

static void
on_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fetch *f = user_data;
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item = lattice_app_fetch_event_finish(LATTICE_APP(source), result, &error);

	if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		g_hash_table_remove(f->self->fetching, f->event_id);
		/* found or not, asked once: a failure is remembered as NULL */
		g_hash_table_replace(f->self->fetched, g_strdup(f->event_id), item);
		item = NULL;
		refresh_soon(f->self);
	}
	g_clear_object(&item);
	g_object_unref(f->self);
	g_free(f->event_id);
	g_free(f);
}

/* the row for @event_id: the timeline's, else a fetched one (asked for
 * once); NULL while it is not there */
static LatticeTimelineItem *
row_for(
	LatticePinnedMessages *self,
	const gchar           *event_id
){
	LatticeTimelineItem *item = self->timeline != NULL ? lattice_timeline_model_lookup(self->timeline, event_id, NULL)
	                                                   : NULL;
	Fetch *f;

	if (item != NULL)
		return item;
	if (g_hash_table_contains(self->fetched, event_id))
		return g_hash_table_lookup(self->fetched, event_id);
	if (g_hash_table_contains(self->fetching, event_id))
		return NULL;
	g_hash_table_add(self->fetching, g_strdup(event_id));
	f = g_new0(Fetch, 1);
	f->self = g_object_ref(self);
	f->event_id = g_strdup(event_id);
	lattice_app_fetch_event_async(self->app, self->room_id, event_id, self->cancellable, on_fetched, f);
	return NULL;
}

/* the pins read again: the rows, newest pin first */
static void
refresh(
	LatticePinnedMessages *self
){
	g_auto(GStrv) pins = self->room != NULL ? lattice_room_get_pinned_events(self->room) : NULL;
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	guint n = pins != NULL ? g_strv_length(pins) : 0;
	guint old_n = g_list_model_get_n_items(G_LIST_MODEL(self->items));
	gboolean was_loading = g_hash_table_size(self->fetching) > 0;
	gboolean same;
	guint i;

	for (i = n; i > 0; i--)
	{
		LatticeTimelineItem *item = row_for(self, pins[i - 1]);

		if (item != NULL && lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			g_ptr_array_add(rows, item);
	}
	same = rows->len == old_n;
	for (i = 0; same && i < rows->len; i++)
	{
		g_autoptr(GObject) have = g_list_model_get_item(G_LIST_MODEL(self->items), i);

		same = have == g_ptr_array_index(rows, i);
	}
	if (!same)
		g_list_store_splice(self->items, 0, old_n, rows->pdata, rows->len);
	if (n != self->n_pinned)
	{
		self->n_pinned = n;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_N_PINNED]);
	}
	if (was_loading != (g_hash_table_size(self->fetching) > 0))
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LOADING]);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
lattice_pinned_messages_dispose(
	GObject *object
){
	LatticePinnedMessages *self = LATTICE_PINNED_MESSAGES(object);

	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_handle_id(&self->idle_id, g_source_remove);
	if (self->room != NULL && self->room_id_changed != 0)
		g_signal_handler_disconnect(self->room, self->room_id_changed);
	self->room_id_changed = 0;
	if (self->timeline != NULL && self->timeline_changed != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_changed);
	self->timeline_changed = 0;
	g_clear_object(&self->room);
	g_clear_object(&self->timeline);
	g_clear_object(&self->app);
	G_OBJECT_CLASS(lattice_pinned_messages_parent_class)->dispose(object);
}

static void
lattice_pinned_messages_finalize(
	GObject *object
){
	LatticePinnedMessages *self = LATTICE_PINNED_MESSAGES(object);

	g_clear_object(&self->cancellable);
	g_clear_object(&self->items);
	g_hash_table_unref(self->fetched);
	g_hash_table_unref(self->fetching);
	g_free(self->room_id);
	G_OBJECT_CLASS(lattice_pinned_messages_parent_class)->finalize(object);
}

static void
lattice_pinned_messages_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticePinnedMessages *self = LATTICE_PINNED_MESSAGES(object);

	switch (prop_id)
	{
	case PROP_ROOM_ID:
		g_value_set_string(value, self->room_id);
		break;
	case PROP_N_PINNED:
		g_value_set_uint(value, self->n_pinned);
		break;
	case PROP_LOADING:
		g_value_set_boolean(value, lattice_pinned_messages_get_loading(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_pinned_messages_class_init(
	LatticePinnedMessagesClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_pinned_messages_dispose;
	object_class->finalize = lattice_pinned_messages_finalize;
	object_class->get_property = lattice_pinned_messages_get_property;

	/**
	 * LatticePinnedMessages:room-id:
	 *
	 * The room.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePinnedMessages:n-pinned:
	 *
	 * How many messages the room has pinned (some may not be listed:
	 * still being fetched, removed, or not to be found).
	 */
	props[PROP_N_PINNED] = g_param_spec_uint("n-pinned", NULL, NULL, 0, G_MAXUINT, 0,
	                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	/**
	 * LatticePinnedMessages:loading:
	 *
	 * Whether pinned messages are still being fetched.
	 */
	props[PROP_LOADING] = g_param_spec_boolean("loading", NULL, NULL, FALSE,
	                                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticePinnedMessages::changed:
	 *
	 * The list was read again (the pins changed, a message arrived or
	 * changed).  The items model says what moved; this says "draw again".
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_pinned_messages_init(
	LatticePinnedMessages *self
){
	self->items = g_list_store_new(LATTICE_TYPE_TIMELINE_ITEM);
	self->fetched = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, unref_row);
	self->fetching = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->cancellable = g_cancellable_new();
}

/**
 * lattice_pinned_messages_new:
 * @app: the #LatticeApp
 * @room_id: a room
 *
 * The room's pinned messages, kept up to date while the object lives.
 *
 * Returns: (transfer full): the model
 */
LatticePinnedMessages *
lattice_pinned_messages_new(
	LatticeApp  *app,
	const gchar *room_id
){
	LatticePinnedMessages *self;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_PINNED_MESSAGES, NULL);
	self->app = g_object_ref(app);
	self->room_id = g_strdup(room_id);
	self->room = lattice_app_get_room(app, room_id);
	if (self->room != NULL)
	{
		g_object_ref(self->room);
		self->room_id_changed = g_signal_connect(self->room, "changed", G_CALLBACK(on_room_changed), self);
	}
	self->timeline = lattice_app_get_timeline(app, room_id);
	if (self->timeline != NULL)
	{
		g_object_ref(self->timeline);
		self->timeline_changed = g_signal_connect(self->timeline, "items-changed", G_CALLBACK(on_timeline_changed),
		                                          self);
	}
	refresh(self);
	return self;
}

/**
 * lattice_pinned_messages_get_room_id:
 * @self: a #LatticePinnedMessages
 *
 * Returns: the room
 */
const gchar *
lattice_pinned_messages_get_room_id(
	LatticePinnedMessages *self
){
	g_return_val_if_fail(LATTICE_IS_PINNED_MESSAGES(self), NULL);
	return self->room_id;
}

/**
 * lattice_pinned_messages_get_items:
 * @self: a #LatticePinnedMessages
 *
 * Returns: (transfer none): a #GListModel of #LatticeTimelineItem, the
 *   newest pin first
 */
GListModel *
lattice_pinned_messages_get_items(
	LatticePinnedMessages *self
){
	g_return_val_if_fail(LATTICE_IS_PINNED_MESSAGES(self), NULL);
	return G_LIST_MODEL(self->items);
}

/**
 * lattice_pinned_messages_get_n_pinned:
 * @self: a #LatticePinnedMessages
 *
 * Returns: how many messages are pinned (listed or not)
 */
guint
lattice_pinned_messages_get_n_pinned(
	LatticePinnedMessages *self
){
	g_return_val_if_fail(LATTICE_IS_PINNED_MESSAGES(self), 0);
	return self->n_pinned;
}

/**
 * lattice_pinned_messages_get_loading:
 * @self: a #LatticePinnedMessages
 *
 * Returns: whether pinned messages are still being fetched
 */
gboolean
lattice_pinned_messages_get_loading(
	LatticePinnedMessages *self
){
	g_return_val_if_fail(LATTICE_IS_PINNED_MESSAGES(self), FALSE);
	return g_hash_table_size(self->fetching) > 0;
}

/**
 * lattice_pinned_messages_describe:
 * @item: a pinned message
 *
 * One line for a banner or a list: "Alice: the text" (the text as the
 * timeline shows it, formatting gone; an attachment by its kind and name;
 * line breaks as spaces; at most 200 characters).
 *
 * Returns: (transfer full): the line
 */
gchar *
lattice_pinned_messages_describe(
	LatticeTimelineItem *item
){
	const gchar *body;
	const gchar *what = NULL;
	g_autoptr(GString) line = g_string_new(NULL);
	glong chars;
	gchar *p;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), NULL);
	/* the text as the timeline shows it (no Markdown stars), else the body */
	body = lattice_timeline_item_get_rich_text(item) != NULL
	       ? lattice_rich_text_get_text(lattice_timeline_item_get_rich_text(item))
	       : lattice_timeline_item_get_body(item);
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		what = "Image";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		what = "Video";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		what = lattice_timeline_item_get_is_voice(item) ? "Voice message" : "Audio";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		what = "File";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
		what = "Sticker";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		what = "Location";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
		what = "Poll";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		what = "Game";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE:
		body = "Unable to decrypt this message";
		break;
	default:
		break;
	}
	g_string_append_printf(line, "%s: ", lattice_timeline_item_get_sender_name(item) != NULL
	                       ? lattice_timeline_item_get_sender_name(item) : lattice_timeline_item_get_sender_id(item));
	if (what != NULL)
		g_string_append_printf(line, "%s%s%s", what, body != NULL && *body != '\0' ? " \xc2\xb7 " : "",
		                       body != NULL ? body : "");
	else
		g_string_append(line, body != NULL ? body : "");
	for (p = line->str; *p != '\0'; p++)
		if (*p == '\n' || *p == '\r' || *p == '\t')
			*p = ' ';
	chars = g_utf8_strlen(line->str, -1);
	if (chars > 200)
	{
		g_string_truncate(line, (gsize)(g_utf8_offset_to_pointer(line->str, 199) - line->str));
		g_string_append(line, "\xe2\x80\xa6");
	}
	return g_string_free(g_steal_pointer(&line), FALSE);
}
