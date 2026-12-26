/* lattice-query-sources.c - the LQL sources and functions search offers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Sources (each also a command of its own: `messages | ...`):
 *
 *   messages     every indexed message, newest first
 *   attachments  the messages that carry a file, image, audio, video or
 *                sticker
 *   rooms        the room lists
 *   members      the member lists
 *
 * Functions: me(), here(), room_id(name), user(name), kind(mimetype),
 * permalink(room_id, event_id), urls(text).
 *
 * Pushdown: the filter conjuncts right after `messages`/`attachments`
 * that the event index can answer become a MatrixEventQuery, so a query
 * reads only what it needs instead of every message:
 *
 *   EXACT  room_id, sender, type, msgtype, mimetype, room (by name) and
 *          kind with == or `in [...]`; ts with < <= > >= and between();
 *          starts_with(mimetype, "..."); has_media
 *   HINT   contains(body|text|filename, "...") (the index matches the
 *          folded text, a superset; LQL checks the exact rule after)
 *
 * A list field restricted twice (two `sender ==`) is pushed only once:
 * the index ORs one list, the query ANDs two conjuncts.  The limit is
 * honoured only when every conjunct was pushed EXACT.
 *
 * Security: these are the only sources a query can reach; the
 * environment registers no file, program or network provider.
 */

#include "lattice.h"
#include "query/lattice-query-private.h"

#include <string.h>

/* A room id no room has: a `room == "name"` that names no room. */
#define NO_ROOM "!lattice-query-no-room:invalid"

/* ── The run ─────────────────────────────────────────────────────────── */

LatticeQueryRun *
lattice_query_run_new_internal(
	LatticeQueryContext *context,
	guint                max_rows
){
	LatticeQueryRun *run;

	run = g_atomic_rc_box_new0(LatticeQueryRun);
	run->context = context;
	run->max_rows = MAX(max_rows, 1);
	return run;
}

static void
run_clear(
	gpointer data
){
	LatticeQueryRun *run = data;

	lattice_query_context_free_internal(run->context);
	g_free(run->here);
}

LatticeQueryRun *
lattice_query_run_ref_internal(
	LatticeQueryRun *run
){
	return g_atomic_rc_box_acquire(run);
}

void
lattice_query_run_unref_internal(
	LatticeQueryRun *run
){
	g_atomic_rc_box_release_full(run, run_clear);
}

/* The data of the run; NULL when it reads none. */
LatticeQueryContext *
lattice_query_run_get_context_internal(
	LatticeQueryRun *run
){
	return run->context;
}

/* ── Values ──────────────────────────────────────────────────────────── */

static LqlValue *
str_value(
	const gchar *text
){
	return text != NULL ? lql_value_new_string(text) : lql_value_new_null();
}

/* "image", "video", "audio", "file", "sticker" or NULL. */
static const gchar *
message_kind(
	const gchar *event_type,
	const gchar *msgtype,
	const gchar *mimetype
){
	if (g_strcmp0(event_type, "m.sticker") == 0)
		return "sticker";
	if (g_strcmp0(msgtype, "m.image") == 0)
		return "image";
	if (g_strcmp0(msgtype, "m.video") == 0)
		return "video";
	if (g_strcmp0(msgtype, "m.audio") == 0)
		return "audio";
	if (g_strcmp0(msgtype, "m.file") == 0)
		return "file";
	if (mimetype == NULL)
		return NULL;
	if (g_str_has_prefix(mimetype, "image/"))
		return "image";
	if (g_str_has_prefix(mimetype, "video/"))
		return "video";
	if (g_str_has_prefix(mimetype, "audio/"))
		return "audio";
	return "file";
}

/* ── Columns ─────────────────────────────────────────────────────────── */

typedef struct
{
	const gchar  *name;
	LqlValueType  type;
	const gchar  *doc;
} ColumnDoc;

static const ColumnDoc message_columns[] = {
	{ "ts", LQL_VALUE_TYPE_TIMESTAMP, "when it was sent" },
	{ "room", LQL_VALUE_TYPE_STRING, "the room's name" },
	{ "sender_name", LQL_VALUE_TYPE_STRING, "the sender's display name in the room" },
	{ "body", LQL_VALUE_TYPE_STRING, "the text, after the latest edit" },
	{ "kind", LQL_VALUE_TYPE_STRING, "image, video, audio, file or sticker; NULL for text" },
	{ "mimetype", LQL_VALUE_TYPE_STRING, "the attachment's MIME type" },
	{ "filename", LQL_VALUE_TYPE_STRING, "the attachment's file name" },
	{ "size", LQL_VALUE_TYPE_INT, "the attachment's size in bytes" },
	{ "sender", LQL_VALUE_TYPE_STRING, "the sender's user id" },
	{ "room_id", LQL_VALUE_TYPE_STRING, "the room's id" },
	{ "event_id", LQL_VALUE_TYPE_STRING, "the message's id" },
	{ "type", LQL_VALUE_TYPE_STRING, "the event type: m.room.message or m.sticker" },
	{ "msgtype", LQL_VALUE_TYPE_STRING, "m.text, m.notice, m.emote, m.image, m.file, m.audio, m.video" },
	{ "text", LQL_VALUE_TYPE_STRING, "the body and the file name together, for searching both" },
	{ "has_media", LQL_VALUE_TYPE_BOOLEAN, "whether it carries an attachment" },
	{ "url", LQL_VALUE_TYPE_STRING, "the attachment's mxc:// address" },
	{ "encrypted", LQL_VALUE_TYPE_BOOLEAN, "whether it was sent end-to-end encrypted" },
	{ "edited", LQL_VALUE_TYPE_BOOLEAN, "whether it was edited" },
	{ "mine", LQL_VALUE_TYPE_BOOLEAN, "whether you sent it" },
	{ "thread", LQL_VALUE_TYPE_STRING, "the thread root's id, when in a thread" },
	{ "reply_to", LQL_VALUE_TYPE_STRING, "the id of the message it replies to" },
	{ "account", LQL_VALUE_TYPE_STRING, "the account (your user id) that has it" },
};

static const ColumnDoc room_columns[] = {
	{ "name", LQL_VALUE_TYPE_STRING, "the room's name" },
	{ "room_id", LQL_VALUE_TYPE_STRING, "the room's id" },
	{ "dm", LQL_VALUE_TYPE_BOOLEAN, "a direct chat" },
	{ "encrypted", LQL_VALUE_TYPE_BOOLEAN, "end-to-end encrypted" },
	{ "favourite", LQL_VALUE_TYPE_BOOLEAN, "tagged favourite" },
	{ "low_priority", LQL_VALUE_TYPE_BOOLEAN, "tagged low priority" },
	{ "invite", LQL_VALUE_TYPE_BOOLEAN, "an invitation not yet accepted" },
	{ "space", LQL_VALUE_TYPE_BOOLEAN, "a space, not a chat" },
	{ "unread", LQL_VALUE_TYPE_INT, "unread messages" },
	{ "highlights", LQL_VALUE_TYPE_INT, "unread mentions" },
	{ "last_activity", LQL_VALUE_TYPE_TIMESTAMP, "the newest message's time" },
	{ "members", LQL_VALUE_TYPE_INT, "members known to this device" },
	{ "spaces", LQL_VALUE_TYPE_ARRAY, "the ids of the spaces it is in" },
	{ "account", LQL_VALUE_TYPE_STRING, "the account that has it" },
};

