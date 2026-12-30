/* lattice-ipc-link.c - one connection between the daemon and a client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * JSON-RPC 2.0, one message per line, over a unix socket.  Both ends are
 * the same: each may ask (a message with an id is answered) and tell (one
 * without is not).  Nothing blocks: lines are read and written with GIO's
 * asynchronous calls on the main loop.
 *
 * The other end runs as the same user (lattice_ipc_link_check_peer()),
 * but it may still be broken or an older build.  So a line has a size
 * limit, a message that is not one is refused, and a peer that does not
 * read is cut off once LATTICE_IPC_MAX_BACKLOG bytes wait for it, rather
 * than let the daemon's memory grow for it.
 *
 * Nothing of a message is ever logged: it is what people wrote.
 */

#include "lattice.h"
#include "ipc/lattice-ipc-private.h"

#include <gio/gunixsocketaddress.h>
#include <gio/gunixconnection.h>
#include "matrix-glib.h"

#include <string.h>
#include <unistd.h>

/* JSON-RPC's own codes; a LatticeError is LATTICE_CODE_BASE - its value */
#define CODE_PARSE        (-32700)
#define CODE_INVALID      (-32600)
#define CODE_NO_METHOD    (-32601)
#define CODE_CANCELLED    (-32800)
#define LATTICE_CODE_BASE (-33000)

struct _LatticeIpcCall
{
	LatticeIpcLink *link;
	gint64          id;
	gchar          *method;
	JsonObject     *params;
	GCancellable   *cancellable;
};

struct _LatticeIpcLink
{
	GObject            parent_instance;

	GSocketConnection *connection;
	GCancellable      *cancellable;
	GByteArray        *in;          /* what came of the line being read */
	guint8             chunk[16384];
	GQueue            *out;         /* GBytes: lines not sent yet */
	gsize              backlog;
	gsize              sent;        /* of the first line */
	gboolean           writing;
	gboolean           open;
	gint64             next_id;
	GHashTable        *waiting;     /* id (gint64 *) -> GTask: our requests */
	void             (*before)(gpointer user_data);
	gpointer           before_data;
	GHashTable        *serving;     /* id (gint64 *) -> LatticeIpcCall (borrowed): theirs */
};

G_DEFINE_FINAL_TYPE(LatticeIpcLink, lattice_ipc_link, G_TYPE_OBJECT)

enum
{
	SIGNAL_CALL,
	SIGNAL_EVENT,
	SIGNAL_CLOSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void asked_done(GTask *task);
static void read_more(LatticeIpcLink *self);
static void write_more(LatticeIpcLink *self);

/* ── the socket's place ──────────────────────────────────────────────── */

/*
 * lattice_ipc_socket_path:
 *
 * One socket per account store, in the user's runtime directory (0700, on
 * tmpfs, gone at logout).  The name is a hash, as the instance's bus name
 * is: a path in it could be too long for a socket address.
 */
gchar *
lattice_ipc_socket_path(
	const gchar *data_dir
){
	g_autofree gchar *full = g_canonicalize_filename(data_dir, NULL);
	g_autofree gchar *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, full, -1);
	g_autofree gchar *name = g_strdup_printf("%.16s.sock", hash);

	return g_build_filename(g_get_user_runtime_dir(), "lattice", name, NULL);
}

gboolean
lattice_ipc_link_check_peer(
	GSocketConnection  *connection,
	GError            **error
){
#ifdef G_OS_WIN32
	/* a unix socket there does not say who is at the other end, and what
	 * cannot be checked is refused */
	(void)connection;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
	                    "Windows does not say whose program the other end is");
	return FALSE;
#else
	g_autoptr(GCredentials) peer = NULL;
	uid_t uid;

	peer = g_socket_get_credentials(g_socket_connection_get_socket(connection), error);
	if (peer == NULL)
		return FALSE;
	uid = g_credentials_get_unix_user(peer, error);
	if (uid == (uid_t)-1)
		return FALSE;
	if (uid == getuid())
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "the other end is another user's program");
	return FALSE;
