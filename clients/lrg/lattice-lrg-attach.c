/* lattice-lrg-attach.c - files on their way into a message
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Files wait above the entry until the message is sent: from the desktop's
 * file chooser (the FileChooser portal; without one the minibuffer asks),
 * dropped on the window, or pasted.  Each conversation has its own, kept
 * with its chat controller, so they never follow the user into another
 * room.
 *
 * liblattice prepares and sends them (metadata, the server's size limit,
 * the unverified-session gate).  Nothing here reads a file but a pasted
 * picture, which is written to a private directory of its own first; it
 * lives as long as the frontend, because an upload may be tried again, and
 * is wiped then.
 */

#include "lattice-lrg-private.h"

#include <string.h>

#define PORTAL_NAME    "org.freedesktop.portal.Desktop"
#define PORTAL_PATH    "/org/freedesktop/portal/desktop"
#define PORTAL_CHOOSER "org.freedesktop.portal.FileChooser"
#define PORTAL_REQUEST "org.freedesktop.portal.Request"

/* The largest picture taken from the clipboard */
#define PASTE_MAX (64 * 1024 * 1024)

/* Files waiting in one conversation at most */
#define MAX_FILES (32)

typedef struct
{
	gchar   *path;
	gchar   *name;
	guint64  size;
} File;

typedef struct
{
	GPtrArray *files;     /* File */
	gboolean   sending;
} Strip;

/* A picture from the clipboard, in a directory of its own. */
typedef struct
{
	gchar                *dir;
	gchar                *path;
	LatticeTimelineModel *timeline;  /* where it was sent, else NULL */
	gchar                *txn_id;
} Pasted;

static void
pasted_free(
	gpointer data
){
	Pasted *p = data;

	g_clear_object(&p->timeline);
	g_free(p->dir);
	g_free(p->path);
	g_free(p->txn_id);
	g_free(p);
}

static void
file_free(
	gpointer data
){
	File *f = data;

	g_free(f->path);
	g_free(f->name);
	g_free(f);
}

static void
strip_free(
	gpointer data
){
	Strip *s = data;

	g_ptr_array_unref(s->files);
	g_free(s);
}

/* The files waiting in a conversation, made on first use. */
static Strip *
strip_of(
	LatticeChatController *controller
){
	Strip *s = g_object_get_data(G_OBJECT(controller), "lattice-lrg-files");

	if (s == NULL)
	{
		s = g_new0(Strip, 1);
		s->files = g_ptr_array_new_with_free_func(file_free);
		g_object_set_data_full(G_OBJECT(controller), "lattice-lrg-files", s, strip_free);
	}
	return s;
}

guint
lattice_lrg_attach_count(
	LatticeLrgPane    *pane
){
	return pane->controller != NULL ? strip_of(pane->controller)->files->len : 0;
}

/* "notes.org · 1.2 MB", NULL past the end. */
gchar *
lattice_lrg_attach_describe(
	LatticeLrgPane    *pane,
	guint              index
){
	g_autofree gchar *size = NULL;
	File *f;

	if (index >= lattice_lrg_attach_count(pane))
		return NULL;
	f = g_ptr_array_index(strip_of(pane->controller)->files, index);
	size = lattice_text_format_size(f->size);
	return g_strdup_printf("%s \xc2\xb7 %s", f->name, size);
}

void
lattice_lrg_attach_remove(
	LatticeLrgPane    *pane,
	guint              index
){
	if (index >= lattice_lrg_attach_count(pane) || strip_of(pane->controller)->sending)
		return;
	g_ptr_array_remove_index(strip_of(pane->controller)->files, index);
	lattice_lrg_composer_mode_changed(pane);
}

/* ── adding ───────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeChatController *controller;  /* the conversation it was meant for */
} Adding;

static Adding *
adding_new(
	LatticeLrgBackend *self
){
	Adding *a = g_new0(Adding, 1);

	a->self = g_object_ref(self);
	a->controller = g_object_ref(self->pane->controller);
	return a;
}

static void
adding_free(
	Adding *a
){
	g_object_unref(a->self);
	g_object_unref(a->controller);
	g_free(a);
}

/* What to say, when there is still somebody to say it to. */
static void
tell(
	LatticeLrgBackend *self,
	const gchar       *text
){
	if (self->app != NULL)
		lattice_lrg_set_status(self, text);
}

