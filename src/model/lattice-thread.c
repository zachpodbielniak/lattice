/* lattice-thread.c - one thread of a room (m.thread), live
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeThread is what both frontends draw for a thread: in the
 * room's thread list (lattice_app_get_threads()) and as the summary
 * under its root message (lattice_timeline_item_get_thread()).  The
 * same object is shared by both places and updated in place by its
 * source (the matrix-glib bridge, the demo account); every change that
 * a row should redraw emits LatticeThread::changed once, after the
 * property notifications.
 *
 * Every string comes from other people (names, message text), so the
 * setters make it valid UTF-8, strip control characters and cap its
 * length: it is plain text, never markup.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"

/* Longest name and preview kept, in characters. */
#define THREAD_NAME_MAX    (256)
#define THREAD_PREVIEW_MAX (240)

/**
 * LatticeThread:
 *
 * A thread: its root, how many replies it has, the newest one, whether
 * the user took part, and its unread counts.
 */
struct _LatticeThread
{
	GObject  parent_instance;

	gchar   *room_id;
	gchar   *root_id;
	gchar   *root_sender;
	gchar   *root_preview;
	gint64   root_ts;
	guint    reply_count;
	gchar   *latest_sender;
	gchar   *latest_preview;
	gint64   latest_ts;
	gboolean participated;
	guint    unread;
	guint    highlight;
};