#endif
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
call_free(
	LatticeIpcCall *call
){
	g_clear_object(&call->link);
	g_free(call->method);
	g_clear_pointer(&call->params, json_object_unref);
	g_clear_object(&call->cancellable);
	g_free(call);
}

static void
lattice_ipc_link_dispose(
	GObject *object
){
	lattice_ipc_link_close(LATTICE_IPC_LINK(object));
	G_OBJECT_CLASS(lattice_ipc_link_parent_class)->dispose(object);
}

static void
lattice_ipc_link_finalize(
	GObject *object
){
	LatticeIpcLink *self = LATTICE_IPC_LINK(object);

	g_clear_object(&self->connection);
	g_clear_object(&self->cancellable);
	g_byte_array_unref(self->in);
	g_queue_free_full(self->out, (GDestroyNotify)g_bytes_unref);
	g_hash_table_unref(self->waiting);
	g_hash_table_unref(self->serving);
	G_OBJECT_CLASS(lattice_ipc_link_parent_class)->finalize(object);
}

static void
lattice_ipc_link_class_init(
	LatticeIpcLinkClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_ipc_link_dispose;
	object_class->finalize = lattice_ipc_link_finalize;

	/* ::call (LatticeIpcCall): the other side asks; a handler takes the
	 * call (answers it now or later) and returns TRUE */
	signals[SIGNAL_CALL] = g_signal_new("call", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                    g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 1,
	                                    G_TYPE_POINTER);
	/* ::event (method, JsonObject): the other side tells */
	signals[SIGNAL_EVENT] = g_signal_new("event", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                     G_TYPE_NONE, 2, G_TYPE_STRING, JSON_TYPE_OBJECT);
	/* ::closed: once, whoever closed it */
	signals[SIGNAL_CLOSED] = g_signal_new("closed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                      NULL, G_TYPE_NONE, 0);
}

static void
lattice_ipc_link_init(
	LatticeIpcLink *self
){
	self->in = g_byte_array_new();
	self->out = g_queue_new();
	self->cancellable = g_cancellable_new();
	self->waiting = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_object_unref);
	self->serving = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
}

LatticeIpcLink *
lattice_ipc_link_new(
	GSocketConnection *connection
){
	LatticeIpcLink *self = g_object_new(LATTICE_TYPE_IPC_LINK, NULL);

	self->connection = g_object_ref(connection);
	self->open = TRUE;
	return self;
}

gboolean
lattice_ipc_link_get_open(
	LatticeIpcLink *self
){
	return self->open;
}

void
lattice_ipc_link_start(
	LatticeIpcLink *self
){
	read_more(self);
}

static void
on_stream_closed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)user_data;
	g_io_stream_close_finish(G_IO_STREAM(source), result, NULL);
}

static gboolean
close_stream(
	gpointer user_data
){
	g_io_stream_close_async(G_IO_STREAM(user_data), G_PRIORITY_DEFAULT, NULL, on_stream_closed, NULL);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_ipc_link_close:
 *
 * Ends the connection: what we asked fails, what we were asked is
 * cancelled, and ::closed says so.
 */
void
lattice_ipc_link_close(
	LatticeIpcLink *self
){
	g_autoptr(GPtrArray) tasks = NULL;
	g_autoptr(GPtrArray) calls = NULL;
	GHashTableIter it;
	gpointer value;
	guint i;

	if (!self->open)
		return;
	self->open = FALSE;
	g_object_ref(self);
	g_cancellable_cancel(self->cancellable);
	/* the other end hears of it now, but the descriptor is closed only once
	 * the main loop has let go of the cancelled read: a closed one among
	 * those it watches fails the whole turn on macOS (select(), EBADF) */
	g_socket_shutdown(g_socket_connection_get_socket(self->connection), TRUE, TRUE, NULL);
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, close_stream, g_object_ref(self->connection), g_object_unref);

	tasks = g_ptr_array_new_with_free_func(g_object_unref);
	g_hash_table_iter_init(&it, self->waiting);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_ptr_array_add(tasks, g_object_ref(value));
	g_hash_table_remove_all(self->waiting);
	calls = g_ptr_array_new_with_free_func(g_object_unref);
	g_hash_table_iter_init(&it, self->serving);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_ptr_array_add(calls, g_object_ref(((LatticeIpcCall *)value)->cancellable));
	g_hash_table_remove_all(self->serving);
	for (i = 0; i < calls->len; i++)
		g_cancellable_cancel(calls->pdata[i]);
	for (i = 0; i < tasks->len; i++)
	{
		asked_done(tasks->pdata[i]);
		g_task_return_new_error(tasks->pdata[i], LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                        "the lattice daemon went away");
	}
	g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
	g_object_unref(self);
}