static const ColumnDoc member_columns[] = {
	{ "room", LQL_VALUE_TYPE_STRING, "the room's name" },
	{ "user", LQL_VALUE_TYPE_STRING, "the member's user id" },
	{ "name", LQL_VALUE_TYPE_STRING, "the member's display name" },
	{ "power", LQL_VALUE_TYPE_INT, "the member's power level" },
	{ "membership", LQL_VALUE_TYPE_STRING, "join, invite, leave, ban or knock" },
	{ "room_id", LQL_VALUE_TYPE_STRING, "the room's id" },
	{ "account", LQL_VALUE_TYPE_STRING, "the account that has the room" },
};

static GPtrArray *
column_list(
	const ColumnDoc *columns,
	guint            n
){
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new_with_free_func((GDestroyNotify)lql_column_unref);
	for (i = 0; i < n; i++)
		g_ptr_array_add(out, lql_column_new(columns[i].name, columns[i].type, columns[i].doc));
	return out;
}

static LqlTable *
new_table(
	const ColumnDoc *columns,
	guint            n
){
	LqlTable *table;
	guint i;

	table = lql_table_new();
	for (i = 0; i < n; i++)
		lql_table_add_column(table, columns[i].name, columns[i].type);
	return table;
}

/* ── Pushdown ────────────────────────────────────────────────────────── */

/* Whether @node reads a field anywhere (then it is not a constant). */
static gboolean
reads_field(
	LqlNode *node
){
	guint i;

	if (node == NULL)
		return FALSE;
	switch (lql_node_get_kind(node))
	{
	case LQL_NODE_FIELD:
	case LQL_NODE_PIPELINE:
		return TRUE;
	default:
		break;
	}
	for (i = 0; i < lql_node_get_n_children(node); i++)
		if (reads_field(lql_node_get_child(node, i)))
			return TRUE;
	return FALSE;
}

/* The value of a constant operand, or NULL. */
static LqlValue *
constant(
	LqlFetchRequest *request,
	LqlNode         *node
){
	if (node == NULL || reads_field(node))
		return NULL;
	return lql_fetch_request_evaluate(request, node, NULL);
}

/* The field a bare field node names, or NULL. */
static const gchar *
field_name(
	LqlNode *node
){
	const gchar * const *path;

	if (node == NULL || lql_node_get_kind(node) != LQL_NODE_FIELD)
		return NULL;
	/* a bare field has a path of one segment (itself); a.b does not name
	 * a column (until 0.43.0 every field was refused here, so no
	 * condition ever reached the index: every query read max_rows) */
	path = lql_node_get_path(node);
	if (path != NULL && (path[0] == NULL || path[1] != NULL))
		return NULL;
	return lql_node_get_name(node);
}

/* What a conjunct asks of the index. */
typedef enum
{
	TARGET_NONE = 0,
	TARGET_ROOM_ID,
	TARGET_ROOM,
	TARGET_SENDER,
	TARGET_TYPE,
	TARGET_MSGTYPE,
	TARGET_MIMETYPE,
	TARGET_KIND,
	TARGET_TS,
	TARGET_MIME_PREFIX,
	TARGET_MEDIA,
	TARGET_TEXT
} Target;

/* The list target of a field name (the fields == and in push to). */
static Target
list_target(
	const gchar *field
){
	if (field == NULL)
		return TARGET_NONE;
	if (strcmp(field, "room_id") == 0)
		return TARGET_ROOM_ID;
	if (strcmp(field, "room") == 0)
		return TARGET_ROOM;
	if (strcmp(field, "sender") == 0)
		return TARGET_SENDER;
	if (strcmp(field, "type") == 0)
		return TARGET_TYPE;
	if (strcmp(field, "msgtype") == 0)
		return TARGET_MSGTYPE;
	if (strcmp(field, "mimetype") == 0)
		return TARGET_MIMETYPE;
	if (strcmp(field, "kind") == 0)
		return TARGET_KIND;
	return TARGET_NONE;
}

/* The targets that hold one value set, so a second restriction cannot
 * be pushed (the index would OR it). */
static gboolean
target_is_exclusive(
	Target target
){
	return target == TARGET_ROOM_ID || target == TARGET_ROOM || target == TARGET_SENDER || target == TARGET_TYPE ||
	       target == TARGET_MSGTYPE || target == TARGET_MIMETYPE || target == TARGET_KIND ||
	       target == TARGET_MIME_PREFIX || target == TARGET_TEXT;
}

/* Which slot a target fills (room and room_id share one; so do the
 * three ways of restricting by type). */
static gint
target_slot(
	Target target
){
	switch (target)
	{
	case TARGET_ROOM:
	case TARGET_ROOM_ID:
		return 1;
	case TARGET_KIND:
	case TARGET_TYPE:
	case TARGET_MSGTYPE:
		return 2;
	case TARGET_MIMETYPE:
	case TARGET_MIME_PREFIX:
		return 3;
	default:
		return (gint)target + 10;
	}
}

typedef struct
{
	Target       target;
	LqlPushdown  pushdown;
	LqlOperator  op;          /* for TARGET_TS */
	gboolean     flipped;     /* the field is on the right: C < ts */
	LqlNode     *operand;     /* the constant side (or array) */
	LqlNode     *operand2;    /* between()'s high end */
} Plan;

/* A string, or every string of an array, from a constant value. */
static GPtrArray *
strings_of(
	LqlValue *value
){
	GPtrArray *out;

	out = g_ptr_array_new_with_free_func(g_free);
	if (value == NULL)
		return out;
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING)
		g_ptr_array_add(out, g_strdup(lql_value_get_string(value)));
	else if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_ARRAY)
	{
		GPtrArray *items = lql_value_get_array(value);
		guint i;

		for (i = 0; items != NULL && i < items->len; i++)
		{
			LqlValue *item = g_ptr_array_index(items, i);

			if (lql_value_get_value_type(item) == LQL_VALUE_TYPE_STRING)
				g_ptr_array_add(out, g_strdup(lql_value_get_string(item)));
			else
			{
				/* a non-string member: not pushable, fall back */
				g_ptr_array_set_size(out, 0);
				g_ptr_array_add(out, NULL);
				return out;
			}
		}
	}
	return out;
}

/*
 * terms_fit:
 *
 * Whether the index can hold @items for @target so that it answers what
 * LQL would: it keeps one MIME type only, an event type and a message
 * type both have to match (so "sticker", an event type, cannot be asked
 * for beside the kinds that are message types), and it refuses an empty,
 * over-long or invalid value or one too many.  A value it refuses would
 * drop out of the query and every message match; LQL decides instead.
 * Tried on a query of its own.
 */