G_DEFINE_FINAL_TYPE(LatticeThread, lattice_thread, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ROOM_ID,
	PROP_ROOT_ID,
	PROP_ROOT_SENDER,
	PROP_ROOT_PREVIEW,
	PROP_REPLY_COUNT,
	PROP_LATEST_SENDER,
	PROP_LATEST_PREVIEW,
	PROP_LATEST_TIMESTAMP,
	PROP_PARTICIPATED,
	PROP_UNREAD_COUNT,
	PROP_HIGHLIGHT_COUNT,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* Untrusted text: valid UTF-8, no controls, bounded; NULL stays NULL. */
static gchar *
clean_text(
	const gchar *text,
	guint        max_chars
){
	g_autofree gchar *valid = NULL;
	gchar *clean;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	clean = lattice_rich_strip_controls(valid, -1);
	if (g_utf8_strlen(clean, -1) > (glong)max_chars)
	{
		gchar *cut;

		cut = g_utf8_substring(clean, 0, max_chars);
		g_free(clean);
		clean = cut;
	}
	return clean;
}

/* Replaces *@field with a cleaned copy of @text; TRUE when it changed. */
static gboolean
set_text(
	LatticeThread *self,
	gchar        **field,
	const gchar   *text,
	guint          max_chars,
	guint          prop
){
	g_autofree gchar *clean = NULL;

	clean = clean_text(text, max_chars);
	if (g_strcmp0(*field, clean) == 0)
		return FALSE;
	g_free(*field);
	*field = g_steal_pointer(&clean);
	g_object_notify_by_pspec(G_OBJECT(self), props[prop]);
	return TRUE;
}

static void
lattice_thread_finalize(
	GObject *object
){
	LatticeThread *self;

	self = LATTICE_THREAD(object);
	g_free(self->room_id);
	g_free(self->root_id);
	g_free(self->root_sender);
	g_free(self->root_preview);
	g_free(self->latest_sender);
	g_free(self->latest_preview);
	G_OBJECT_CLASS(lattice_thread_parent_class)->finalize(object);
}

static void
lattice_thread_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeThread *self;

	self = LATTICE_THREAD(object);
	switch (prop_id)
	{
	case PROP_ROOM_ID:
		g_value_set_string(value, self->room_id);
		break;
	case PROP_ROOT_ID:
		g_value_set_string(value, self->root_id);
		break;
	case PROP_ROOT_SENDER:
		g_value_set_string(value, self->root_sender);
		break;
	case PROP_ROOT_PREVIEW:
		g_value_set_string(value, self->root_preview);
		break;
	case PROP_REPLY_COUNT:
		g_value_set_uint(value, self->reply_count);
		break;
	case PROP_LATEST_SENDER:
		g_value_set_string(value, self->latest_sender);
		break;
	case PROP_LATEST_PREVIEW:
		g_value_set_string(value, self->latest_preview);
		break;
	case PROP_LATEST_TIMESTAMP:
		g_value_set_int64(value, self->latest_ts);
		break;
	case PROP_PARTICIPATED:
		g_value_set_boolean(value, self->participated);
		break;
	case PROP_UNREAD_COUNT:
		g_value_set_uint(value, self->unread);
		break;
	case PROP_HIGHLIGHT_COUNT:
		g_value_set_uint(value, self->highlight);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_thread_class_init(
	LatticeThreadClass *klass
){
	GObjectClass *object_class;
	GParamFlags ro;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_thread_finalize;
	object_class->get_property = lattice_thread_get_property;
	ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY;

	/**
	 * LatticeThread:room-id:
	 *
	 * The room the thread is in.
	 */
	props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:root-id:
	 *
	 * The event id of the thread's root message.
	 */
	props[PROP_ROOT_ID] = g_param_spec_string("root-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:root-sender:
	 *
	 * Who wrote the root message, or %NULL while it is not loaded.
	 */
	props[PROP_ROOT_SENDER] = g_param_spec_string("root-sender", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:root-preview:
	 *
	 * The root message as one plain-text line ("Alice: …"), or %NULL.
	 */
	props[PROP_ROOT_PREVIEW] = g_param_spec_string("root-preview", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:reply-count:
	 *
	 * How many replies the thread has (the server's count, or the loaded
	 * replies when more).
	 */
	props[PROP_REPLY_COUNT] = g_param_spec_uint("reply-count", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeThread:latest-sender:
	 *
	 * Who wrote the newest reply, or %NULL.
	 */
	props[PROP_LATEST_SENDER] = g_param_spec_string("latest-sender", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:latest-preview:
	 *
	 * The newest reply as one plain-text line ("Bob: …"), or %NULL.
	 */
	props[PROP_LATEST_PREVIEW] = g_param_spec_string("latest-preview", NULL, NULL, NULL, ro);
	/**
	 * LatticeThread:latest-timestamp:
	 *
	 * When the newest reply was sent (ms since the epoch), or 0.
	 */
	props[PROP_LATEST_TIMESTAMP] = g_param_spec_int64("latest-timestamp", NULL, NULL, 0, G_MAXINT64, 0, ro);
	/**
	 * LatticeThread:participated:
	 *
	 * Whether the user started the thread or replied in it.
	 */
	props[PROP_PARTICIPATED] = g_param_spec_boolean("participated", NULL, NULL, FALSE, ro);
	/**
	 * LatticeThread:unread-count:
	 *
	 * Unread replies that notify (computed locally from the push rules in
	 * encrypted rooms, the server's count otherwise).
	 */
	props[PROP_UNREAD_COUNT] = g_param_spec_uint("unread-count", NULL, NULL, 0, G_MAXUINT, 0, ro);
	/**
	 * LatticeThread:highlight-count:
	 *
	 * Unread replies that highlight (mentions, keywords).
	 */
	props[PROP_HIGHLIGHT_COUNT] = g_param_spec_uint("highlight-count", NULL, NULL, 0, G_MAXUINT, 0, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeThread::changed:
	 * @self: the thread
	 *
	 * Something a row draws changed (emitted once per update, after the
	 * property notifications).
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                       NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_thread_init(
	LatticeThread *self
){
	(void)self;
}

/**
 * lattice_thread_new:
 * @room_id: the room
 * @root_id: the event id of the thread root
 *
 * An empty thread record; its source fills it with the setters.
 *
 * Returns: (transfer full): a new #LatticeThread
 */
LatticeThread *
lattice_thread_new(
	const gchar *room_id,
	const gchar *root_id
){
	LatticeThread *self;

	g_return_val_if_fail(room_id != NULL, NULL);
	g_return_val_if_fail(root_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_THREAD, NULL);
	self->room_id = g_strdup(room_id);
	self->root_id = g_strdup(root_id);
	return self;
}

/**
 * lattice_thread_get_room_id:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_thread_get_room_id(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->room_id;
}

/**
 * lattice_thread_get_root_id:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none): the event id of the root message
 */
const gchar *
lattice_thread_get_root_id(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->root_id;
}

/**
 * lattice_thread_get_root_sender:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none) (nullable): who wrote the root, plain text
 */
const gchar *
lattice_thread_get_root_sender(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->root_sender;
}

/**
 * lattice_thread_get_root_preview:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none) (nullable): the root as one plain-text line
 */
const gchar *
lattice_thread_get_root_preview(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->root_preview;
}

/**
 * lattice_thread_get_reply_count:
 * @self: a #LatticeThread
 *
 * Returns: the number of replies
 */
guint
lattice_thread_get_reply_count(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), 0);
	return self->reply_count;
}

/**
 * lattice_thread_get_latest_sender:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none) (nullable): who wrote the newest reply
 */
const gchar *
lattice_thread_get_latest_sender(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->latest_sender;
}

/**
 * lattice_thread_get_latest_preview:
 * @self: a #LatticeThread
 *
 * Returns: (transfer none) (nullable): the newest reply as one
 *   plain-text line
 */
const gchar *
lattice_thread_get_latest_preview(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	return self->latest_preview;
}

/**
 * lattice_thread_get_latest_timestamp:
 * @self: a #LatticeThread
 *
 * Returns: when the newest reply was sent (ms), or 0
 */
gint64
lattice_thread_get_latest_timestamp(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), 0);
	return self->latest_ts;
}

/**
 * lattice_thread_get_activity:
 * @self: a #LatticeThread
 *
 * The thread's last activity, which orders thread lists: the newest
 * reply, or the root when there is none yet.
 *
 * Returns: a timestamp in ms, or 0 when unknown
 */
gint64
lattice_thread_get_activity(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), 0);
	return MAX(self->latest_ts, self->root_ts);
}

/**
 * lattice_thread_get_participated:
 * @self: a #LatticeThread
 *
 * Returns: whether the user started or replied in the thread
 */
gboolean
lattice_thread_get_participated(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), FALSE);
	return self->participated;
}

/**
 * lattice_thread_get_unread_count:
 * @self: a #LatticeThread
 *
 * Returns: unread replies that notify
 */
guint
lattice_thread_get_unread_count(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), 0);
	return self->unread;
}