static void
on_file_info(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Adding *a = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, &error);
	Strip *s = strip_of(a->controller);

	if (info == NULL)
		tell(a->self, error->message);
	else if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
		tell(a->self, "Only files can be sent, not folders");
	else if (s->files->len >= MAX_FILES)
		tell(a->self, "That is as many files as one message can carry");
	else
	{
		File *f = g_new0(File, 1);

		f->path = g_file_get_path(G_FILE(source));
		f->name = g_utf8_make_valid(g_file_info_get_display_name(info), -1);
		f->size = (guint64)MAX(g_file_info_get_size(info), 0);
		g_ptr_array_add(s->files, f);
		LatticeLrgPane *pane = a->self->app != NULL ? lattice_lrg_pane_with(a->self, a->controller) : NULL;

		if (pane != NULL)
		{
			/* never away from a page: what is typed there may be a secret */
			if (pane == a->self->pane && !lattice_lrg_is_covered(a->self) && !lattice_lrg_is_locked(a->self) &&
			    lrg_canvas_get_focused_widget(a->self->canvas) == NULL)
				lrg_canvas_set_focused_widget(a->self->canvas, LRG_WIDGET(pane->entry));
			lattice_lrg_composer_mode_changed(pane);
		}
	}
	adding_free(a);
}

/* Puts a local file with those waiting, once the disk says it is one. */
static void
add_file(
	Adding *a,
	GFile  *file
){
	if (!g_file_is_native(file))
	{
		tell(a->self, "Only files on this computer can be sent");
		adding_free(a);
		return;
	}
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE ","
	                        G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL,
	                        on_file_info, a);
}

void
lattice_lrg_attach_path(
	LatticeLrgBackend *self,
	const gchar       *path
){
	g_autofree gchar *full = NULL;
	g_autoptr(GFile) file = NULL;

	if (self->pane->controller == NULL || lattice_lrg_is_locked(self))
	{
		lattice_lrg_set_status(self, "Open a conversation first");
		return;
	}
	full = lattice_path_expand(path);
	file = g_file_new_for_path(full);
	add_file(adding_new(self), file);
}

/* ── the desktop's file chooser ───────────────────────────────────────── */

typedef struct
{
	Adding          *adding;
	GDBusConnection *bus;
	guint            response;
	gchar           *handle;
} Chooser;

static void
chooser_free(
	Chooser *c
){
	if (c->response != 0)
		g_dbus_connection_signal_unsubscribe(c->bus, c->response);
	g_clear_object(&c->bus);
	g_clear_pointer(&c->adding, adding_free);
	g_free(c->handle);
	g_free(c);
}

/* No chooser on this desktop: the minibuffer asks for the path. */
static void
ask_in_minibuffer(
	Chooser *c
){
	LatticeLrgBackend *self = c->adding->self;

	if (self->app != NULL && self->pane->controller == c->adding->controller)
		(void)lattice_commands_run(self->commands, "attach-file");
	chooser_free(c);
}

static void
on_chosen(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *name,
	GVariant        *parameters,
	gpointer         user_data
){
	Chooser *c = user_data;
	g_autoptr(GVariant) results = NULL;
	g_autofree const gchar **uris = NULL;
	guint32 response = 2;
	guint i;

	(void)bus;
	(void)sender;
	(void)path;
	(void)interface;
	(void)name;
	if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
		g_variant_get(parameters, "(u@a{sv})", &response, &results);
	if (response == 0 && results != NULL && g_variant_lookup(results, "uris", "^a&s", &uris))
		for (i = 0; uris[i] != NULL && i < MAX_FILES; i++)
		{
			g_autoptr(GFile) file = g_file_new_for_uri(uris[i]);
			Adding *a = g_new0(Adding, 1);

			a->self = g_object_ref(c->adding->self);
			a->controller = g_object_ref(c->adding->controller);
			add_file(a, file);
		}
	chooser_free(c);
}

static void
on_chooser_open(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Chooser *c = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);

	if (reply != NULL)
		return;
	g_debug("no file chooser portal: %s", error->message);
	ask_in_minibuffer(c);
}