static gboolean
terms_fit(
	LatticeQueryContext *context,
	Target               target,
	GPtrArray           *items
){
	g_autoptr(MatrixEventQuery) trial = matrix_event_query_new();
	guint stickers = 0;
	guint i;
	guint r;

	for (i = 0; i < items->len; i++)
	{
		const gchar *value = g_ptr_array_index(items, i);

		switch (target)
		{
		case TARGET_ROOM:
		{
			GPtrArray *rooms = context != NULL ? lattice_query_context_get_rooms_internal(context) : NULL;

			/* a name can stand for many rooms: all of them have to fit */
			for (r = 0; rooms != NULL && r < rooms->len; r++)
			{
				LatticeQueryRoom *room = g_ptr_array_index(rooms, r);

				if (g_strcmp0(room->name, value) == 0 && !matrix_event_query_add_room(trial, room->room_id))
					return FALSE;
			}
			break;
		}
		case TARGET_SENDER:
			if (!matrix_event_query_add_sender(trial, value))
				return FALSE;
			break;
		case TARGET_TYPE:
			if (!matrix_event_query_add_event_type(trial, value))
				return FALSE;
			break;
		case TARGET_MSGTYPE:
			if (!matrix_event_query_add_msgtype(trial, value))
				return FALSE;
			break;
		case TARGET_MIMETYPE:
			if ((i > 0 && strcmp(value, g_ptr_array_index(items, 0)) != 0) ||
			    !matrix_event_query_set_mimetype(trial, value, FALSE))
				return FALSE;
			break;
		case TARGET_MIME_PREFIX:
			if (!matrix_event_query_set_mimetype(trial, value, TRUE))
				return FALSE;
			break;
		case TARGET_KIND:
			if (strcmp(value, "sticker") == 0)
				stickers++;
			if (stickers != 0 && stickers != i + 1)
				return FALSE;
			break;
		default:
			break;   /* a room id no room can have matches nothing (NO_ROOM) */
		}
	}
	return TRUE;
}

/*
 * plan:
 *
 * Classifies one conjunct: what it asks of the index and how exactly.
 * Pure: evaluates constants but changes nothing (the same plan is made
 * again at fetch time).
 */
static Plan
plan(
	LatticeQueryContext *context,
	LqlFetchRequest     *request,
	LqlNode             *predicate
){
	Plan p;
	LqlNodeKind kind;

	memset(&p, 0, sizeof(p));
	kind = lql_node_get_kind(predicate);

	/* has_media, on its own or == true */
	if (kind == LQL_NODE_FIELD && g_strcmp0(field_name(predicate), "has_media") == 0)
	{
		p.target = TARGET_MEDIA;
		p.pushdown = LQL_PUSHDOWN_EXACT;
		return p;
	}

	if (kind == LQL_NODE_BINARY)
	{
		LqlOperator op = lql_node_get_operator(predicate);
		LqlNode *left = lql_node_get_child(predicate, 0);
		LqlNode *right = lql_node_get_child(predicate, 1);
		const gchar *field = field_name(left);
		LqlNode *other = right;
		gboolean flipped = FALSE;
		g_autoptr(LqlValue) value = NULL;

		if (field == NULL)
		{
			field = field_name(right);
			other = left;
			flipped = TRUE;
		}
		if (field == NULL)
			return p;
		value = constant(request, other);
		if (value == NULL)
			return p;

		if (op == LQL_OP_EQ && strcmp(field, "has_media") == 0 &&
		    lql_value_get_value_type(value) == LQL_VALUE_TYPE_BOOLEAN && lql_value_get_boolean(value))
		{
			p.target = TARGET_MEDIA;
			p.pushdown = LQL_PUSHDOWN_EXACT;
			return p;
		}
		if (op == LQL_OP_EQ && list_target(field) != TARGET_NONE &&
		    lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING)
		{
			g_autoptr(GPtrArray) items = strings_of(value);

			if (!terms_fit(context, list_target(field), items))
				return p;
			p.target = list_target(field);
			p.operand = other;
			p.pushdown = LQL_PUSHDOWN_EXACT;
			return p;
		}
		if ((op == LQL_OP_LT || op == LQL_OP_LE || op == LQL_OP_GT || op == LQL_OP_GE) && strcmp(field, "ts") == 0 &&
		    lql_value_get_value_type(value) == LQL_VALUE_TYPE_TIMESTAMP)
		{
			p.target = TARGET_TS;
			p.op = op;
			p.flipped = flipped;
			p.operand = other;
			p.pushdown = LQL_PUSHDOWN_EXACT;
		}
		return p;
	}

	if (kind == LQL_NODE_IN && !lql_node_get_negated(predicate))
	{
		const gchar *field = field_name(lql_node_get_child(predicate, 0));
		g_autoptr(LqlValue) value = NULL;
		g_autoptr(GPtrArray) items = NULL;

		if (list_target(field) == TARGET_NONE)
			return p;
		value = constant(request, lql_node_get_child(predicate, 1));
		if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_ARRAY)
			return p;
		items = strings_of(value);
		if (items->len == 0 || g_ptr_array_index(items, 0) == NULL || items->len > MATRIX_EVENT_QUERY_MAX_TERMS ||
		    !terms_fit(context, list_target(field), items))
			return p;
		p.target = list_target(field);
		p.operand = lql_node_get_child(predicate, 1);
		p.pushdown = LQL_PUSHDOWN_EXACT;
		return p;
	}

	if (kind == LQL_NODE_CALL)
	{
		g_autoptr(LqlValue) value = NULL;

		if (lql_node_is_call(predicate, "between", 3) &&
		    g_strcmp0(field_name(lql_node_get_child(predicate, 0)), "ts") == 0)
		{
			g_autoptr(LqlValue) high = NULL;

			value = constant(request, lql_node_get_child(predicate, 1));
			high = constant(request, lql_node_get_child(predicate, 2));
			if (value != NULL && high != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_TIMESTAMP &&
			    lql_value_get_value_type(high) == LQL_VALUE_TYPE_TIMESTAMP)
			{
				p.target = TARGET_TS;
				p.op = LQL_OP_NONE;
				p.operand = lql_node_get_child(predicate, 1);
				p.operand2 = lql_node_get_child(predicate, 2);
				p.pushdown = LQL_PUSHDOWN_EXACT;
			}
			return p;
		}
		if (lql_node_is_call(predicate, "starts_with", 2) &&
		    g_strcmp0(field_name(lql_node_get_child(predicate, 0)), "mimetype") == 0)
		{
			value = constant(request, lql_node_get_child(predicate, 1));
			if (value != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING)
			{
				g_autoptr(GPtrArray) items = strings_of(value);

				if (!terms_fit(context, TARGET_MIME_PREFIX, items))
					return p;
				p.target = TARGET_MIME_PREFIX;
				p.operand = lql_node_get_child(predicate, 1);
				p.pushdown = LQL_PUSHDOWN_EXACT;
			}
			return p;
		}
		if ((lql_node_is_call(predicate, "contains", 2) || lql_node_is_call(predicate, "contains", 3)))
		{
			const gchar *field = field_name(lql_node_get_child(predicate, 0));

			if (g_strcmp0(field, "body") != 0 && g_strcmp0(field, "text") != 0 && g_strcmp0(field, "filename") != 0)
				return p;
			value = constant(request, lql_node_get_child(predicate, 1));
			if (value != NULL && lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING &&
			    *lql_value_get_string(value) != '\0' &&
			    strlen(lql_value_get_string(value)) <= MATRIX_EVENT_QUERY_MAX_TEXT)
			{
				p.target = TARGET_TEXT;
				p.operand = lql_node_get_child(predicate, 1);
				p.pushdown = LQL_PUSHDOWN_HINT;
			}
		}
	}
	return p;
}