/* ── writing ─────────────────────────────────────────────────────────── */

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeIpcLink) self = user_data;
	gssize n;

	n = g_output_stream_write_finish(G_OUTPUT_STREAM(source), result, NULL);
	self->writing = FALSE;
	if (n <= 0)
	{
		lattice_ipc_link_close(self);
		return;
	}
	self->sent += (gsize)n;
	self->backlog -= (gsize)n;
	if (self->sent >= g_bytes_get_size(g_queue_peek_head(self->out)))
	{
		g_bytes_unref(g_queue_pop_head(self->out));
		self->sent = 0;
	}
	write_more(self);
}

static void
write_more(
	LatticeIpcLink *self
){
	GBytes *line = g_queue_peek_head(self->out);
	const guint8 *data;
	gsize size;

	if (self->writing || line == NULL || !self->open)
		return;
	data = g_bytes_get_data(line, &size);
	self->writing = TRUE;
	g_output_stream_write_async(g_io_stream_get_output_stream(G_IO_STREAM(self->connection)), data + self->sent,
	                            size - self->sent, G_PRIORITY_DEFAULT, self->cancellable, on_written,
	                            g_object_ref(self));
}

static gboolean
close_later(
	gpointer user_data
){
	lattice_ipc_link_close(user_data);
	return G_SOURCE_REMOVE;
}

/* A sent line may have carried a password: nothing of it stays behind. */
static void
line_free(
	gpointer data
){
	GString *text = data;

	matrix_secure_wipe(text->str, text->len);
	g_string_free(text, TRUE);
}

/* Queues @message (taken) as one line; FALSE when it is over the limit. */
static gboolean
send_message(
	LatticeIpcLink *self,
	JsonObject     *message
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	GString *text;
	gchar *json;
	gsize size;

	json_object_set_string_member(message, "jsonrpc", "2.0");
	json_node_take_object(node, message);
	if (!self->open)
		return TRUE;
	/* json-glib escapes line ends, so a message is one line */
	json = json_to_string(node, FALSE);
	text = g_string_new(json);
	matrix_secure_free_string(json);
	g_string_append_c(text, '\n');
	size = text->len;
	if (size > LATTICE_IPC_MAX_MESSAGE)
	{
		line_free(text);
		return FALSE;
	}
	if (self->backlog + size > LATTICE_IPC_MAX_BACKLOG)
	{
		/* later: the caller may be walking what ::closed changes */
		g_warning("ipc: the other end does not read; cutting it off");
		line_free(text);
		g_idle_add_full(G_PRIORITY_DEFAULT, close_later, g_object_ref(self), g_object_unref);
		return TRUE;
	}
	self->backlog += size;
	g_queue_push_tail(self->out, g_bytes_new_with_free_func(text->str, size, line_free, text));
	write_more(self);
	return TRUE;
}