static void
on_chooser_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Chooser *c = user_data;
	g_autofree gchar *token = g_strdup_printf("lattice%08x", g_random_int());
	g_autofree gchar *name = NULL;
	GVariantBuilder options;

	(void)source;
	c->bus = g_bus_get_finish(result, NULL);
	if (c->bus == NULL || c->adding->self->app == NULL)
	{
		ask_in_minibuffer(c);
		return;
	}
	/* listened to before asking: the answer may be faster than the reply */
	name = g_strdup(g_dbus_connection_get_unique_name(c->bus) + 1);
	g_strdelimit(name, ".", '_');
	c->handle = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, name, token);
	c->response = g_dbus_connection_signal_subscribe(c->bus, PORTAL_NAME, PORTAL_REQUEST, "Response", c->handle, NULL,
	                                                 G_DBUS_SIGNAL_FLAGS_NONE, on_chosen, c, NULL);
	g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
	g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(TRUE));
	g_dbus_connection_call(c->bus, PORTAL_NAME, PORTAL_PATH, PORTAL_CHOOSER, "OpenFile",
	                       g_variant_new("(ssa{sv})", "", "Send files", &options), G_VARIANT_TYPE("(o)"),
	                       G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_chooser_open, c);
}

void
lattice_lrg_attach_choose(
	LatticeLrgBackend *self
){
	Chooser *c;

	if (self->pane->controller == NULL || lattice_lrg_is_locked(self))
		return;
	c = g_new0(Chooser, 1);
	c->adding = adding_new(self);
	g_bus_get(G_BUS_TYPE_SESSION, NULL, on_chooser_bus, c);
}

/* ── the clipboard ────────────────────────────────────────────────────── */

static const struct { const gchar *mime; const gchar *extension; } pictures[] = {
	{ "image/png", "png" }, { "image/jpeg", "jpg" }, { "image/webp", "webp" }, { "image/gif", "gif" }
};

typedef struct
{
	GBytes      *bytes;
	const gchar *extension;
	gchar       *path;       /* set by the worker */
} Paste;

static void
paste_free(
	gpointer data
){
	Paste *p = data;

	g_bytes_unref(p->bytes);
	g_free(p->path);
	g_free(p);
}

/* On a worker: the picture into a directory only this user can enter. */
static void
paste_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Paste *p = data;
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
	g_autofree gchar *name = g_strdup_printf("pasted-image_%s.%s", stamp, p->extension);
	g_autofree gchar *dir = NULL;
	GError *error = NULL;
	gsize size = 0;
	const gchar *bytes = g_bytes_get_data(p->bytes, &size);

	(void)source;
	(void)cancellable;
	dir = lattice_file_make_private_dir("lattice-paste", &error);
	if (dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	p->path = g_build_filename(dir, name, NULL);
	if (!g_file_set_contents_full(p->path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
	{
		lattice_file_wipe_dir(dir);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&dir), g_free);
}

static void
on_paste_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Adding *a = user_data;
	Paste *p = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;
	gchar *dir = g_task_propagate_pointer(G_TASK(result), &error);
	g_autoptr(GFile) file = NULL;

	(void)source;
	a->self->cleanups--;
	if (dir == NULL)
	{
		tell(a->self, error->message);
		adding_free(a);
		return;
	}
	if (a->self->app == NULL)
	{
		/* closed meanwhile: nothing will send it */
		lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
		g_free(dir);
		adding_free(a);
		return;
	}
	{
		Pasted *mine = g_new0(Pasted, 1);

		mine->dir = dir;
		mine->path = g_strdup(p->path);
		g_ptr_array_add(a->self->pasted, mine);
	}
	file = g_file_new_for_path(p->path);
	add_file(a, file);
}

/* Takes a picture's bytes as a file to send. */
void
lattice_lrg_attach_bytes(
	LatticeLrgBackend *self,
	GBytes            *bytes,
	const gchar       *mime
){
	g_autoptr(GTask) task = NULL;
	Paste *p;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(pictures); i++)
		if (g_strcmp0(pictures[i].mime, mime) == 0)
			break;
	if (self->pane->controller == NULL || i == G_N_ELEMENTS(pictures) || g_bytes_get_size(bytes) == 0)
	{
		tell(self, "The clipboard holds nothing that can be sent");
		return;
	}
	p = g_new0(Paste, 1);
	p->bytes = g_bytes_ref(bytes);
	p->extension = pictures[i].extension;
	task = g_task_new(NULL, NULL, on_paste_written, adding_new(self));
	g_task_set_task_data(task, p, paste_free);
	self->cleanups++;
	g_task_run_in_thread(task, paste_thread);
}

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeChatController *controller;
	const gchar           *mime;
} Reading;