/*
 * classify_in_request:
 *
 * The plan of the conjunct at @index, given the ones before it: a
 * second restriction of the same exclusive slot is not pushed.
 */
static Plan
classify_in_request(
	LatticeQueryContext *context,
	LqlFetchRequest     *request,
	LqlNode             *predicate
){
	Plan mine;
	guint n;
	guint i;

	mine = plan(context, request, predicate);
	if (mine.pushdown == LQL_PUSHDOWN_NONE || !target_is_exclusive(mine.target))
		return mine;
	n = lql_fetch_request_get_n_predicates(request);
	for (i = 0; i < n; i++)
	{
		LqlNode *earlier = lql_fetch_request_get_predicate(request, i);
		Plan other;

		if (earlier == predicate)
			break;
		other = plan(context, request, earlier);
		if (other.pushdown != LQL_PUSHDOWN_NONE && target_is_exclusive(other.target) &&
		    target_slot(other.target) == target_slot(mine.target))
		{
			memset(&mine, 0, sizeof(mine));
			return mine;
		}
	}
	return mine;
}

/* Floor division of microseconds to milliseconds. */
static gint64
floor_ms(
	gint64 usec
){
	return usec >= 0 ? usec / 1000 : -((-usec + 999) / 1000);
}

static gint64
ceil_ms(
	gint64 usec
){
	return -floor_ms(-usec);
}

static void
narrow_since(
	MatrixEventQuery *query,
	gint64            since
){
	if (since > matrix_event_query_get_since(query))
		matrix_event_query_set_since(query, since);
}

static void
narrow_until(
	MatrixEventQuery *query,
	gint64            until
){
	if (until < matrix_event_query_get_until(query))
		matrix_event_query_set_until(query, until);
}

/* Adds one list value of @target to @query (terms_fit() said it can). */
static void
add_term(
	LatticeQueryContext *context,
	MatrixEventQuery    *query,
	Target               target,
	const gchar         *value
){
	guint i;

	switch (target)
	{
	case TARGET_ROOM_ID:
		if (!matrix_event_query_add_room(query, value))
			matrix_event_query_add_room(query, NO_ROOM);
		break;
	case TARGET_ROOM:
	{
		GPtrArray *rooms = lattice_query_context_get_rooms_internal(context);
		gboolean any = FALSE;

		/* the column is the room's name exactly: every room so named */
		for (i = 0; i < rooms->len; i++)
		{
			LatticeQueryRoom *room = g_ptr_array_index(rooms, i);

			if (g_strcmp0(room->name, value) == 0)
				any = matrix_event_query_add_room(query, room->room_id) || any;
		}
		if (!any)
			matrix_event_query_add_room(query, NO_ROOM);
		break;
	}
	case TARGET_SENDER:
		matrix_event_query_add_sender(query, value);
		break;
	case TARGET_TYPE:
		matrix_event_query_add_event_type(query, value);
		break;
	case TARGET_MSGTYPE:
		matrix_event_query_add_msgtype(query, value);
		break;
	case TARGET_MIMETYPE:
		matrix_event_query_set_mimetype(query, value, FALSE);
		break;
	case TARGET_KIND:
		if (g_strcmp0(value, "sticker") == 0)
			matrix_event_query_add_event_type(query, "m.sticker");
		else if (g_strcmp0(value, "image") == 0 || g_strcmp0(value, "video") == 0 ||
		         g_strcmp0(value, "audio") == 0 || g_strcmp0(value, "file") == 0)
		{
			g_autofree gchar *msgtype = g_strconcat("m.", value, NULL);

			matrix_event_query_add_msgtype(query, msgtype);
		}
		else
			matrix_event_query_add_msgtype(query, "lattice.none");
		break;
	default:
		break;
	}
}

/*
 * apply_plan:
 *
 * Writes one classified conjunct into @query.  Returns FALSE when it
 * cannot after all (then the source must not promise anything; it does
 * not happen for plans made by plan()).
 */
static void
apply_plan(
	LqlFetchRequest     *request,
	LatticeQueryContext *context,
	MatrixEventQuery    *query,
	const Plan          *p
){
	g_autoptr(LqlValue) value = NULL;

	if (p->target == TARGET_MEDIA)
	{
		matrix_event_query_set_media_only(query, TRUE);
		return;
	}
	value = p->operand != NULL ? lql_fetch_request_evaluate(request, p->operand, NULL) : NULL;
	if (value == NULL)
		return;
	switch (p->target)
	{
	case TARGET_TS:
	{
		gint64 c = lql_value_get_timestamp(value);
		LqlOperator op = p->op;

		if (p->operand2 != NULL)
		{
			g_autoptr(LqlValue) high = lql_fetch_request_evaluate(request, p->operand2, NULL);

			narrow_since(query, ceil_ms(c));
			if (high != NULL)
				narrow_until(query, floor_ms(lql_value_get_timestamp(high)) + 1);
			return;
		}
		/* C < ts is ts > C */
		if (p->flipped)
			op = op == LQL_OP_LT ? LQL_OP_GT : op == LQL_OP_LE ? LQL_OP_GE : op == LQL_OP_GT ? LQL_OP_LT : LQL_OP_LE;
		/* the index counts milliseconds; ts is ms * 1000 */
		if (op == LQL_OP_GT)
			narrow_since(query, floor_ms(c) + 1);
		else if (op == LQL_OP_GE)
			narrow_since(query, ceil_ms(c));
		else if (op == LQL_OP_LT)
			narrow_until(query, ceil_ms(c));
		else
			narrow_until(query, floor_ms(c) + 1);
		return;
	}
	case TARGET_MIME_PREFIX:
		matrix_event_query_set_mimetype(query, lql_value_get_string(value), TRUE);
		return;
	case TARGET_TEXT:
		if (matrix_event_query_get_text(query) == NULL)
			matrix_event_query_set_text(query, lql_value_get_string(value));
		return;
	default:
	{
		g_autoptr(GPtrArray) items = strings_of(value);
		guint i;

		for (i = 0; i < items->len; i++)
			if (g_ptr_array_index(items, i) != NULL)
				add_term(context, query, p->target, g_ptr_array_index(items, i));
		return;
	}
	}
}

/* ── The messages source ─────────────────────────────────────────────── */