void
lattice_ipc_link_notify(
	LatticeIpcLink *self,
	const gchar    *method,
	JsonObject     *params
){
	JsonObject *message = json_object_new();

	json_object_set_string_member(message, "method", method);
	json_object_set_object_member(message, "params", params != NULL ? params : json_object_new());
	if (!send_message(self, message))
		g_warning("ipc: %s is too large to send", method);
}

/* ── asking ──────────────────────────────────────────────────────────── */

typedef struct
{
	gint64  id;
	gulong  cancel_id;
} Asked;

/* The caller gave up: it hears so at once, and the other side may stop. */
static void
on_ask_cancelled(
	GCancellable *cancellable,
	gpointer      user_data
){
	g_autoptr(GTask) task = g_object_ref(G_TASK(user_data));
	LatticeIpcLink *self = g_task_get_source_object(task);
	Asked *asked = g_task_get_task_data(task);
	JsonObject *params = json_object_new();

	g_signal_handler_disconnect(cancellable, asked->cancel_id);
	asked->cancel_id = 0;
	json_object_set_int_member(params, "id", asked->id);
	lattice_ipc_link_notify(self, "cancel", params);
	g_hash_table_remove(self->waiting, &asked->id);
	g_task_return_error_if_cancelled(task);
}

void
lattice_ipc_link_request_async(
	LatticeIpcLink      *self,
	const gchar         *method,
	JsonObject          *params,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	JsonObject *message;
	Asked *asked;

	g_task_set_source_tag(task, lattice_ipc_link_request_async);
	if (!self->open)
	{
		g_clear_pointer(&params, json_object_unref);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not connected to the lattice daemon");
		return;
	}
	if (g_task_return_error_if_cancelled(task))
	{
		g_clear_pointer(&params, json_object_unref);
		return;
	}
	asked = g_new0(Asked, 1);
	asked->id = ++self->next_id;
	g_task_set_task_data(task, asked, g_free);
	message = json_object_new();
	json_object_set_int_member(message, "id", asked->id);
	json_object_set_string_member(message, "method", method);
	json_object_set_object_member(message, "params", params != NULL ? params : json_object_new());
	if (!send_message(self, message))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "too large for the lattice daemon");
		return;
	}
	g_hash_table_replace(self->waiting, g_memdup2(&asked->id, sizeof asked->id), g_object_ref(task));
	if (cancellable != NULL)
		asked->cancel_id = g_signal_connect(cancellable, "cancelled", G_CALLBACK(on_ask_cancelled), task);
}

JsonObject *
lattice_ipc_link_request_finish(
	LatticeIpcLink  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* A request is over: its cancellable is let go. */
static void
asked_done(
	GTask *task
){
	Asked *asked = g_task_get_task_data(task);

	if (asked->cancel_id != 0)
		g_signal_handler_disconnect(g_task_get_cancellable(task), asked->cancel_id);
	asked->cancel_id = 0;
}

static void
take_answer(
	LatticeIpcLink *self,
	gint64          id,
	JsonObject     *message
){
	g_autoptr(GTask) task = NULL;
	JsonObject *problem = lattice_ipc_get_object(message, "error");
	JsonObject *value;

	task = g_hash_table_lookup(self->waiting, &id);
	if (task == NULL)
		return;
	g_object_ref(task);
	g_hash_table_remove(self->waiting, &id);
	asked_done(task);
	if (problem != NULL)
	{
		gint64 code = lattice_ipc_get_int(problem, "code", 0);
		const gchar *text = lattice_ipc_get_string(problem, "message");

		if (code == CODE_CANCELLED)
			g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "%s", "Cancelled");
		else
			g_task_return_new_error(task, LATTICE_ERROR,
			                        code <= LATTICE_CODE_BASE && code > LATTICE_CODE_BASE - 100
			                        ? (gint)(LATTICE_CODE_BASE - code)
			                        : code == CODE_NO_METHOD ? LATTICE_ERROR_NOT_SUPPORTED : LATTICE_ERROR_FAILED,
			                        "%s", text != NULL ? text : "the lattice daemon refused");
		return;
	}
	value = lattice_ipc_get_object(message, "result");
	g_task_return_pointer(task, value != NULL ? json_object_ref(value) : json_object_new(),
	                      (GDestroyNotify)json_object_unref);
}