static void
on_clipboard_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Reading *r = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = lrg_clipboard_reader_read_finish(LRG_CLIPBOARD_READER(source), result, &error);

	if (r->self->app == NULL || r->self->pane->controller != r->controller)
		;    /* closed, or another conversation is open: it was for that one */
	else if (bytes == NULL)
		tell(r->self, error->message);
	else if (strcmp(r->mime, "text/uri-list") == 0)
	{
		g_autofree gchar *text = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
		g_auto(GStrv) uris = g_uri_list_extract_uris(text);
		guint i;

		for (i = 0; uris[i] != NULL && i < MAX_FILES; i++)
		{
			g_autoptr(GFile) file = g_file_new_for_uri(uris[i]);

			add_file(adding_new(r->self), file);
		}
	}
	else
		lattice_lrg_attach_bytes(r->self, bytes, r->mime);
	g_object_unref(r->self);
	g_object_unref(r->controller);
	g_free(r);
}

/*
 * lattice_lrg_attach_paste:
 *
 * Takes files or a picture from the clipboard.  FALSE when it holds
 * neither, or text as well (an office suite offers its text as a picture
 * too, and the text is what was meant): the entry pastes then.
 */
gboolean
lattice_lrg_attach_paste(
	LatticeLrgBackend *self
){
	const gchar *mime = NULL;
	Reading *r;
	guint i;

	if (self->clipboard == NULL || self->pane->controller == NULL || lattice_lrg_is_locked(self))
		return FALSE;
	if (lrg_clipboard_reader_has_type(self->clipboard, "text/uri-list"))
		mime = "text/uri-list";
	else if (!lrg_clipboard_reader_has_type(self->clipboard, "text/plain;charset=utf-8") &&
	         !lrg_clipboard_reader_has_type(self->clipboard, "UTF8_STRING"))
		for (i = 0; i < G_N_ELEMENTS(pictures) && mime == NULL; i++)
			if (lrg_clipboard_reader_has_type(self->clipboard, pictures[i].mime))
				mime = pictures[i].mime;
	if (mime == NULL)
		return FALSE;
	r = g_new0(Reading, 1);
	r->self = g_object_ref(self);
	r->controller = g_object_ref(self->pane->controller);
	r->mime = mime;
	lrg_clipboard_reader_read_async(self->clipboard, mime, PASTE_MAX, NULL, on_clipboard_read, r);
	return TRUE;
}

/* ── sending ──────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeChatController *controller;
	gchar                 *caption;
	gboolean               single;   /* one file: the text is its caption */
	gchar                 *text;     /* what was written when it was sent */
	guint                  left;     /* files of this message; later ones wait */
} Sending;

static void send_next(Sending *s);

/* The file that just went was a pasted one: its message is watched, so that
 * it is not wiped while the upload still reads it. */
static void
watch_pasted(
	LatticeLrgBackend     *self,
	LatticeChatController *controller,
	const gchar           *path
){
	GListModel *list = G_LIST_MODEL(lattice_chat_controller_get_timeline(controller));
	gint at = list != NULL ? lattice_timeline_cursor_end(list, TRUE) : -1;
	g_autoptr(LatticeTimelineItem) echo = at >= 0 ? g_list_model_get_item(list, (guint)at) : NULL;
	guint i;

	for (i = 0; echo != NULL && self->pasted != NULL && i < self->pasted->len; i++)
	{
		Pasted *p = g_ptr_array_index(self->pasted, i);

		if (strcmp(p->path, path) != 0)
			continue;
		g_set_object(&p->timeline, LATTICE_TIMELINE_MODEL(list));
		g_free(p->txn_id);
		p->txn_id = g_strdup(lattice_timeline_item_get_txn_id(echo));
	}
}