#define LATTICE_TYPE_MESSAGES_SOURCE (lattice_messages_source_get_type())
G_DECLARE_FINAL_TYPE(LatticeMessagesSource, lattice_messages_source, LATTICE, MESSAGES_SOURCE, GObject)

struct _LatticeMessagesSource
{
	GObject          parent_instance;
	LatticeQueryRun *run;
	gboolean         media_only;   /* the attachments source */
	gboolean         server;       /* the server_messages source: the homeserver's /search */
};

static void lattice_messages_source_iface_init(LqlSourceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeMessagesSource, lattice_messages_source, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, lattice_messages_source_iface_init))

static void
lattice_messages_source_finalize(
	GObject *object
){
	LatticeMessagesSource *self = LATTICE_MESSAGES_SOURCE(object);

	lattice_query_run_unref_internal(self->run);
	G_OBJECT_CLASS(lattice_messages_source_parent_class)->finalize(object);
}

static void
lattice_messages_source_class_init(
	LatticeMessagesSourceClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_messages_source_finalize;
}

static void
lattice_messages_source_init(
	LatticeMessagesSource *self
){
	(void)self;
}

static const gchar *
messages_get_name(
	LqlSource *source
){
	if (LATTICE_MESSAGES_SOURCE(source)->server)
		return "server_messages";
	return LATTICE_MESSAGES_SOURCE(source)->media_only ? "attachments" : "messages";
}

static GPtrArray *
messages_get_columns(
	LqlSource *source
){
	(void)source;
	return column_list(message_columns, G_N_ELEMENTS(message_columns));
}

static LqlPushdown
messages_classify(
	LqlSource       *source,
	LqlFetchRequest *request,
	LqlNode         *predicate
){
	LqlPushdown pushdown = classify_in_request(
	    lattice_query_run_get_context_internal(LATTICE_MESSAGES_SOURCE(source)->run), request, predicate).pushdown;

	/* the server's matching is its own: every condition is checked again
	 * on what it sends */
	if (LATTICE_MESSAGES_SOURCE(source)->server && pushdown == LQL_PUSHDOWN_EXACT)
		return LQL_PUSHDOWN_HINT;
	return pushdown;
}

/* The limit is the source's business only if nothing is left to filter. */
static gboolean
messages_accepts_limit(
	LqlSource       *source,
	LqlFetchRequest *request
){
	guint n;
	guint i;

	if (LATTICE_MESSAGES_SOURCE(source)->server)
		return FALSE;
	n = lql_fetch_request_get_n_predicates(request);
	for (i = 0; i < n; i++)
		if (lql_fetch_request_get_pushdown(request, i) != LQL_PUSHDOWN_EXACT)
			return FALSE;
	return TRUE;
}

/* Builds the index query the request's pushed conjuncts describe. */
static MatrixEventQuery *
build_query(
	LatticeMessagesSource *self,
	LqlFetchRequest       *request,
	LatticeQueryContext   *context,
	gboolean              *limit_from_query
){
	MatrixEventQuery *query;
	gint64 limit;
	guint n;
	guint i;

	query = matrix_event_query_new();
	if (self->media_only)
		matrix_event_query_set_media_only(query, TRUE);
	n = lql_fetch_request_get_n_predicates(request);
	for (i = 0; i < n; i++)
	{
		LqlNode *predicate = lql_fetch_request_get_predicate(request, i);
		Plan p;

		if (lql_fetch_request_get_pushdown(request, i) == LQL_PUSHDOWN_NONE)
			continue;
		p = classify_in_request(context, request, predicate);
		if (p.pushdown != LQL_PUSHDOWN_NONE)
			apply_plan(request, context, query, &p);
	}
	limit = lql_fetch_request_get_limit(request);
	*limit_from_query = limit > 0 && (guint64)limit < self->run->max_rows;
	matrix_event_query_set_limit(query, *limit_from_query ? (guint)limit : self->run->max_rows);
	return query;
}

/* One hit as an LQL row; @want_names says whether names are needed. */
static LqlRecord *
message_row(
	LatticeQueryContext *context,
	LatticeQueryHit     *hit,
	gboolean             want_room,
	gboolean             want_sender_name
){
	MatrixIndexedEvent *e = hit->event;
	LqlRecord *row;
	const gchar *room_id = matrix_indexed_event_get_room_id(e);
	const gchar *mimetype = matrix_indexed_event_get_mimetype(e);
	const gchar *body = matrix_indexed_event_get_body(e);
	const gchar *filename = matrix_indexed_event_get_filename(e);
	gint64 size = matrix_indexed_event_get_size(e);
	LatticeQueryRoom *room;
	g_autofree gchar *text = NULL;

	text = g_strconcat(body != NULL ? body : "", filename != NULL && g_strcmp0(filename, body) != 0 ? "\n" : "",
	                   filename != NULL && g_strcmp0(filename, body) != 0 ? filename : "", NULL);
	row = lql_record_new();
	lql_record_take(row, "ts", lql_value_new_timestamp(matrix_indexed_event_get_origin_server_ts(e) * 1000));
	room = want_room ? lattice_query_context_lookup_room_internal(context, room_id) : NULL;
	lql_record_take(row, "room", str_value(room != NULL ? room->name : room_id));
	lql_record_take(row, "sender_name",
	                str_value(want_sender_name ? lattice_query_context_member_name_internal(
	                                                 context, room_id, matrix_indexed_event_get_sender(e))
	                                           : matrix_indexed_event_get_sender(e)));
	lql_record_take(row, "body", str_value(body));
	lql_record_take(row, "kind", str_value(message_kind(matrix_indexed_event_get_event_type(e),
	                                                     matrix_indexed_event_get_msgtype(e), mimetype)));
	lql_record_take(row, "mimetype", str_value(mimetype));
	lql_record_take(row, "filename", str_value(filename));
	lql_record_take(row, "size", size >= 0 ? lql_value_new_int(size) : lql_value_new_null());
	lql_record_take(row, "sender", str_value(matrix_indexed_event_get_sender(e)));
	lql_record_take(row, "room_id", str_value(room_id));
	lql_record_take(row, "event_id", str_value(matrix_indexed_event_get_event_id(e)));
	lql_record_take(row, "type", str_value(matrix_indexed_event_get_event_type(e)));
	lql_record_take(row, "msgtype", str_value(matrix_indexed_event_get_msgtype(e)));
	lql_record_take(row, "text", str_value(text));
	lql_record_take(row, "has_media", lql_value_new_boolean(matrix_indexed_event_has_media(e)));
	lql_record_take(row, "url", str_value(matrix_indexed_event_get_url(e)));
	lql_record_take(row, "encrypted", lql_value_new_boolean(matrix_indexed_event_get_encrypted(e)));
	lql_record_take(row, "edited", lql_value_new_boolean(matrix_indexed_event_get_edited(e)));
	lql_record_take(row, "mine",
	                lql_value_new_boolean(lattice_query_context_is_own_internal(context, matrix_indexed_event_get_sender(e))));
	lql_record_take(row, "thread", str_value(matrix_indexed_event_get_thread_root(e)));
	lql_record_take(row, "reply_to", str_value(matrix_indexed_event_get_reply_to(e)));
	lql_record_take(row, "account", str_value(hit->account));
	return row;
}