/**
 * lattice_thread_get_highlight_count:
 * @self: a #LatticeThread
 *
 * Returns: unread replies that highlight
 */
guint
lattice_thread_get_highlight_count(
	LatticeThread *self
){
	g_return_val_if_fail(LATTICE_IS_THREAD(self), 0);
	return self->highlight;
}

/**
 * lattice_thread_describe:
 * @self: a #LatticeThread
 *
 * The summary line both frontends draw under a root message:
 * "3 replies · Bob: sounds good", "1 reply", or "No replies yet".
 * Plain text (escape it before using it as markup).
 *
 * Returns: (transfer full): the summary
 */
gchar *
lattice_thread_describe(
	LatticeThread *self
){
	g_autofree gchar *count = NULL;

	g_return_val_if_fail(LATTICE_IS_THREAD(self), NULL);
	if (self->reply_count == 0)
		return g_strdup("No replies yet");
	count = g_strdup_printf(self->reply_count == 1 ? "%u reply" : "%u replies", self->reply_count);
	if (self->latest_preview == NULL || *self->latest_preview == '\0')
		return g_steal_pointer(&count);
	return g_strdup_printf("%s · %s", count, self->latest_preview);
}

/**
 * lattice_thread_set_root:
 * @self: a #LatticeThread
 * @sender_name: (nullable): who wrote the root
 * @preview: (nullable): the root as one line
 * @timestamp_ms: when it was sent
 *
 * For sources (the bridge, the demo) and tests.  Emits
 * #LatticeThread::changed when anything changed.
 *
 * Returns: whether anything changed
 */