static void
on_file_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Sending *s = user_data;
	LatticeLrgBackend *self = s->self;
	Strip *strip = strip_of(s->controller);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error);
	LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_with(self, s->controller) : NULL;
	gboolean here = pane != NULL;

	/* what was sent leaves the row; what was not stays, to try again */
	if (ok)
	{
		watch_pasted(self, s->controller, ((File *)g_ptr_array_index(strip->files, 0))->path);
		g_ptr_array_remove_index(strip->files, 0);
		s->left--;
		/* another room is open: the caption went, so its draft goes too */
		if (!here && s->caption != NULL && self->app != NULL &&
		    lattice_chat_controller_get_thread_root(s->controller) == NULL)
			(void)lattice_draft_store_set(lattice_app_get_drafts(self->app), lattice_chat_controller_get_room_id(s->controller),
			                              NULL, NULL);
		g_clear_pointer(&s->caption, g_free);
	}
	/* only those that were there when it was sent */
	if (ok && s->left > 0 && strip->files->len > 0)
	{
		send_next(s);
		return;
	}
	strip->sending = FALSE;
	if (!ok && self->app != NULL)
	{
		if (here && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_lrg_composer_ask_unverified(pane, error->message);
		else
			lattice_lrg_set_status(self, error->message);
	}
	/* the text: gone with a single file, on its own after several */
	if (ok && here)
	{
		if (!s->single)
			lattice_lrg_composer_send_text(pane);
		/* something else was written meanwhile: that stays */
		else if (strcmp(lrg_text_area_get_text(pane->entry), s->text) == 0)
			lattice_lrg_composer_sent(pane);
	}
	if (here)
		lattice_lrg_composer_mode_changed(pane);
	g_object_unref(s->self);
	g_object_unref(s->controller);
	g_free(s->caption);
	g_free(s->text);
	g_free(s);
}

static void
send_next(
	Sending *s
){
	File *f = g_ptr_array_index(strip_of(s->controller)->files, 0);

	lattice_chat_controller_send_attachment_async(s->controller, f->path, s->caption, NULL, on_file_sent, s);
}

/*
 * lattice_lrg_attach_send:
 *
 * Sends the files that wait, @text as the caption of a single one.  FALSE
 * when none waits and the text is a message of its own.
 */
gboolean
lattice_lrg_attach_send(
	LatticeLrgBackend *self,
	const gchar       *text
){
	Strip *strip = strip_of(self->pane->controller);
	Sending *s;

	if (strip->sending)
		return TRUE;
	/* a slash command or an edit is not a caption */
	if (strip->files->len == 0 || text[0] == '/' || lattice_chat_controller_get_editing(self->pane->controller) != NULL)
		return FALSE;
	strip->sending = TRUE;
	s = g_new0(Sending, 1);
	s->self = g_object_ref(self);
	s->controller = g_object_ref(self->pane->controller);
	s->left = strip->files->len;
	s->single = s->left == 1;
	s->text = g_strdup(text);
	s->caption = s->single && *text != '\0' ? g_strdup(text) : NULL;
	send_next(s);
	return TRUE;
}

void
lattice_lrg_attach_init(
	LatticeLrgBackend *self
){
	self->pasted = g_ptr_array_new_with_free_func(pasted_free);
}

/* Whether a pasted picture is still being uploaded. */
gboolean
lattice_lrg_attach_is_busy(
	LatticeLrgBackend *self
){
	guint i;

	for (i = 0; self->pasted != NULL && i < self->pasted->len; i++)
	{
		Pasted *p = g_ptr_array_index(self->pasted, i);
		LatticeTimelineItem *item = p->timeline != NULL && p->txn_id != NULL
		                            ? lattice_timeline_model_lookup_txn(p->timeline, p->txn_id) : NULL;

		if (item != NULL && lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENDING)
			return TRUE;
	}
	return FALSE;
}

/* The frontend closed: what was pasted is wiped. */
void
lattice_lrg_attach_clear(
	LatticeLrgBackend *self
){
	guint i;

	for (i = 0; self->pasted != NULL && i < self->pasted->len; i++)
		lattice_file_wipe_dir(((Pasted *)g_ptr_array_index(self->pasted, i))->dir);
	g_clear_pointer(&self->pasted, g_ptr_array_unref);
}

/* The first picture that waits in @pane: its path, for a caption; or NULL. */
gchar *
lattice_lrg_attach_first_picture(
	LatticeLrgPane  *pane,
	gchar          **mime
){
	guint i;

	for (i = 0; i < lattice_lrg_attach_count(pane); i++)
	{
		const File *f = g_ptr_array_index(strip_of(pane->controller)->files, i);
		g_autofree gchar *type = g_content_type_guess(f->path, NULL, 0, NULL);
		g_autofree gchar *name = type != NULL ? g_content_type_get_mime_type(type) : NULL;

		if (name != NULL && g_str_has_prefix(name, "image/"))
		{
			*mime = g_steal_pointer(&name);
			return g_strdup(f->path);
		}
	}
	return NULL;
}