static void
messages_fetch_async(
	LqlSource           *source,
	LqlFetchRequest     *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeMessagesSource *self = LATTICE_MESSAGES_SOURCE(source);
	g_autoptr(GTask) task = NULL;
	g_autoptr(MatrixEventQuery) query = NULL;
	g_autoptr(GPtrArray) hits = NULL;
	LatticeQueryContext *context;
	LqlTable *table;
	GError *error = NULL;
	gboolean truncated;
	gboolean limited;
	gboolean want_room;
	gboolean want_names;
	guint i;

	task = g_task_new(source, cancellable, callback, user_data);
	context = lattice_query_run_get_context_internal(self->run);
	if (context == NULL)
	{
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "Nothing to search: no account is open");
		return;
	}
	query = build_query(self, request, context, &limited);
	if (self->server)
	{
		/* the homeserver's search: its own error message, never the term */
		hits = lattice_query_context_search_server_internal(context, query, &truncated, &error);
		if (hits == NULL)
		{
			g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "%s",
			                        error != NULL ? error->message : "The server could not be searched");
			g_clear_error(&error);
			return;
		}
	}
	else
		hits = lattice_query_context_find_events_internal(context, query, &truncated, &error);
	if (hits == NULL)
	{
		/* the message is the store's, never a path */
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "The search index could not be read: %s",
		                        error != NULL ? error->message : "unknown error");
		g_clear_error(&error);
		return;
	}
	if (truncated && !limited)
		self->run->truncated = TRUE;

	/* names cost a member lookup: only when the query reads them */
	want_room = lql_fetch_request_references_column(request, "room");
	want_names = lql_fetch_request_references_column(request, "sender_name");
	table = new_table(message_columns, G_N_ELEMENTS(message_columns));
	for (i = 0; i < hits->len; i++)
	{
		if ((i & 255) == 0 && g_cancellable_is_cancelled(cancellable))
		{
			lql_table_unref(table);
			g_task_return_error_if_cancelled(task);
			return;
		}
		lql_table_take_row(table, message_row(context, g_ptr_array_index(hits, i), want_room, want_names));
	}
	g_task_return_pointer(task, table, (GDestroyNotify)lql_table_unref);
}

static LqlTable *
source_fetch_finish(
	LqlSource    *source,
	GAsyncResult *result,
	GError      **error
){
	(void)source;
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* `explain` shows what the index was asked. */
static gchar *
messages_explain(
	LqlSource       *source,
	LqlFetchRequest *request
){
	LatticeMessagesSource *self = LATTICE_MESSAGES_SOURCE(source);
	g_autoptr(MatrixEventQuery) query = NULL;
	g_autofree gchar *rooms = NULL;
	g_autofree gchar *senders = NULL;
	LatticeQueryContext *context;
	gboolean prefix;
	gboolean limited;
	const gchar *mimetype;

	context = lattice_query_run_get_context_internal(self->run);
	if (context == NULL)
		return NULL;
	query = build_query(self, request, context, &limited);
	rooms = g_strjoinv(", ", (gchar **)matrix_event_query_get_rooms(query));
	senders = g_strjoinv(", ", (gchar **)matrix_event_query_get_senders(query));
	mimetype = matrix_event_query_get_mimetype(query, &prefix);
	return g_strdup_printf("%s: rooms [%s], senders [%s], since %" G_GINT64_FORMAT
	                       " ms, until %" G_GINT64_FORMAT " ms, mimetype %s%s, media only %s, text %s, limit %u",
	                       self->server ? "homeserver search (POST /search)" : "event index", rooms, senders, matrix_event_query_get_since(query), matrix_event_query_get_until(query),
	                       mimetype != NULL ? mimetype : "any", prefix ? "*" : "",
	                       matrix_event_query_get_media_only(query) ? "yes" : "no",
	                       matrix_event_query_get_text(query) != NULL ? matrix_event_query_get_text(query) : "any",
	                       matrix_event_query_get_limit(query));
}

static void
lattice_messages_source_iface_init(
	LqlSourceInterface *iface
){
	iface->get_name = messages_get_name;
	iface->get_columns = messages_get_columns;
	iface->classify_predicate = messages_classify;
	iface->accepts_limit = messages_accepts_limit;
	iface->explain = messages_explain;
	iface->fetch_async = messages_fetch_async;
	iface->fetch_finish = source_fetch_finish;
}

/* ── The rooms and members sources ───────────────────────────────────── */

#define LATTICE_TYPE_ROOMS_SOURCE (lattice_rooms_source_get_type())
G_DECLARE_FINAL_TYPE(LatticeRoomsSource, lattice_rooms_source, LATTICE, ROOMS_SOURCE, GObject)

struct _LatticeRoomsSource
{
	GObject          parent_instance;
	LatticeQueryRun *run;
	gboolean         members;   /* the members source */
};

static void lattice_rooms_source_iface_init(LqlSourceInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeRoomsSource, lattice_rooms_source, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LQL_TYPE_SOURCE, lattice_rooms_source_iface_init))

static void
lattice_rooms_source_finalize(
	GObject *object
){
	LatticeRoomsSource *self = LATTICE_ROOMS_SOURCE(object);

	lattice_query_run_unref_internal(self->run);
	G_OBJECT_CLASS(lattice_rooms_source_parent_class)->finalize(object);
}

static void
lattice_rooms_source_class_init(
	LatticeRoomsSourceClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_rooms_source_finalize;
}

static void
lattice_rooms_source_init(
	LatticeRoomsSource *self
){
	(void)self;
}

static const gchar *
rooms_get_name(
	LqlSource *source
){
	return LATTICE_ROOMS_SOURCE(source)->members ? "members" : "rooms";
}

static GPtrArray *
rooms_get_columns(
	LqlSource *source
){
	if (LATTICE_ROOMS_SOURCE(source)->members)
		return column_list(member_columns, G_N_ELEMENTS(member_columns));
	return column_list(room_columns, G_N_ELEMENTS(room_columns));
}

/*
 * The members source reads one member list per room: `room_id ==` and
 * `room ==` (with `in`) pick the rooms instead of reading them all.
 */
static LqlPushdown
rooms_classify(
	LqlSource       *source,
	LqlFetchRequest *request,
	LqlNode         *predicate
){
	Plan p;

	if (!LATTICE_ROOMS_SOURCE(source)->members)
		return LQL_PUSHDOWN_NONE;
	p = classify_in_request(lattice_query_run_get_context_internal(LATTICE_ROOMS_SOURCE(source)->run), request,
	                        predicate);
	return (p.target == TARGET_ROOM || p.target == TARGET_ROOM_ID) ? p.pushdown : LQL_PUSHDOWN_NONE;
}