/* ── answering ───────────────────────────────────────────────────────── */

const gchar *
lattice_ipc_call_get_method(
	LatticeIpcCall *call
){
	return call->method;
}

JsonObject *
lattice_ipc_call_get_params(
	LatticeIpcCall *call
){
	return call->params;
}

GCancellable *
lattice_ipc_call_get_cancellable(
	LatticeIpcCall *call
){
	return call->cancellable;
}

static void
answer_error(
	LatticeIpcLink *self,
	gint64          id,
	gint            code,
	const gchar    *text
){
	JsonObject *message = json_object_new();
	JsonObject *problem = json_object_new();

	json_object_set_int_member(problem, "code", code);
	json_object_set_string_member(problem, "message", g_utf8_validate(text, -1, NULL) ? text : "error");
	json_object_set_int_member(message, "id", id);
	json_object_set_object_member(message, "error", problem);
	send_message(self, message);
}

void
lattice_ipc_call_return(
	LatticeIpcCall *call,
	JsonObject     *result
){
	JsonObject *message = json_object_new();

	if (call->link->before != NULL)
		call->link->before(call->link->before_data);
	g_hash_table_remove(call->link->serving, &call->id);
	json_object_set_int_member(message, "id", call->id);
	json_object_set_object_member(message, "result", result != NULL ? result : json_object_new());
	if (!send_message(call->link, message))
		answer_error(call->link, call->id, LATTICE_CODE_BASE - LATTICE_ERROR_TOO_LARGE, "the answer is too large");
	call_free(call);
}

void
lattice_ipc_call_fail(
	LatticeIpcCall *call,
	GError         *error
){
	gint code = CODE_INVALID;

	if (call->link->before != NULL)
		call->link->before(call->link->before_data);
	if (error->domain == LATTICE_ERROR)
		code = LATTICE_CODE_BASE - error->code;
	else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		code = CODE_CANCELLED;
	else
		code = LATTICE_CODE_BASE - LATTICE_ERROR_FAILED;
	g_hash_table_remove(call->link->serving, &call->id);
	answer_error(call->link, call->id, code, error->message);
	g_error_free(error);
	call_free(call);
}

static void
take_call(
	LatticeIpcLink *self,
	gint64          id,
	const gchar    *method,
	JsonObject     *params
){
	LatticeIpcCall *call;
	gboolean taken = FALSE;

	if (g_hash_table_contains(self->serving, &id))
	{
		answer_error(self, id, CODE_INVALID, "this id is in use");
		return;
	}
	call = g_new0(LatticeIpcCall, 1);
	call->link = g_object_ref(self);
	call->id = id;
	call->method = g_strdup(method);
	call->params = params != NULL ? json_object_ref(params) : json_object_new();
	call->cancellable = g_cancellable_new();
	g_hash_table_replace(self->serving, g_memdup2(&id, sizeof id), call);
	g_signal_emit(self, signals[SIGNAL_CALL], 0, call, &taken);
	if (taken)
		return;
	g_hash_table_remove(self->serving, &id);
	answer_error(self, id, CODE_NO_METHOD, "no such method");
	call_free(call);
}

/* ── reading ─────────────────────────────────────────────────────────── */