gboolean
lattice_thread_set_root(
	LatticeThread *self,
	const gchar   *sender_name,
	const gchar   *preview,
	gint64         timestamp_ms
){
	gboolean changed;

	g_return_val_if_fail(LATTICE_IS_THREAD(self), FALSE);
	changed = set_text(self, &self->root_sender, sender_name, THREAD_NAME_MAX, PROP_ROOT_SENDER);
	changed |= set_text(self, &self->root_preview, preview, THREAD_PREVIEW_MAX, PROP_ROOT_PREVIEW);
	if (self->root_ts != MAX(timestamp_ms, 0))
	{
		self->root_ts = MAX(timestamp_ms, 0);
		changed = TRUE;
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return changed;
}

/**
 * lattice_thread_set_summary:
 * @self: a #LatticeThread
 * @reply_count: how many replies
 * @participated: whether the user took part
 *
 * For sources and tests.
 *
 * Returns: whether anything changed
 */
gboolean
lattice_thread_set_summary(
	LatticeThread *self,
	guint          reply_count,
	gboolean       participated
){
	gboolean changed;

	g_return_val_if_fail(LATTICE_IS_THREAD(self), FALSE);
	changed = FALSE;
	if (self->reply_count != reply_count)
	{
		self->reply_count = reply_count;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_REPLY_COUNT]);
		changed = TRUE;
	}
	if (self->participated != !!participated)
	{
		self->participated = !!participated;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PARTICIPATED]);
		changed = TRUE;
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return changed;
}

/**
 * lattice_thread_set_latest:
 * @self: a #LatticeThread
 * @sender_name: (nullable): who wrote the newest reply
 * @preview: (nullable): the newest reply as one line
 * @timestamp_ms: when it was sent
 *
 * For sources and tests.
 *
 * Returns: whether anything changed
 */
gboolean
lattice_thread_set_latest(
	LatticeThread *self,
	const gchar   *sender_name,
	const gchar   *preview,
	gint64         timestamp_ms
){
	gboolean changed;

	g_return_val_if_fail(LATTICE_IS_THREAD(self), FALSE);
	changed = set_text(self, &self->latest_sender, sender_name, THREAD_NAME_MAX, PROP_LATEST_SENDER);
	changed |= set_text(self, &self->latest_preview, preview, THREAD_PREVIEW_MAX, PROP_LATEST_PREVIEW);
	if (self->latest_ts != MAX(timestamp_ms, 0))
	{
		self->latest_ts = MAX(timestamp_ms, 0);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LATEST_TIMESTAMP]);
		changed = TRUE;
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return changed;
}

/**
 * lattice_thread_set_unread:
 * @self: a #LatticeThread
 * @unread_count: unread replies that notify
 * @highlight_count: unread replies that highlight
 *
 * For sources and tests.
 *
 * Returns: whether anything changed
 */
gboolean
lattice_thread_set_unread(
	LatticeThread *self,
	guint          unread_count,
	guint          highlight_count
){
	gboolean changed;

	g_return_val_if_fail(LATTICE_IS_THREAD(self), FALSE);
	changed = FALSE;
	if (self->unread != unread_count)
	{
		self->unread = unread_count;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNREAD_COUNT]);
		changed = TRUE;
	}
	if (self->highlight != highlight_count)
	{
		self->highlight = highlight_count;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HIGHLIGHT_COUNT]);
		changed = TRUE;
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return changed;
}

/**
 * lattice_thread_compare_activity:
 * @a: (type LatticeThread): a thread
 * @b: (type LatticeThread): another thread
 * @user_data: unused
 *
 * A #GCompareDataFunc for thread lists: newest activity first, then by
 * root id so the order is stable.
 *
 * Returns: negative when @a sorts first
 */
gint
lattice_thread_compare_activity(
	gconstpointer a,
	gconstpointer b,
	gpointer      user_data
){
	gint64 ta;
	gint64 tb;

	(void)user_data;
	ta = lattice_thread_get_activity(LATTICE_THREAD((gpointer)a));
	tb = lattice_thread_get_activity(LATTICE_THREAD((gpointer)b));
	if (ta != tb)
		return (ta > tb) ? -1 : 1;
	return g_strcmp0(LATTICE_THREAD((gpointer)a)->root_id, LATTICE_THREAD((gpointer)b)->root_id);
}