static const gchar *
membership_name(
	LatticeMembership membership
){
	switch (membership)
	{
	case LATTICE_MEMBERSHIP_JOIN:   return "join";
	case LATTICE_MEMBERSHIP_INVITE: return "invite";
	case LATTICE_MEMBERSHIP_LEAVE:  return "leave";
	case LATTICE_MEMBERSHIP_BAN:    return "ban";
	case LATTICE_MEMBERSHIP_KNOCK:  return "knock";
	case LATTICE_MEMBERSHIP_NONE:
	default:                        return NULL;
	}
}

/* The rooms the members source reads: the pushed ones, else all. */
static GHashTable *
member_rooms(
	LqlFetchRequest     *request,
	LatticeQueryContext *context
){
	g_autoptr(MatrixEventQuery) query = NULL;
	const gchar * const *ids;
	GHashTable *wanted;
	guint n;
	guint i;

	query = matrix_event_query_new();
	n = lql_fetch_request_get_n_predicates(request);
	for (i = 0; i < n; i++)
	{
		Plan p;

		if (lql_fetch_request_get_pushdown(request, i) == LQL_PUSHDOWN_NONE)
			continue;
		p = classify_in_request(context, request, lql_fetch_request_get_predicate(request, i));
		if (p.target == TARGET_ROOM || p.target == TARGET_ROOM_ID)
			apply_plan(request, context, query, &p);
	}
	ids = matrix_event_query_get_rooms(query);
	if (ids[0] == NULL)
		return NULL;
	wanted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; ids[i] != NULL; i++)
		g_hash_table_add(wanted, g_strdup(ids[i]));
	return wanted;
}

static void
rooms_fetch_async(
	LqlSource           *source,
	LqlFetchRequest     *request,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeRoomsSource *self = LATTICE_ROOMS_SOURCE(source);
	g_autoptr(GTask) task = NULL;
	g_autoptr(GHashTable) wanted = NULL;
	LatticeQueryContext *context;
	GPtrArray *rooms;
	LqlTable *table;
	gboolean want_count;
	guint rows;
	guint i;

	task = g_task_new(source, cancellable, callback, user_data);
	context = lattice_query_run_get_context_internal(self->run);
	if (context == NULL)
	{
		g_task_return_new_error(task, LQL_ERROR, LQL_ERROR_SOURCE, "Nothing to search: no account is open");
		return;
	}
	rooms = lattice_query_context_get_rooms_internal(context);
	rows = 0;
	if (!self->members)
	{
		want_count = lql_fetch_request_references_column(request, "members");
		table = new_table(room_columns, G_N_ELEMENTS(room_columns));
		for (i = 0; i < rooms->len; i++)
		{
			LatticeQueryRoom *room = g_ptr_array_index(rooms, i);
			LqlRecord *row = lql_record_new();
			g_autoptr(GPtrArray) spaces = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
			GPtrArray *members;
			guint s;

			for (s = 0; room->spaces != NULL && room->spaces[s] != NULL; s++)
				g_ptr_array_add(spaces, lql_value_new_string(room->spaces[s]));
			members = want_count ? lattice_query_context_get_members_internal(context, room->room_id) : NULL;
			lql_record_take(row, "name", str_value(room->name));
			lql_record_take(row, "room_id", str_value(room->room_id));
			lql_record_take(row, "dm", lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_DM) != 0));
			lql_record_take(row, "encrypted", lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0));
			lql_record_take(row, "favourite", lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_FAVOURITE) != 0));
			lql_record_take(row, "low_priority",
			                lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_LOW_PRIORITY) != 0));
			lql_record_take(row, "invite", lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_INVITE) != 0));
			lql_record_take(row, "space", lql_value_new_boolean((room->flags & LATTICE_ROOM_FLAGS_SPACE) != 0));
			lql_record_take(row, "unread", lql_value_new_int(room->unread));
			lql_record_take(row, "highlights", lql_value_new_int(room->highlights));
			lql_record_take(row, "last_activity", room->last_activity > 0
			                ? lql_value_new_timestamp(room->last_activity * 1000) : lql_value_new_null());
			lql_record_take(row, "members", members != NULL ? lql_value_new_int(members->len)
			                                                : lql_value_new_null());
			lql_record_take(row, "spaces", lql_value_new_array(spaces));
			lql_record_take(row, "account", str_value(room->account));
			lql_table_take_row(table, row);
		}
		g_task_return_pointer(task, table, (GDestroyNotify)lql_table_unref);
		return;
	}

	wanted = member_rooms(request, context);
	table = new_table(member_columns, G_N_ELEMENTS(member_columns));
	for (i = 0; i < rooms->len && rows < self->run->max_rows; i++)
	{
		LatticeQueryRoom *room = g_ptr_array_index(rooms, i);
		GPtrArray *members;
		guint m;

		if (wanted != NULL && !g_hash_table_contains(wanted, room->room_id))
			continue;
		if (g_cancellable_is_cancelled(cancellable))
		{
			lql_table_unref(table);
			g_task_return_error_if_cancelled(task);
			return;
		}
		members = lattice_query_context_get_members_internal(context, room->room_id);
		for (m = 0; members != NULL && m < members->len && rows < self->run->max_rows; m++)
		{
			LatticeQueryMember *member = g_ptr_array_index(members, m);
			LqlRecord *row = lql_record_new();

			lql_record_take(row, "room", str_value(room->name));
			lql_record_take(row, "user", str_value(member->user_id));
			lql_record_take(row, "name", str_value(member->name));
			lql_record_take(row, "power", lql_value_new_int(member->power));
			lql_record_take(row, "membership", str_value(membership_name(member->membership)));
			lql_record_take(row, "room_id", str_value(room->room_id));
			lql_record_take(row, "account", str_value(room->account));
			lql_table_take_row(table, row);
			rows++;
		}
	}
	if (rows >= self->run->max_rows)
		self->run->truncated = TRUE;
	g_task_return_pointer(task, table, (GDestroyNotify)lql_table_unref);
}

static void
lattice_rooms_source_iface_init(
	LqlSourceInterface *iface
){
	iface->get_name = rooms_get_name;
	iface->get_columns = rooms_get_columns;
	iface->classify_predicate = rooms_classify;
	iface->fetch_async = rooms_fetch_async;
	iface->fetch_finish = source_fetch_finish;
}

/* ── Functions ───────────────────────────────────────────────────────── */

static LqlValue *
fn_me(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	LatticeQueryContext *context = lattice_query_run_get_context_internal(user_data);

	(void)call;
	(void)error;
	return str_value(context != NULL ? lattice_query_context_get_own_user_id_internal(context) : NULL);
}

/* here(): the room a widget runs its query for (a room sidebar), else NULL */
static LqlValue *
fn_here(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	LatticeQueryRun *run = user_data;

	(void)call;
	(void)error;
	return str_value(run != NULL ? run->here : NULL);
}

static LqlValue *
fn_room_id(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	LatticeQueryContext *context = lattice_query_run_get_context_internal(user_data);
	LqlValue *name = lql_function_call_get_arg(call, 0);

	(void)error;
	if (context == NULL)
		return lql_value_new_null();
	return lql_value_new_string_take(lattice_query_resolve_room_internal(context, lql_value_get_string(name)));
}