/* One line; FALSE when the other end does not speak the protocol. */
static gboolean
take_line(
	LatticeIpcLink *self,
	const gchar    *line,
	gsize           length
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonNode *id_node;
	JsonObject *message;
	const gchar *method;
	gint64 id = 0;

	if (length == 0)
		return TRUE;
	/* json-glib wants UTF-8 checked first */
	if (!g_utf8_validate_len(line, length, NULL))
		return FALSE;
	parser = json_parser_new_immutable();
	if (!json_parser_load_from_data(parser, line, (gssize)length, NULL))
		return FALSE;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return FALSE;
	message = json_node_get_object(root);
	method = lattice_ipc_get_string(message, "method");
	id_node = json_object_get_member(message, "id");
	if (id_node != NULL)
	{
		if (!JSON_NODE_HOLDS_VALUE(id_node) || json_node_get_value_type(id_node) != G_TYPE_INT64)
			return FALSE;
		id = json_node_get_int(id_node);
	}
	if (method == NULL)
	{
		if (id_node == NULL)
			return FALSE;
		take_answer(self, id, message);
	}
	else if (id_node != NULL)
		take_call(self, id, method, lattice_ipc_get_object(message, "params"));
	else if (strcmp(method, "cancel") == 0)
	{
		gint64 which = lattice_ipc_get_int(lattice_ipc_get_object(message, "params"), "id", 0);
		LatticeIpcCall *call = g_hash_table_lookup(self->serving, &which);

		if (call != NULL)
		{
			g_autoptr(GCancellable) cancellable = g_object_ref(call->cancellable);

			g_cancellable_cancel(cancellable);
		}
	}
	else
	{
		JsonObject *params = lattice_ipc_get_object(message, "params");
		g_autoptr(JsonObject) kept = params != NULL ? json_object_ref(params) : json_object_new();

		g_signal_emit(self, signals[SIGNAL_EVENT], 0, method, kept);
	}
	return TRUE;
}

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeIpcLink) self = user_data;
	const guint8 *start;
	const guint8 *end;
	gsize used = 0;
	gsize from;
	gssize n;

	n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);
	if (n <= 0 || !self->open)
	{
		lattice_ipc_link_close(self);
		return;
	}
	/* only the new bytes can hold a line's end */
	from = self->in->len;
	g_byte_array_append(self->in, self->chunk, (guint)n);
	while (self->open)
	{
		start = self->in->data + used;
		end = memchr(self->in->data + MAX(from, used), '\n', self->in->len - MAX(from, used));
		if (end == NULL)
			break;
		if (!take_line(self, (const gchar *)start, (gsize)(end - start)))
		{
			g_warning("ipc: the other end sent something that is no message; closing");
			lattice_ipc_link_close(self);
			return;
		}
		used += (gsize)(end - start) + 1;
	}
	if (!self->open)
		return;
	if (used > 0)
		matrix_secure_wipe(self->in->data, used);
	if (used > 0)
		g_byte_array_remove_range(self->in, 0, (guint)used);
	if (self->in->len > LATTICE_IPC_MAX_MESSAGE)
	{
		g_warning("ipc: a message is over the size limit; closing");
		lattice_ipc_link_close(self);
		return;
	}
	read_more(self);
}

static void
read_more(
	LatticeIpcLink *self
){
	if (!self->open)
		return;
	g_input_stream_read_async(g_io_stream_get_input_stream(G_IO_STREAM(self->connection)), self->chunk,
	                          sizeof self->chunk, G_PRIORITY_DEFAULT, self->cancellable, on_read, g_object_ref(self));
}

gboolean
lattice_ipc_link_is_serving(
	LatticeIpcLink *self,
	GCancellable   *cancellable
){
	GHashTableIter it;
	gpointer value;

	if (cancellable == NULL)
		return FALSE;
	g_hash_table_iter_init(&it, self->serving);
	while (g_hash_table_iter_next(&it, NULL, &value))
		if (((LatticeIpcCall *)value)->cancellable == cancellable)
			return TRUE;
	return FALSE;
}

void
lattice_ipc_link_set_before_answer(
	LatticeIpcLink *self,
	void          (*before)(gpointer user_data),
	gpointer        user_data
){
	self->before = before;
	self->before_data = user_data;
}