static LqlValue *
fn_user(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	LatticeQueryContext *context = lattice_query_run_get_context_internal(user_data);
	LqlValue *name = lql_function_call_get_arg(call, 0);

	(void)error;
	if (context == NULL)
		return lql_value_new_null();
	return lql_value_new_string_take(lattice_query_resolve_user_internal(context, lql_value_get_string(name)));
}

static LqlValue *
fn_kind(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	(void)user_data;
	(void)error;
	return str_value(message_kind(NULL, NULL, lql_value_get_string(lql_function_call_get_arg(call, 0))));
}

static LqlValue *
fn_permalink(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	g_autofree gchar *room = NULL;
	g_autofree gchar *event = NULL;

	(void)user_data;
	(void)error;
	room = g_uri_escape_string(lql_value_get_string(lql_function_call_get_arg(call, 0)), NULL, FALSE);
	event = g_uri_escape_string(lql_value_get_string(lql_function_call_get_arg(call, 1)), NULL, FALSE);
	return lql_value_new_string_take(g_strconcat("https://matrix.to/#/", room, "/", event, NULL));
}

/* Every http(s) link in a text, without trailing punctuation. */
static LqlValue *
fn_urls(
	LqlFunctionCall *call,
	gpointer         user_data,
	GError         **error
){
	static GRegex *pattern = NULL;
	g_autoptr(GMatchInfo) match = NULL;
	g_autoptr(GPtrArray) items = NULL;
	const gchar *text;

	(void)user_data;
	(void)error;
	if (g_once_init_enter(&pattern))
		g_once_init_leave(&pattern, g_regex_new("https?://[^\\s<>\"]+", G_REGEX_OPTIMIZE, 0, NULL));
	items = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	text = lql_value_get_string(lql_function_call_get_arg(call, 0));
	if (text != NULL && pattern != NULL)
	{
		g_regex_match(pattern, text, 0, &match);
		while (g_match_info_matches(match) && items->len < 1024)
		{
			g_autofree gchar *url = g_match_info_fetch(match, 0);
			gsize len = strlen(url);

			while (len > 0 && strchr(".,;:!?)]}'*_", url[len - 1]) != NULL)
				url[--len] = '\0';
			if (len > 0)
				g_ptr_array_add(items, lql_value_new_string(url));
			g_match_info_next(match, NULL);
		}
	}
	return lql_value_new_array(items);
}

static void
add_function(
	LqlEnvironment  *environment,
	const gchar     *name,
	LqlValueType     returns,
	LqlScalarFunc    func,
	LatticeQueryRun *run,
	guint            n_args,
	const gchar     *signature,
	const gchar     *doc
){
	static const LqlValueType strings[] = { LQL_VALUE_TYPE_STRING, LQL_VALUE_TYPE_STRING };
	g_autoptr(LqlFunction) function = NULL;

	function = lql_function_new_scalar(name, returns, func, lattice_query_run_ref_internal(run),
	                                   (GDestroyNotify)lattice_query_run_unref_internal);
	lql_function_set_arguments(function, n_args, n_args, n_args > 0 ? strings : NULL, n_args);
	lql_function_set_doc(function, signature, doc);
	lql_function_set_category(function, "lattice");
	lql_environment_register_function(environment, function, NULL);
}

/*
 * lattice_query_register_internal:
 *
 * Adds lattice's sources and functions to @environment, all reading
 * through @run.
 */
void
lattice_query_register_internal(
	LqlEnvironment  *environment,
	LatticeQueryRun *run
){
	g_autoptr(LatticeMessagesSource) messages = NULL;
	g_autoptr(LatticeMessagesSource) attachments = NULL;
	g_autoptr(LatticeMessagesSource) server = NULL;
	g_autoptr(LatticeRoomsSource) rooms = NULL;
	g_autoptr(LatticeRoomsSource) members = NULL;

	messages = g_object_new(LATTICE_TYPE_MESSAGES_SOURCE, NULL);
	messages->run = lattice_query_run_ref_internal(run);
	attachments = g_object_new(LATTICE_TYPE_MESSAGES_SOURCE, NULL);
	attachments->run = lattice_query_run_ref_internal(run);
	attachments->media_only = TRUE;
	server = g_object_new(LATTICE_TYPE_MESSAGES_SOURCE, NULL);
	server->run = lattice_query_run_ref_internal(run);
	server->server = TRUE;
	rooms = g_object_new(LATTICE_TYPE_ROOMS_SOURCE, NULL);
	rooms->run = lattice_query_run_ref_internal(run);
	members = g_object_new(LATTICE_TYPE_ROOMS_SOURCE, NULL);
	members->run = lattice_query_run_ref_internal(run);
	members->members = TRUE;

	lql_environment_register_source(environment, LQL_SOURCE(messages), NULL);
	lql_environment_register_source_command(environment, "messages", LQL_SOURCE(messages), NULL);
	lql_environment_register_source(environment, LQL_SOURCE(attachments), NULL);
	lql_environment_register_source_command(environment, "attachments", LQL_SOURCE(attachments), NULL);
	lql_environment_register_source(environment, LQL_SOURCE(server), NULL);
	lql_environment_register_source_command(environment, "server_messages", LQL_SOURCE(server), NULL);
	lql_environment_register_source(environment, LQL_SOURCE(rooms), NULL);
	lql_environment_register_source_command(environment, "rooms", LQL_SOURCE(rooms), NULL);
	lql_environment_register_source(environment, LQL_SOURCE(members), NULL);
	lql_environment_register_source_command(environment, "members", LQL_SOURCE(members), NULL);

	add_function(environment, "me", LQL_VALUE_TYPE_STRING, fn_me, run, 0, "me() -> String",
	             "Your user id (the active account's).");
	add_function(environment, "here", LQL_VALUE_TYPE_STRING, fn_here, run, 0, "here() -> String",
	             "The room a room sidebar widget is showing (its id); NULL anywhere else.");
	add_function(environment, "room_id", LQL_VALUE_TYPE_STRING, fn_room_id, run, 1, "room_id(name: String) -> String",
	             "The id of the room with this name (exact, ignoring case, else the first containing it); NULL if none.");
	add_function(environment, "user", LQL_VALUE_TYPE_STRING, fn_user, run, 1, "user(name: String) -> String",
	             "The user id of a member by display name or user name (\"alice\" for @alice:example.org); NULL if none.");
	add_function(environment, "kind", LQL_VALUE_TYPE_STRING, fn_kind, run, 1, "kind(mimetype: String) -> String",
	             "image, video, audio or file for a MIME type.");
	add_function(environment, "permalink", LQL_VALUE_TYPE_STRING, fn_permalink, run, 2,
	             "permalink(room_id: String, event_id: String) -> String", "A matrix.to link to a message.");
	add_function(environment, "urls", LQL_VALUE_TYPE_ARRAY, fn_urls, run, 1, "urls(text: String) -> Array",
	             "Every http(s) link in a text.");
}
