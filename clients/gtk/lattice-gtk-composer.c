/* lattice-gtk-composer.c - the message composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A GtkTextView in a rounded frame with, around it:
 *
 *   - the reply/edit banner (LatticeChatController:reply-to / :editing,
 *     text from lattice_chat_controller_describe_mode());
 *   - the completion list above it (LatticeComposerCompletion: /commands,
 *     @mentions, :emoji:, #rooms), a revealer rather than a popover so it
 *     never steals focus from the text;
 *   - attachment chips (GtkFileDialog), the emoji chooser, the sticker
 *     picker (LatticeStickerStore) and Send.
 *
 * Keys: Enter sends and Shift+Enter breaks the line (composer.send_on_enter;
 * off, Ctrl+Enter sends); Up in an empty composer edits the last own
 * message; Escape closes completion, then leaves reply or edit mode;
 * Tab, Up and Down drive the completion list; Ctrl+G edits the draft in the
 * external editor (composer.editor, lattice_editor_edit_async()).
 *
 * What Send does is LatticeChatController's: commands, plugins, Markdown,
 * the local echo.  On TRUE the composer clears; on FALSE the text stays
 * and the error is a toast.  Drafts are kept per room in
 * LatticeDraftStore, saved on room switch and on quit.
 *
 * What waits in the composer belongs to the conversation it was started
 * for: attached files, an edit and the text it replaced, and text too long
 * for the draft store stay with the LatticeChatController (one per account
 * and room), not with the pane, and files being read, pasted or sent hold a
 * LatticeGtkTarget.
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__
#include <libredroid-keyboard-images.h>
#endif

#ifdef LATTICE_HAVE_LIBSPELLING
#include <libspelling.h>
#endif

#include <glib/gstdio.h>
#include <string.h>

/* the composer grows to this and scrolls from there */
#define TEXT_MAX_PX (200)
/* as many as the library gives: the list scrolls */
#define COMPLETION_ROWS LATTICE_COMPLETION_MAX_RESULTS
/* a custom emoji's picture in the completion list */
#define COMPLETION_IMAGE_SIZE (20)

/* Kept with a conversation's controller: what was being written when an edit
 * began, the edit itself while its room is not open, and text that is no
 * draft on disk (a thread's, or longer than the drafts file takes) */
#define BEFORE_EDIT "lattice-gtk-before-edit"
#define EDIT_TEXT   "lattice-gtk-edit-text"
#define KEPT_TEXT   "lattice-gtk-kept-text"
#define STRIP       "lattice-gtk-files"

/* ── text helpers ────────────────────────────────────────────────────── */

static gchar *
buffer_text(
	LatticeGtkChat *chat
){
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_bounds(chat->buffer, &start, &end);
	return gtk_text_buffer_get_text(chat->buffer, &start, &end, FALSE);
}

/* The cursor as a character offset, as LatticeComposerCompletion counts. */
static gint
cursor_offset(
	LatticeGtkChat *chat
){
	GtkTextIter iter;

	gtk_text_buffer_get_iter_at_mark(chat->buffer, &iter, gtk_text_buffer_get_insert(chat->buffer));
	return gtk_text_iter_get_offset(&iter);
}

/*
 * lattice_gtk_composer_set_text:
 *
 * Replaces the text and puts the cursor at the end, without opening
 * completion.
 */
void
lattice_gtk_composer_set_text(
	LatticeGtkChat *chat,
	const gchar    *text
){
	GtkTextIter end;

	chat->suppress_completion = TRUE;
	gtk_text_buffer_set_text(chat->buffer, text != NULL ? text : "", -1);
	gtk_text_buffer_get_end_iter(chat->buffer, &end);
	gtk_text_buffer_place_cursor(chat->buffer, &end);
	chat->suppress_completion = FALSE;
}

/*
 * lattice_gtk_composer_add_shared:
 *
 * Puts what another app shared after what is being written, and the
 * keyboard there: a word may be missing, and it is not sent by itself.
 */
void
lattice_gtk_composer_add_shared(
	LatticeGtkChat *chat,
	const gchar    *subject,
	const gchar    *text
){
	g_autofree gchar *draft = buffer_text(chat);
	g_autofree gchar *merged = lattice_app_merge_shared_text(draft, subject, text);

	if (strcmp(draft, merged) != 0)
		lattice_gtk_composer_set_text(chat, merged);
	lattice_gtk_composer_type(chat);
}

/* The text, for make gui-smoke; valid until the next call. */
const gchar *
lattice_gtk_composer_peek_text(
	LatticeGtkChat *chat
){
	g_object_set_data_full(G_OBJECT(chat->text), "lattice-peek", buffer_text(chat), g_free);
	return g_object_get_data(G_OBJECT(chat->text), "lattice-peek");
}

/**
 * lattice_gtk_composer_type:
 * @chat: a pane
 *
 * The keyboard goes to the composer because the user asked to write there
 * (a reply, an edit, a completion taken).  On a phone the on-screen
 * keyboard comes up.
 */
void
lattice_gtk_composer_type(
	LatticeGtkChat *chat
){
	gtk_widget_grab_focus(GTK_WIDGET(chat->text));
}

/**
 * lattice_gtk_composer_focus:
 * @chat: a pane
 *
 * The keyboard goes to the composer because nothing else needs it (a room
 * opened, a dialog closed), so one can type at once.  In the touch layout
 * that would slide the on-screen keyboard over half of what was opened:
 * there it only moves on from another field, whose keyboard is up already.
 */
void
lattice_gtk_composer_focus(
	LatticeGtkChat *chat
){
	if (lattice_gtk_is_touch())
	{
		GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(chat->text));
		GtkWidget *focus = root != NULL ? gtk_root_get_focus(root) : NULL;

		if (focus == NULL || !(GTK_IS_TEXT(focus) || GTK_IS_TEXT_VIEW(focus)))
			return;
	}
	lattice_gtk_composer_type(chat);
}

/**
 * lattice_gtk_composer_begin_edit:
 * @chat: a pane whose controller has just started an edit
 * @text: the message's text
 *
 * @text takes the place of what was being written, which comes back when
 * the edit is sent or left.
 */
void
lattice_gtk_composer_begin_edit(
	LatticeGtkChat *chat,
	const gchar    *text
){
	GObject *controller = G_OBJECT(chat->controller);

	/* from one edit to the next: what is there is not a draft */
	if (g_object_get_data(controller, BEFORE_EDIT) == NULL)
		g_object_set_data_full(controller, BEFORE_EDIT, buffer_text(chat), g_free);
	lattice_gtk_composer_set_text(chat, text);
}

/* The edit is over: what was being written before it is back. */
static void
end_edit(
	LatticeGtkChat *chat
){
	g_autofree gchar *before = g_object_steal_data(G_OBJECT(chat->controller), BEFORE_EDIT);

	g_object_set_data(G_OBJECT(chat->controller), EDIT_TEXT, NULL);
	lattice_gtk_composer_set_text(chat, before);
}

/* ── completion ──────────────────────────────────────────────────────── */

static void
completion_hide(
	LatticeGtkChat *chat
){
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->completion_revealer), FALSE);
	chat->completion_active = -1;
}

static gboolean
completion_visible(
	LatticeGtkChat *chat
){
	return gtk_revealer_get_reveal_child(GTK_REVEALER(chat->completion_revealer)) &&
	       chat->completion_items != NULL && g_list_model_get_n_items(chat->completion_items) > 0;
}

/* Highlights row @index (the keyboard's choice, not a selection) and
 * scrolls it into sight.  The rows never have the focus, so the list does
 * not scroll by itself. */
static void
completion_set_active(
	LatticeGtkChat *chat,
	gint            index
){
	GtkWidget *scroller = gtk_widget_get_ancestor(GTK_WIDGET(chat->completion_list), GTK_TYPE_SCROLLED_WINDOW);
	GtkListBoxRow *row;
	graphene_rect_t box;

	row = gtk_list_box_get_row_at_index(chat->completion_list, chat->completion_active);
	if (row != NULL)
		gtk_widget_remove_css_class(GTK_WIDGET(row), "lattice-completion-active");
	chat->completion_active = index;
	row = gtk_list_box_get_row_at_index(chat->completion_list, index);
	if (row == NULL)
		return;
	gtk_widget_add_css_class(GTK_WIDGET(row), "lattice-completion-active");
	/* from where it is seen, not from the list: that leaves out its padding */
	if (scroller != NULL && gtk_widget_compute_bounds(GTK_WIDGET(row), scroller, &box))
	{
		GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));
		gdouble top = gtk_adjustment_get_value(adj) + box.origin.y;

		gtk_adjustment_clamp_page(adj, top, top + box.size.height);
	}
}

/* Inserts candidate @index through lattice_composer_completion_apply(). */
static void
completion_accept(
	LatticeGtkChat *chat,
	gint            index
){
	g_autoptr(LatticeCompletionItem) item = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *result = NULL;
	gint new_cursor;
	GtkTextIter iter;

	if (chat->completion_items == NULL || index < 0)
		return;
	item = g_list_model_get_item(chat->completion_items, (guint)index);
	if (item == NULL)
		return;
	text = buffer_text(chat);
	result = lattice_composer_completion_apply(text, cursor_offset(chat), item, &new_cursor);
	completion_hide(chat);
	if (result == NULL)
		return;
	chat->suppress_completion = TRUE;
	gtk_text_buffer_set_text(chat->buffer, result, -1);
	gtk_text_buffer_get_iter_at_offset(chat->buffer, &iter, new_cursor);
	gtk_text_buffer_place_cursor(chat->buffer, &iter);
	chat->suppress_completion = FALSE;
	lattice_gtk_composer_type(chat);
}

static void
on_completion_activated(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	(void)box;
	completion_accept(user_data, gtk_list_box_row_get_index(row));
}

static GtkWidget *
completion_row(
	LatticeGtkChat        *chat,
	LatticeCompletionItem *item
){
	GtkWidget *box;
	GtkWidget *label;
	GtkWidget *detail;

	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	/* a custom emoji has no glyph to write: its picture, where theirs is */
	if (lattice_completion_item_get_image(item) != NULL)
		gtk_box_append(GTK_BOX(box), lattice_gtk_stickers_thumbnail(chat->backend,
		                                                           lattice_completion_item_get_image(item),
		                                                           COMPLETION_IMAGE_SIZE));
	label = gtk_label_new(lattice_completion_item_get_label(item));
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(box), label);
	if (lattice_completion_item_get_detail(item) != NULL)
	{
		detail = gtk_label_new(lattice_completion_item_get_detail(item));
		gtk_label_set_xalign(GTK_LABEL(detail), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
		gtk_widget_set_hexpand(detail, TRUE);
		gtk_widget_add_css_class(detail, "lattice-completion-detail");
		gtk_box_append(GTK_BOX(box), detail);
	}
	return box;
}

/*
 * completion_update:
 *
 * Asks the library what completes at the cursor and shows it.
 */
static void
completion_update(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	GtkWidget *child;
	guint n;
	guint i;

	if (chat->suppress_completion || chat->controller == NULL)
		return;
	text = buffer_text(chat);
	g_clear_object(&chat->completion_items);
	chat->completion_items = lattice_chat_controller_complete(chat->controller, chat->completion, text,
	                                                          cursor_offset(chat), COMPLETION_ROWS);
	while ((child = gtk_widget_get_first_child(GTK_WIDGET(chat->completion_list))) != NULL)
		gtk_list_box_remove(chat->completion_list, child);
	n = g_list_model_get_n_items(chat->completion_items);
	if (n == 0)
	{
		completion_hide(chat);
		return;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(chat->completion_items, i);

		gtk_list_box_append(chat->completion_list, completion_row(chat, item));
	}
	chat->completion_active = -1;
	completion_set_active(chat, 0);
	/* other candidates: from the top (the new rows have no place yet) */
	gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(
	                             gtk_widget_get_ancestor(GTK_WIDGET(chat->completion_list), GTK_TYPE_SCROLLED_WINDOW))), 0);
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->completion_revealer), TRUE);
}

/*
 * lattice_gtk_composer_completion_smoke:
 *
 * make gui-smoke: how many the list offers, which is chosen, and whether
 * that one can be seen.
 */
void
lattice_gtk_composer_completion_smoke(
	LatticeGtkChat *chat
){
	GtkWidget *scroller = gtk_widget_get_ancestor(GTK_WIDGET(chat->completion_list), GTK_TYPE_SCROLLED_WINDOW);
	GtkListBoxRow *row;
	graphene_rect_t box;
	gboolean seen = FALSE;

	if (!completion_visible(chat))
		return;
	row = gtk_list_box_get_row_at_index(chat->completion_list, chat->completion_active);
	if (row != NULL && scroller != NULL && gtk_widget_compute_bounds(GTK_WIDGET(row), scroller, &box))
		seen = box.size.height > 0 && box.origin.y >= -1 &&
		       box.origin.y + box.size.height <= (gfloat)gtk_widget_get_height(scroller) + 1;
	g_print("gui-smoke: completion: %u offered, %d chosen, %s; scrolled to %.0f\n",
	        g_list_model_get_n_items(chat->completion_items), chat->completion_active, seen ? "in sight" : "out of sight",
	        gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller))));
}

/* ── the reply/edit banner ───────────────────────────────────────────── */

static void
banner_update(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;

	text = (chat->controller != NULL) ? lattice_chat_controller_describe_mode(chat->controller) : NULL;
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->banner_revealer), text != NULL);
	if (text == NULL)
		return;
	gtk_label_set_text(GTK_LABEL(chat->banner_label), text);
	gtk_image_set_from_icon_name(GTK_IMAGE(chat->banner_icon),
	                             lattice_chat_controller_get_editing(chat->controller) != NULL
	                             ? "document-edit-symbolic" : "mail-reply-sender-symbolic");
}

static void
on_mode_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	banner_update(user_data);
}

/*
 * lattice_gtk_composer_cancel:
 *
 * Escape: leaves edit mode (what was written before the edit is back) or
 * reply mode.
 *
 * Returns: %TRUE if there was a mode to leave
 */
gboolean
lattice_gtk_composer_cancel(
	LatticeGtkChat *chat
){
	gboolean editing;

	if (chat->controller == NULL)
		return FALSE;
	editing = lattice_chat_controller_get_editing(chat->controller) != NULL;
	if (!editing && lattice_chat_controller_get_reply_to(chat->controller) == NULL)
		return FALSE;
	lattice_chat_controller_cancel(chat->controller);
	if (editing)
		end_edit(chat);
	return TRUE;
}

static void
on_banner_close(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_composer_cancel(user_data);
}

/* ── attachments ─────────────────────────────────────────────────────── */

static void chips_rebuild(LatticeGtkChat *chat);

/* The files that wait in one conversation, kept with its controller: a pane
 * shows another one's when it opens another room */
typedef struct
{
	GPtrArray  *files;    /* gchar*: local paths */
	GHashTable *sizes;    /* path -> guint64*, found off the UI thread */
	GHashTable *orders;   /* path -> guint: the order they were chosen in */
	gboolean    sending;  /* some are on their way out */
} Strip;

static void
strip_free(
	gpointer data
){
	Strip *strip = data;

	g_ptr_array_unref(strip->files);
	g_hash_table_unref(strip->sizes);
	g_hash_table_unref(strip->orders);
	g_free(strip);
}

static Strip *
strip_of(
	LatticeChatController *controller
){
	Strip *strip = g_object_get_data(G_OBJECT(controller), STRIP);

	if (strip == NULL)
	{
		strip = g_new0(Strip, 1);
		strip->files = g_ptr_array_new_with_free_func(g_free);
		strip->sizes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		strip->orders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		g_object_set_data_full(G_OBJECT(controller), STRIP, strip, strip_free);
	}
	return strip;
}

/* The chips of the open conversation (or none). */
static void
strip_show(
	LatticeGtkChat        *chat,
	LatticeChatController *controller
){
	g_ptr_array_unref(chat->attachments);
	chat->attachments = controller != NULL ? g_ptr_array_ref(strip_of(controller)->files)
	                                       : g_ptr_array_new_with_free_func(g_free);
	if (!chat->widgets_gone)
		chips_rebuild(chat);
}

/* The frame after the one that laid the text out: the cursor in sight. */
static gboolean
on_text_resized(
	GtkWidget     *text,
	GdkFrameClock *clock,
	gpointer       user_data
){
	gint *frames = user_data;

	(void)clock;
	if (++*frames < 2)
		return G_SOURCE_CONTINUE;
	gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(text),
	                                   gtk_text_buffer_get_insert(gtk_text_view_get_buffer(GTK_TEXT_VIEW(text))));
	return G_SOURCE_REMOVE;
}

static gboolean
resize_idle(
	gpointer user_data
){
	GtkWidget *text = user_data;
	GtkAdjustment *adjustment = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(text));

	g_object_set_data(G_OBJECT(text), "lattice-resize", NULL);
	/* set to what it is: that ends the glide to the cursor */
	if (adjustment != NULL)
		gtk_adjustment_set_value(adjustment, gtk_adjustment_get_value(adjustment));
	gtk_widget_queue_resize(text);
	gtk_widget_add_tick_callback(text, on_text_resized, g_new0(gint, 1), g_free);
	return G_SOURCE_REMOVE;
}

/*
 * on_text_height:
 *
 * With a line more (Enter, or a word that wrapped) GtkTextView glides to
 * the cursor, and while it glides it does not look at its new size: the
 * composer grew, its text stayed scrolled half away until the next key.
 * So where it can still grow it does not glide; it is laid out again, and
 * scrolls then if there was no room.
 */
static void
on_text_height(
	GtkAdjustment *adjustment,
	gpointer       user_data
){
	gdouble page = gtk_adjustment_get_page_size(adjustment);

	if (page <= 0.0 || page >= TEXT_MAX_PX || gtk_adjustment_get_upper(adjustment) <= page ||
	    g_object_get_data(G_OBJECT(user_data), "lattice-resize") != NULL)
		return;
	g_object_set_data(G_OBJECT(user_data), "lattice-resize", user_data);
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, resize_idle, g_object_ref(user_data), g_object_unref);
}

/*
 * placeholder_update:
 *
 * With one attachment the text sent with it is its caption (spec v1.10),
 * and the placeholder says so; otherwise "Message <room>".
 */
static void
placeholder_update(
	LatticeGtkChat *chat
){
	if (chat->placeholder == NULL)
		return;
	if (chat->attachments->len == 1)
		gtk_label_set_text(GTK_LABEL(chat->placeholder), "Add a caption\xe2\x80\xa6");
	else
		gtk_label_set_text(GTK_LABEL(chat->placeholder),
		                   chat->room_placeholder != NULL ? chat->room_placeholder : "Message");
}

static void
on_chip_remove(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	guint index;

	chat = user_data;
	index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-index"));
	if (index < chat->attachments->len)
		g_ptr_array_remove_index(chat->attachments, index);
	chips_rebuild(chat);
}

/* whether @path names an image, by its name (no disk read) */
static gboolean
is_image_path(
	const gchar *path
){
	g_autofree gchar *type = g_content_type_guess(path, NULL, 0, NULL);
	g_autofree gchar *mime = type != NULL ? g_content_type_get_mime_type(type) : NULL;

	return mime != NULL && g_str_has_prefix(mime, "image/");
}

static void
on_chip_describe(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-index"));

	if (index < chat->attachments->len)
		lattice_gtk_ai_describe_attachment(chat, g_ptr_array_index(chat->attachments, index));
}

/* One chip per attachment: name, size, remove; an image alone, Describe. */
static void
chips_rebuild(
	LatticeGtkChat *chat
){
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(chat->chips)) != NULL)
		gtk_flow_box_remove(GTK_FLOW_BOX(chat->chips), child);
	for (i = 0; i < chat->attachments->len; i++)
	{
		const gchar *path = g_ptr_array_index(chat->attachments, i);
		g_autofree gchar *name = g_filename_display_basename(path);
		g_autofree gchar *size = NULL;
		g_autofree gchar *label_text = NULL;
		const guint64 *known = chat->controller != NULL ? g_hash_table_lookup(strip_of(chat->controller)->sizes, path)
		                                                : NULL;
		GtkWidget *chip;
		GtkWidget *label;
		GtkWidget *remove;

		/* the size was looked up off the UI thread (attach_checked()) */
		size = (known != NULL) ? lattice_text_format_size(*known) : g_strdup("\xe2\x80\xa6");
		label_text = g_strdup_printf("%s \xc2\xb7 %s", name, size);
		chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
		gtk_widget_add_css_class(chip, "lattice-attachment-chip");
		gtk_box_append(GTK_BOX(chip), gtk_image_new_from_icon_name("text-x-generic-symbolic"));
		label = gtk_label_new(label_text);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
		gtk_box_append(GTK_BOX(chip), label);
		/* the caption of a lone image: AI can suggest one (alt text), when the room allows it */
		if (chat->attachments->len == 1 && is_image_path(path) && chat->backend->app != NULL &&
		    chat->room_id != NULL &&
		    lattice_ai_feature_allowed_in_room(lattice_app_get_ai(chat->backend->app),
		                                       LATTICE_AI_FEATURE_DESCRIBE_IMAGE, chat->room_id))
		{
			GtkWidget *describe = gtk_button_new_with_label("Describe");

			gtk_widget_add_css_class(describe, "flat");
			gtk_widget_set_tooltip_text(describe, "Suggest a caption (alt text) with AI; you edit it before sending");
			g_object_set_data(G_OBJECT(describe), "lattice-index", GUINT_TO_POINTER(i));
			g_signal_connect(describe, "clicked", G_CALLBACK(on_chip_describe), chat);
			gtk_box_append(GTK_BOX(chip), describe);
		}
		remove = gtk_button_new_from_icon_name("window-close-symbolic");
		gtk_widget_add_css_class(remove, "flat");
		gtk_widget_add_css_class(remove, "circular");
		gtk_widget_set_tooltip_text(remove, "Remove");
		g_object_set_data(G_OBJECT(remove), "lattice-index", GUINT_TO_POINTER(i));
		g_signal_connect(remove, "clicked", G_CALLBACK(on_chip_remove), chat);
		gtk_box_append(GTK_BOX(chip), remove);
		gtk_flow_box_append(GTK_FLOW_BOX(chat->chips), chip);
	}
	gtk_widget_set_visible(chat->chips, chat->attachments->len > 0);
	placeholder_update(chat);
}

/* a file on its way into the strip of the conversation it was chosen,
 * pasted or dropped in: checked off the UI thread */
typedef struct
{
	LatticeGtkTarget *target;
	gchar            *path;
} AttachCheck;

/* Several files are copied and looked at all at once, and a small one is
 * ready first: each has a number from when it was chosen. */
static guint
next_order(void)
{
	static guint order;

	return ++order;
}

/* Puts @path among the files that wait, where it was chosen. */
static void
strip_add(
	Strip *strip,
	gchar *path,
	guint  order
){
	guint at = strip->files->len;

	while (at > 0 &&
	       GPOINTER_TO_UINT(g_hash_table_lookup(strip->orders, g_ptr_array_index(strip->files, at - 1))) > order)
		at--;
	g_hash_table_replace(strip->orders, g_strdup(path), GUINT_TO_POINTER(order));
	g_ptr_array_insert(strip->files, (gint)at, path);
}

static void
attach_check_free(
	AttachCheck *check
){
	lattice_gtk_target_free(check->target);
	g_free(check->path);
	g_free(check);
}

static void
on_attach_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachCheck *check = user_data;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GError) error = NULL;
	LatticeGtkChat *chat;
	Strip *strip;
	guint64 *size;

	info = g_file_query_info_finish(G_FILE(source), result, &error);
	if (info == NULL || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
	{
		g_autofree gchar *name = g_filename_display_basename(check->path);
		g_autofree gchar *text = g_strdup_printf("%s is not a file that can be sent", name);

		lattice_gtk_target_toast(check->target, text);
		attach_check_free(check);
		return;
	}
	size = g_new(guint64, 1);
	*size = (guint64)g_file_info_get_size(info);
	strip = strip_of(check->target->controller);
	g_hash_table_replace(strip->sizes, g_strdup(check->path), size);
	strip_add(strip, g_steal_pointer(&check->path), check->target->order);
	chat = lattice_gtk_target_get_pane(check->target);
	if (chat != NULL)
		chips_rebuild(chat);
	else
		lattice_gtk_target_toast(check->target, "The file waits in the room it was attached in");
	attach_check_free(check);
}

/* @path joins @target's strip once it is known to be a regular file (and its
 * size, for the chip), asked of the disk asynchronously */
static void
attach_checked(
	LatticeGtkTarget *target,
	const gchar      *path
){
	g_autoptr(GFile) file = NULL;
	AttachCheck *check;

	if (target->controller == NULL)
		return;
	file = g_file_new_for_path(path);
	check = g_new0(AttachCheck, 1);
	check->target = lattice_gtk_target_copy(target);
	check->target->order = target->order != 0 ? target->order : next_order();
	check->path = g_strdup(path);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
	                        G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL, on_attach_checked, check);
}

static void
on_attach_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkTarget *target = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_gtk_file_fetch_finish(target->backend, result, &error);

	(void)source;
	if (path != NULL)
		attach_checked(target, path);
	else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_gtk_target_toast(target, error->message);
	lattice_gtk_target_free(target);
}

/* Attaches @file, wherever it is; returns FALSE for what is no file to
 * send (a web address dragged out of a browser: that is pasted as text). */
static gboolean
attach_file(
	LatticeGtkTarget *target,
	GFile            *file
){
	g_autofree gchar *path = NULL;
	LatticeGtkTarget *to;

	if (!g_file_has_uri_scheme(file, "content"))
	{
		path = g_file_get_path(file);
		if (path == NULL)
			return FALSE;
	}
	to = lattice_gtk_target_copy(target);
	to->order = next_order();
	lattice_gtk_file_fetch_async(file, on_attach_fetched, to);
	return TRUE;
}

static void
on_files_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkTarget *target = user_data;
	g_autoptr(GListModel) files = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, &error);
	for (i = 0; files != NULL && i < g_list_model_get_n_items(files); i++)
	{
		g_autoptr(GFile) file = g_list_model_get_item(files, i);

		(void)attach_file(target, file);
	}
	lattice_gtk_target_free(target);
}

static void
on_attach_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	g_autoptr(GtkFileDialog) dialog = NULL;

	(void)button;
	if (chat->controller == NULL)
		return;
	dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Attach files");
	gtk_file_dialog_open_multiple(dialog, GTK_WINDOW(chat->backend->window), NULL, on_files_chosen,
	                              lattice_gtk_target_new(chat));
}

#ifdef LATTICE_GTK_IOS
/* A dialog for nothing but pictures and films is the photos of the phone,
 * and there is no question for permission. */
static void
on_photos_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	g_autoptr(GtkFileDialog) dialog = NULL;

	(void)button;
	if (chat->controller == NULL)
		return;
	dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Photos and videos");
	lattice_gtk_file_dialog_photos(dialog, TRUE);
	gtk_file_dialog_open_multiple(dialog, GTK_WINDOW(chat->backend->window), NULL, on_files_chosen,
	                              lattice_gtk_target_new(chat));
}
#endif

/*
 * lattice_gtk_composer_attach_path:
 *
 * Adds @path to the open conversation's attachments once the disk says it is
 * a regular file (asked off the UI thread).
 */
void
lattice_gtk_composer_attach_path(
	LatticeGtkChat *chat,
	const gchar    *path
){
	LatticeGtkTarget *target;

	if (path == NULL || *path == '\0' || chat->controller == NULL)
		return;
	target = lattice_gtk_target_new(chat);
	attach_checked(target, path);
	lattice_gtk_target_free(target);
}

/* a pasted image's pixels, encoded and written on a worker thread; or a
 * file's bytes, written as they are (an animation stays one) */
typedef struct
{
	GBytes *rgba;
	GBytes *file;       /* instead of the pixels */
	LatticeSticker *sticker; /* set by the worker: the file is one */
	gint    width;
	gint    height;
	gsize   stride;
	gchar  *path;    /* set by the worker */
} PasteJob;

static void
paste_job_free(
	gpointer data
){
	PasteJob *job = data;

	g_clear_pointer(&job->rgba, g_bytes_unref);
	g_clear_pointer(&job->file, g_bytes_unref);
	g_clear_object(&job->sticker);
	g_free(job->path);
	g_free(job);
}

static void
paste_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	PasteJob *job = data;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *mimetype = NULL;
	GError *error = NULL;
	gconstpointer bytes;
	gsize size;

	(void)source;
	(void)cancellable;
	if (job->file != NULL)
	{
		/* another program's bytes: by what they are, not what it says */
		if (!lattice_sticker_probe_image_data(g_bytes_get_data(job->file, NULL), g_bytes_get_size(job->file),
		                                      &mimetype, NULL, NULL, &error))
		{
			g_task_return_error(task, error);
			return;
		}
		png = g_bytes_ref(job->file);
	}
	else
	{
		/* a memory texture of the downloaded pixels: safe off the UI thread */
		texture = gdk_memory_texture_new(job->width, job->height, GDK_MEMORY_R8G8B8A8, job->rgba, job->stride);
		png = gdk_texture_save_to_png_bytes(texture);
	}
	if (png == NULL || g_bytes_get_size(png) == 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the pasted image could not be read");
		return;
	}
	dir = lattice_file_make_private_dir("lattice-paste", &error);
	if (dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	now = g_date_time_new_now_local();
	stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
	/* "image/webp" and the others name their own ending */
	name = job->file != NULL ? g_strdup_printf("keyboard-image_%s.%s", stamp, strchr(mimetype, '/') + 1)
	                         : g_strdup_printf("pasted-image_%s.png", stamp);
	job->path = g_build_filename(dir, name, NULL);
	bytes = g_bytes_get_data(png, &size);
	if (!g_file_set_contents_full(job->path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
	{
		lattice_file_wipe_dir(dir);
		g_task_return_error(task, error);
		return;
	}
	if (job->file != NULL)
		job->sticker = lattice_sticker_new_received(job->path, job->file, NULL);
	g_task_return_pointer(task, g_steal_pointer(&dir), g_free);
}

static void
on_pasted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkTarget *target = user_data;
	PasteJob *job = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;
	LatticeGtkChat *chat;
	gchar *dir;

	(void)source;
	dir = g_task_propagate_pointer(G_TASK(result), &error);
	if (dir == NULL)
	{
		lattice_gtk_target_toast(target, error->message);
		lattice_gtk_target_free(target);
		return;
	}
	if (target->backend->window == NULL || target->backend->closing)
	{
		/* the frontend is gone: nothing will send it */
		lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
		g_free(dir);
		lattice_gtk_target_free(target);
		return;
	}
	/* the directory lives as long as the frontend (backend->pasted_dirs):
	 * the pane may close while the upload still reads the file */
	lattice_gtk_keep_pasted_dir(target->backend, dir);
	/* a sticker goes at once, as one from the picker does, while its room
	 * is still the open one; threads take none, so it is attached there */
	chat = job->sticker != NULL ? lattice_gtk_target_get_pane(target) : NULL;
	if (chat != NULL && lattice_chat_controller_get_thread_root(target->controller) == NULL)
		lattice_gtk_stickers_send(chat, job->sticker);
	else
		attach_checked(target, job->path);
	lattice_gtk_target_free(target);
}

/*
 * lattice_gtk_composer_attach_texture:
 *
 * A pasted or dropped image: its pixels copied here, then encoded as PNG
 * and written to a file of its own in a private directory (0700, made by
 * lattice_file_make_private_dir(); the file 0600) on a worker thread, then
 * attached.  The upload reads the file later, and a retry may read it
 * again, so the directory lives as long as the frontend, not the pane it
 * was pasted in (lattice_gtk_keep_pasted_dir()), and is wiped when the
 * frontend closes.
 */
static gboolean
attach_texture(
	LatticeGtkTarget  *target,
	GdkTexture        *texture,
	GError           **error
){
	g_autoptr(GdkTextureDownloader) downloader = NULL;
	g_autoptr(GTask) task = NULL;
	PasteJob *job;

	if (texture == NULL || target->controller == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the pasted image could not be read");
		return FALSE;
	}
	job = g_new0(PasteJob, 1);
	job->width = gdk_texture_get_width(texture);
	job->height = gdk_texture_get_height(texture);
	downloader = gdk_texture_downloader_new(texture);
	gdk_texture_downloader_set_format(downloader, GDK_MEMORY_R8G8B8A8);
	job->rgba = gdk_texture_downloader_download_bytes(downloader, &job->stride);
	task = g_task_new(NULL, NULL, on_pasted, lattice_gtk_target_copy(target));
	g_task_set_task_data(task, job, paste_job_free);
	g_task_run_in_thread(task, paste_thread);
	return TRUE;
}

gboolean
lattice_gtk_composer_attach_texture(
	LatticeGtkChat  *chat,
	GdkTexture      *texture,
	GError         **error
){
	LatticeGtkTarget *target = lattice_gtk_target_new(chat);
	gboolean ok = attach_texture(target, texture, error);

	lattice_gtk_target_free(target);
	return ok;
}

/*
 * lattice_gtk_composer_take_image:
 *
 * An image file's bytes from another program (an Android keyboard): kept
 * as they are, written like a pasted image.  A sticker (see
 * lattice_sticker_new_received()) is sent, anything else is attached; what
 * is no PNG, JPEG, GIF or WebP is refused with a toast.
 */
void
lattice_gtk_composer_take_image(
	LatticeGtkChat *chat,
	GBytes         *bytes
){
	g_autoptr(GTask) task = NULL;
	PasteJob *job;

	if (chat->controller == NULL)
		return;
	job = g_new0(PasteJob, 1);
	job->file = g_bytes_ref(bytes);
	task = g_task_new(NULL, NULL, on_pasted, lattice_gtk_target_new(chat));
	g_task_set_task_data(task, job, paste_job_free);
	g_task_run_in_thread(task, paste_thread);
}

#ifdef __ANDROID__
static void
on_keyboard_image(
	GtkWidget    *widget,
	GBytes       *bytes,
	const gchar  *mimetype,
	const GError *error,
	gpointer      user_data
){
	LatticeGtkChat *chat = user_data;

	(void)widget;
	(void)mimetype;
	if (bytes != NULL)
		lattice_gtk_composer_take_image(chat, bytes);
	else
	{
		g_autofree gchar *text = g_strdup_printf("The keyboard's image could not be read: %s", error->message);

		lattice_gtk_toast(chat->backend, text);
	}
}
#endif

/* Attaches the files of a file list (each fetched and checked off the UI
 * thread); returns how many were files. */
static guint
attach_files(
	LatticeGtkTarget *target,
	GSList           *files
){
	GSList *l;
	guint n = 0;

	for (l = files; l != NULL; l = l->next)
		if (attach_file(target, G_FILE(l->data)))
			n++;
	return n;
}

/*
 * Clipboard reads finish after the paste started, and by then the pane may
 * have closed or show another room: each read holds the conversation it was
 * pasted in, never the bare pane.
 *
 * A paste that turned out to be no file and no image: the text, as GTK
 * would have pasted it (dropped when the room was left: the clipboard
 * still has it).
 */
static void
on_paste_text(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *text = NULL;
	LatticeGtkTarget *target = user_data;
	LatticeGtkChat *chat;

	text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);
	chat = lattice_gtk_target_get_pane(target);
	if (text != NULL && chat != NULL)
		gtk_text_buffer_insert_at_cursor(chat->buffer, text, -1);
	lattice_gtk_target_free(target);
}

static void
on_paste_files(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkTarget *target = user_data;
	const GValue *value;

	value = gdk_clipboard_read_value_finish(GDK_CLIPBOARD(source), result, NULL);
	/* links (a browser's "Copy link" offers a URI list too) paste as
	 * text; the text read takes the target over */
	if (value == NULL || attach_files(target, g_value_get_boxed(value)) == 0)
		gdk_clipboard_read_text_async(GDK_CLIPBOARD(source), NULL, on_paste_text, target);
	else
		lattice_gtk_target_free(target);
}

static void
on_paste_texture(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GError) error = NULL;
	LatticeGtkTarget *target = user_data;

	texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result, &error);
	if (texture == NULL || !attach_texture(target, texture, &error))
		lattice_gtk_target_toast(target, error != NULL ? error->message : "the pasted image could not be read");
	lattice_gtk_target_free(target);
}

/*
 * on_paste_clipboard:
 *
 * Ctrl+V (and the context menu's Paste).  What the clipboard offers
 * decides, in this order:
 *   1. a file list (text/uri-list: a file manager's Copy): the files are
 *      attached; a list without local files (a copied link) is text;
 *   2. an image with no plain text beside it (a screenshot, a browser's
 *      "Copy Image"): attached as a PNG (an office suite's copied text
 *      also offers a picture of itself, and that is text);
 *   3. anything else: GTK pastes the text.
 */
static void
on_paste_clipboard(
	GtkTextView *view,
	gpointer     user_data
){
	LatticeGtkChat *chat = user_data;
	GdkClipboard *clipboard;
	GdkContentFormats *offered;
	g_autoptr(GdkContentFormats) formats = NULL;
	gboolean text;

	if (chat->controller == NULL)
		return;
	clipboard = gtk_widget_get_clipboard(GTK_WIDGET(view));
	offered = gdk_clipboard_get_formats(clipboard);
	formats = gdk_content_formats_union_deserialize_gtypes(gdk_content_formats_ref(offered));
	text = gdk_content_formats_contain_mime_type(offered, "text/plain") ||
	       gdk_content_formats_contain_mime_type(offered, "text/plain;charset=utf-8") ||
	       gdk_content_formats_contain_gtype(offered, G_TYPE_STRING);
	if (gdk_content_formats_contain_mime_type(offered, "text/uri-list") &&
	    gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST))
	{
		g_signal_stop_emission_by_name(view, "paste-clipboard");
		gdk_clipboard_read_value_async(clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL, on_paste_files,
		                               lattice_gtk_target_new(chat));
		return;
	}
	if (!text && gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE))
	{
		g_signal_stop_emission_by_name(view, "paste-clipboard");
		gdk_clipboard_read_texture_async(clipboard, NULL, on_paste_texture, lattice_gtk_target_new(chat));
	}
}

/* Files or an image dropped on the conversation. */
static gboolean
on_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;
	g_autoptr(GError) error = NULL;

	(void)target;
	(void)x;
	(void)y;
	if (chat->controller == NULL)
		return FALSE;
	if (G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST))
	{
		LatticeGtkTarget *dropped = lattice_gtk_target_new(chat);
		guint n = attach_files(dropped, g_value_get_boxed(value));

		lattice_gtk_target_free(dropped);
		return n > 0;
	}
	if (G_VALUE_HOLDS(value, GDK_TYPE_TEXTURE))
	{
		if (lattice_gtk_composer_attach_texture(chat, g_value_get_object(value), &error))
			return TRUE;
		lattice_gtk_toast(chat->backend, error->message);
	}
	return FALSE;
}

/*
 * lattice_gtk_composer_add_drop_target:
 *
 * Files (a file list) and images (a texture) dropped on @widget become
 * attachments.
 */
void
lattice_gtk_composer_add_drop_target(
	LatticeGtkChat *chat,
	GtkWidget      *widget
){
	GtkDropTarget *target;
	GType types[2];

	types[0] = GDK_TYPE_FILE_LIST;
	types[1] = GDK_TYPE_TEXTURE;
	target = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY);
	gtk_drop_target_set_gtypes(target, types, G_N_ELEMENTS(types));
	g_signal_connect(target, "drop", G_CALLBACK(on_drop), chat);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(target));
}

/* ── sending ─────────────────────────────────────────────────────────── */

/* the composer's text as a message (after any attachments) */
static void
send_text(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *feedback = NULL;
	g_autoptr(GError) error = NULL;
	gboolean blank;
	const gchar *p;

	text = buffer_text(chat);
	blank = TRUE;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (!g_unichar_isspace(g_utf8_get_char(p)))
			blank = FALSE;
	}
	if (blank)
		return;
	completion_hide(chat);
	if (!lattice_chat_controller_send_text(chat->controller, text, &feedback, &error))
	{
		/* the text stays in the composer; "Send anyway" sends it again */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_gtk_unverified_confirm(chat, error->message, lattice_gtk_composer_send);
		else
			lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	/* an edit went: what was written before it is back */
	if (lattice_chat_controller_get_editing(chat->controller) == NULL)
		end_edit(chat);
	else
		lattice_gtk_composer_set_text(chat, "");
	lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
	if (feedback != NULL)
		lattice_gtk_toast(chat->backend, feedback);
}

/* ── send later ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget *target;
	GDateTime        *at;
	gchar            *text;    /* what the question was about */
} Later;

static void
later_free(
	gpointer data
){
	Later *later = data;

	lattice_gtk_target_free(later->target);
	g_date_time_unref(later->at);
	g_free(later->text);
	g_free(later);
}

static void schedule_at(LatticeGtkChat *chat, GDateTime *at);

/* "Send anyway": the text that was asked about, while it is still there. */
static void
schedule_again(
	gpointer data
){
	Later *later = data;
	LatticeGtkChat *chat = lattice_gtk_target_get_pane(later->target);
	g_autofree gchar *text = chat != NULL ? buffer_text(chat) : NULL;

	if (text == NULL || strcmp(g_strstrip(text), later->text) != 0)
		lattice_gtk_target_toast(later->target, "Not scheduled: the message is another one now");
	else
		schedule_at(chat, later->at);
}

/*
 * schedule_at:
 *
 * The composer's text, sent later at @at: prepared like a typed message
 * by liblattice (lattice_chat_controller_schedule_text()), kept on the
 * homeserver or by lattice.  The composer empties as after a send.
 */
static void
schedule_at(
	LatticeGtkChat *chat,
	GDateTime      *at
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *text = buffer_text(chat);
	g_autofree gchar *when = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;

	if (*g_strstrip(text) == '\0')
	{
		lattice_gtk_toast(chat->backend, "Write the message first, then choose when to send it");
		return;
	}
	completion_hide(chat);
	if (!lattice_chat_controller_schedule_text(chat->controller, text, g_date_time_to_unix(at) * 1000, &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			Later *later = g_new0(Later, 1);

			later->target = lattice_gtk_target_new(chat);
			later->at = g_date_time_ref(at);
			later->text = g_strdup(text);
			lattice_gtk_unverified_ask(later->target, error->message, schedule_again, later, later_free);
			return;
		}
		lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	lattice_gtk_composer_set_text(chat, "");
	lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
	when = lattice_when_describe(at, now);
	line = g_strdup_printf("Scheduled for %s", when);
	lattice_gtk_toast(chat->backend, line);
}

/* A preset of the Send later menu: its "when" is on the button. */
static void
on_later_preset(
	GtkButton      *button,
	LatticeGtkChat *chat
){
	const gchar *spec = g_object_get_data(G_OBJECT(button), "lattice-when");
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autoptr(GError) error = NULL;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	if (!lattice_when_parse(spec, now, &at, NULL, &error))
	{
		lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	schedule_at(chat, at);
}

/* The Send later menu's own time: "18:30", "fri 9:00", "2026-12-24 18:00". */
static void
on_later_custom(
	GtkEntry       *entry,
	LatticeGtkChat *chat
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *rest = NULL;
	g_autoptr(GError) error = NULL;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(entry), GTK_TYPE_POPOVER);

	if (!lattice_when_parse(gtk_editable_get_text(GTK_EDITABLE(entry)), now, &at, &rest, &error) ||
	    (rest != NULL && *rest != '\0'))
	{
		lattice_gtk_toast(chat->backend, error != NULL ? error->message
		                                               : "just the time here: the message is in the composer");
		return;
	}
	gtk_editable_set_text(GTK_EDITABLE(entry), "");
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	schedule_at(chat, at);
}

/* "Scheduled (N)": M-x scheduled-messages, as the keys run it. */
static void
on_scheduled_clicked(
	GtkButton      *button,
	LatticeGtkChat *chat
){
	(void)button;
	if (chat->backend->commands != NULL)
		lattice_gtk_run_command(chat->backend, "scheduled-messages");
}

/* The account's scheduled list changed: the button says how many.  On a
 * phone only the number, beside the clock of the Send later menu: with
 * the word, Send was off the screen. */
static void
on_scheduled_changed(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	GtkWidget *button = user_data;
	guint n = g_list_model_get_n_items(list);
	gboolean narrow = g_object_get_data(G_OBJECT(button), "lattice-narrow") != NULL;
	g_autofree gchar *label = g_strdup_printf(narrow ? "%u" : "Scheduled (%u)", n);

	(void)position;
	(void)removed;
	(void)added;
	gtk_button_set_label(GTK_BUTTON(button), label);
	gtk_widget_set_visible(button, n > 0);
}

/**
 * lattice_gtk_composer_follow_scheduled:
 * @chat: a pane
 *
 * Points the "Scheduled (N)" button at the active account's list (after
 * a sign-in or an account switch; the pane calls it when a room opens).
 */
void
lattice_gtk_composer_follow_scheduled(
	LatticeGtkChat *chat
){
	GListModel *list;
	GListModel *old;

	if (chat->scheduled_button == NULL)
		return;
	list = lattice_app_get_scheduled_messages(chat->backend->app);
	old = g_object_get_data(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list");
	if (list == old)
		return;
	/* the button holds the list it follows; both go with the button */
	if (old != NULL)
		g_signal_handlers_disconnect_by_func(old, on_scheduled_changed, chat->scheduled_button);
	if (list != NULL)
		g_object_set_data_full(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list", g_object_ref(list),
		                       g_object_unref);
	else
		g_object_set_data(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list", NULL);
	gtk_widget_set_visible(chat->scheduled_button, FALSE);
	if (list == NULL)
		return;
	g_signal_connect_object(list, "items-changed", G_CALLBACK(on_scheduled_changed), chat->scheduled_button, 0);
	on_scheduled_changed(list, 0, 0, 0, chat->scheduled_button);
}

/*
 * later_menu_button:
 *
 * The menu beside Send: in 30 minutes, in an hour, tomorrow at 9:00,
 * Monday at 9:00, or a time typed in (lattice_when_parse()).
 */
static GtkWidget *
later_menu_button(
	LatticeGtkChat *chat
){
	static const gchar *const presets[][2] = {
		{ "In 30 minutes", "30m" },
		{ "In an hour", "1h" },
		{ "Tomorrow at 9:00", "tomorrow 9:00" },
		{ "Monday at 9:00", "mon 9:00" },
	};
	GtkWidget *menu = gtk_menu_button_new();
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *title = gtk_label_new("Send later");
	GtkWidget *entry = gtk_entry_new();
	guint i;

	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "alarm-symbolic");
	gtk_widget_set_tooltip_text(menu, "Send later");
	gtk_widget_add_css_class(menu, "lattice-send-later");
	gtk_widget_add_css_class(menu, "flat");
	gtk_widget_set_valign(menu, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(menu, 6);
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(menu), GTK_ARROW_UP);
	gtk_widget_add_css_class(title, "heading");
	gtk_widget_set_halign(title, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(box), title);
	for (i = 0; i < G_N_ELEMENTS(presets); i++)
	{
		GtkWidget *b = gtk_button_new_with_label(presets[i][0]);

		gtk_widget_add_css_class(b, "flat");
		gtk_widget_set_halign(gtk_button_get_child(GTK_BUTTON(b)), GTK_ALIGN_START);
		g_object_set_data(G_OBJECT(b), "lattice-when", (gpointer)presets[i][1]);
		g_signal_connect(b, "clicked", G_CALLBACK(on_later_preset), chat);
		gtk_box_append(GTK_BOX(box), b);
	}
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Or: 18:30, fri 9:00, 2026-12-24 18:00");
	g_signal_connect(entry, "activate", G_CALLBACK(on_later_custom), chat);
	gtk_box_append(GTK_BOX(box), entry);
	gtk_popover_set_child(GTK_POPOVER(popover), lattice_gtk_touch_menu_child(chat->backend->window, box));
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
	return menu;
}

/*
 * AttachSend:
 * The attachments on their way out, one after another: liblattice looks
 * at each file on a worker thread, so the composer waits for each answer
 * here instead of on the disk.  They go to the conversation Send was
 * pressed in, whatever the pane shows meanwhile.
 */
typedef struct
{
	LatticeGtkTarget *target;
	GPtrArray        *paths;    /* gchar*, the files when Send was pressed */
	guint             next;     /* the file being sent */
	gchar            *text;     /* what was written when Send was pressed */
	gboolean          single;   /* one file: the text is its caption */
	gboolean          caption;  /* and there is one */
} AttachSend;

static void
attach_send_free(
	AttachSend *send
){
	lattice_gtk_target_free(send->target);
	g_ptr_array_unref(send->paths);
	g_free(send->text);
	g_free(send);
}

static void on_attachment_sent(GObject *source, GAsyncResult *result, gpointer user_data);

static void
attach_send_next(
	AttachSend *send
){
	lattice_chat_controller_send_attachment_async(send->target->controller, g_ptr_array_index(send->paths, send->next),
	                                              send->caption ? send->text : NULL, NULL, on_attachment_sent, send);
}

/* The files are out: the text that went with them (one file's caption) or
 * goes after them.  Only what was written when Send was pressed: anything
 * typed since is the next message and stays. */
static void
attach_send_text(
	AttachSend *send
){
	LatticeGtkBackend *self = send->target->backend;
	LatticeChatController *controller = send->target->controller;
	LatticeGtkChat *chat = lattice_gtk_target_get_pane(send->target);
	const gchar *room_id = lattice_chat_controller_get_room_id(controller);
	g_autofree gchar *now = chat != NULL ? buffer_text(chat) : NULL;

	if (send->single && !send->caption)
		return;
	if (chat != NULL)
	{
		if (strcmp(now, send->text) != 0)
		{
			if (!send->single && send->text[0] != '\0')
				lattice_gtk_toast(self, "The files are sent; the text was changed meanwhile and is still here");
			return;
		}
		if (!send->single)
		{
			send_text(chat);
			return;
		}
		completion_hide(chat);
		lattice_gtk_composer_set_text(chat, "");
		lattice_app_set_typing(self->app, room_id, FALSE);
		return;
	}
	/* another room is open: a caption went, so it is no draft any more; the
	 * text after several files waits there as the draft it is */
	if (send->single && self->app != NULL)
	{
		if (g_strcmp0(g_object_get_data(G_OBJECT(controller), KEPT_TEXT), send->text) == 0)
			g_object_set_data(G_OBJECT(controller), KEPT_TEXT, NULL);
		if (lattice_chat_controller_get_thread_root(controller) == NULL &&
		    g_strcmp0(lattice_chat_controller_get_draft(controller, lattice_app_get_drafts(self->app)), send->text) == 0)
		{
			(void)lattice_chat_controller_keep_draft(controller, lattice_app_get_drafts(self->app), NULL, NULL);
			lattice_draft_store_save_in_background(lattice_app_get_drafts(self->app));
		}
	}
	else if (send->text[0] != '\0')
		lattice_gtk_target_toast(send->target, "The files are sent; the text waits in their room");
}

static void
on_attachment_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachSend *send = user_data;
	LatticeGtkTarget *target = send->target;
	Strip *strip = strip_of(target->controller);
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;
	guint at;
	gboolean ok;

	ok = lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error);
	/* what went leaves the strip; what did not stays, to try again, and so
	 * does what was attached meanwhile */
	if (ok && g_ptr_array_find_with_equal_func(strip->files, g_ptr_array_index(send->paths, send->next), g_str_equal,
	                                           &at))
		g_ptr_array_remove_index(strip->files, at);
	send->next++;
	if (ok && send->next < send->paths->len && lattice_gtk_target_check(target))
	{
		attach_send_next(send);
		return;
	}
	strip->sending = FALSE;
	chat = lattice_gtk_target_get_pane(target);
	if (chat != NULL)
		chips_rebuild(chat);
	if (ok && send->next >= send->paths->len)
		attach_send_text(send);
	else if (!ok && chat != NULL && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		/* unverified sessions: what is left is kept; ask first */
		lattice_gtk_unverified_confirm(chat, error->message, lattice_gtk_composer_send);
	else if (!ok)
	{
		g_autofree gchar *text = chat != NULL ? g_strdup(error->message)
		                                      : g_strdup_printf("Files wait in the room they were sent in: %s",
		                                                        error->message);

		lattice_gtk_target_toast(target, text);
	}
	attach_send_free(send);
}

/*
 * send_now:
 *
 * Queues the attachments (each looked at off the UI thread), then hands
 * the text to the controller.  The text is cleared only when the
 * controller consumed it.
 */
static void
send_now(
	LatticeGtkChat *chat
){
	AttachSend *send;
	Strip *strip;
	const gchar *p;
	guint i;

	if (chat->controller == NULL)
		return;
	strip = strip_of(chat->controller);
	if (strip->sending)
	{
		lattice_gtk_toast(chat->backend, "The files before this are still being read");
		return;
	}
	if (strip->files->len == 0)
	{
		send_text(chat);
		return;
	}
	/*
	 * One attachment: what was typed is its caption (spec v1.10), one
	 * event, unless it is a command or an edit.  Several: each file on its
	 * own, then the text as a message.
	 */
	send = g_new0(AttachSend, 1);
	send->target = lattice_gtk_target_new(chat);
	send->paths = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < strip->files->len; i++)
		g_ptr_array_add(send->paths, g_strdup(g_ptr_array_index(strip->files, i)));
	send->text = buffer_text(chat);
	send->single = strip->files->len == 1 && send->text[0] != '/' &&
	               lattice_chat_controller_get_editing(chat->controller) == NULL;
	for (p = send->text; send->single && !send->caption && *p != '\0'; p = g_utf8_next_char(p))
		send->caption = !g_unichar_isspace(g_utf8_get_char(p));
	strip->sending = TRUE;
	attach_send_next(send);
}

/*
 * lattice_gtk_composer_send:
 *
 * What the Send button does (also "Send anyway" after the unverified
 * session dialog).
 */
void
lattice_gtk_composer_send(
	LatticeGtkChat *chat
){
	send_now(chat);
}

static void
on_send_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	send_now(user_data);
	lattice_gtk_composer_focus(user_data);
}

/* ── emoji and stickers ──────────────────────────────────────────────── */

static void
on_emoji_insert(
	GtkEmojiChooser *chooser,
	const gchar     *text,
	gpointer         user_data
){
	LatticeGtkChat *chat;

	(void)chooser;
	chat = user_data;
	gtk_text_buffer_insert_at_cursor(chat->buffer, text, -1);
	lattice_gtk_composer_focus(chat);
}

static void
on_custom_emoji_insert(
	LatticeGtkChat *chat,
	GtkWidget      *chooser,
	LatticeSticker *emoji
){
	g_autofree gchar *text = g_strdup_printf(":%s: ", lattice_sticker_get_shortcode(emoji));

	(void)chooser;
	gtk_text_buffer_insert_at_cursor(chat->buffer, text, -1);
	lattice_gtk_composer_focus(chat);
}

/* The emoji button's popover, made when it is first asked for: GTK fills
 * it with every emoji there is, which held up the window's start. */
static void
create_emoji_chooser(
	GtkMenuButton *button,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;
	GtkWidget *chooser;

	if (gtk_menu_button_get_popover(button) != NULL)
		return;
	chooser = gtk_emoji_chooser_new();
	lattice_gtk_touch_browse_first(chooser);
	g_signal_connect(chooser, "emoji-picked", G_CALLBACK(on_emoji_insert), chat);
	lattice_gtk_emoji_extend_chooser(chat, chooser, on_custom_emoji_insert);
	gtk_menu_button_set_popover(button, chooser);
}

/* the sticker button: the picker, in the window (lattice-gtk-stickers.c) */
static void
on_sticker_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_stickers_open(user_data);
}

/* ── the external editor (composer.editor, Ctrl+G) ───────────────────── */

/*
 * EditorJob: the editor may run for minutes, and the pane may close or show
 * another room meanwhile.  The job holds the conversation, so the text comes
 * back to it wherever it is open then, or is kept with it.
 */
typedef struct
{
	LatticeGtkTarget *target;
	gchar            *before;  /* what the editor was given */
} EditorJob;

static void
editor_job_free(
	EditorJob *job
){
	lattice_gtk_target_free(job->target);
	g_free(job->before);
	g_free(job);
}

static gboolean keep_text(LatticeGtkBackend *self, LatticeChatController *controller, const gchar *text);

static void
on_editor_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	EditorJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	LatticeGtkTarget *target = job->target;
	LatticeGtkChat *chat;

	(void)source;
	text = lattice_editor_edit_finish(result, &error);
	chat = lattice_gtk_target_get_pane(target);
	if (text == NULL)
		lattice_gtk_target_toast(target, error->message);
	else if (chat != NULL)
	{
		g_autofree gchar *now = buffer_text(chat);
		/* left and opened again, and written in meanwhile: both are kept */
		g_autofree gchar *both = *now != '\0' && strcmp(now, job->before) != 0 ? g_strconcat(text, "\n", now, NULL)
		                                                                       : g_strdup(text);

		lattice_gtk_composer_set_text(chat, both);
	}
	else if (target->backend->app != NULL && target->backend->window != NULL)
	{
		/* the pane closed, or the user moved on: the text is not lost, it
		 * becomes the room's draft (or the edit it is) */
		if (lattice_chat_controller_get_editing(target->controller) != NULL)
			g_object_set_data_full(G_OBJECT(target->controller), EDIT_TEXT, g_strdup(text), g_free);
		else if (keep_text(target->backend, target->controller, text))
			lattice_gtk_target_toast(target, "The edited text was kept as that room's draft");
	}
	if (chat != NULL)
		gtk_widget_set_sensitive(GTK_WIDGET(chat->text), TRUE);
	editor_job_free(job);
}

/* Ctrl+G (vim) or C-c ' (doom, emacs): the draft goes to the external
 * editor and comes back. */
static void
edit_externally(
	LatticeGtkChat *chat
){
	EditorJob *job;

	/* one place at a time to write it in */
	if (chat->controller == NULL || !gtk_widget_get_sensitive(GTK_WIDGET(chat->text)))
		return;
	job = g_new0(EditorJob, 1);
	job->target = lattice_gtk_target_new(chat);
	job->before = buffer_text(chat);
	gtk_widget_set_sensitive(GTK_WIDGET(chat->text), FALSE);
	lattice_editor_edit_async(lattice_app_get_config(chat->backend->app), job->before, NULL, on_editor_done, job);
}

/**
 * lattice_gtk_composer_edit_externally:
 * @chat: the conversation
 *
 * The draft in the external editor (the edit-in-editor command).
 */
void
lattice_gtk_composer_edit_externally(
	LatticeGtkChat *chat
){
	edit_externally(chat);
}

/* ── the text view, spell-checked where libspelling is available ─────── */

#ifdef LATTICE_HAVE_LIBSPELLING
static void
on_spellcheck_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;

	if (chat->spelling != NULL)
		spelling_text_buffer_adapter_set_enabled(SPELLING_TEXT_BUFFER_ADAPTER(chat->spelling),
		                                         lattice_config_get_boolean(config, "composer.spellcheck"));
}
#endif

#ifdef LATTICE_HAVE_LIBSPELLING
/* The dictionaries take a tenth of a second to open: with the first room
 * on show, not before the window is. */
static void
on_view_map(
	GtkWidget *view,
	gpointer   user_data
){
	SpellingTextBufferAdapter *adapter = SPELLING_TEXT_BUFFER_ADAPTER(user_data);

	g_signal_handlers_disconnect_by_func(view, on_view_map, user_data);
	spelling_text_buffer_adapter_set_checker(adapter, spelling_checker_get_default());
}
#endif

/*
 * composer_view:
 *
 * The composer's text view.  With libspelling (SPELL=1, GTK_SPELLING) it
 * is a GtkSourceView on a GtkSourceBuffer (no highlighting, no style
 * scheme, so it looks like a plain text view) with libspelling's adapter:
 * misspelled words underlined, suggestions and "add to dictionary" in
 * the context menu, on while composer.spellcheck is.
 */
static GtkTextView *
composer_view(
	LatticeGtkChat *chat
){
#ifdef LATTICE_HAVE_LIBSPELLING
	GtkSourceBuffer *source;
	GtkWidget *view;
	SpellingTextBufferAdapter *adapter;
	LatticeConfig *config = lattice_app_get_config(chat->backend->app);

	source = gtk_source_buffer_new(NULL);
	gtk_source_buffer_set_highlight_syntax(source, FALSE);
	gtk_source_buffer_set_highlight_matching_brackets(source, FALSE);
	gtk_source_buffer_set_style_scheme(source, NULL);
	view = gtk_source_view_new_with_buffer(source);
	adapter = spelling_text_buffer_adapter_new(source, NULL);
	g_signal_connect_object(view, "map", G_CALLBACK(on_view_map), adapter, 0);
	g_object_unref(source);
	gtk_text_view_set_extra_menu(GTK_TEXT_VIEW(view), spelling_text_buffer_adapter_get_menu_model(adapter));
	gtk_widget_insert_action_group(view, "spelling", G_ACTION_GROUP(adapter));
	spelling_text_buffer_adapter_set_enabled(adapter, lattice_config_get_boolean(config, "composer.spellcheck"));
	g_clear_object(&chat->spelling);
	chat->spelling = G_OBJECT(adapter);
	/* disconnected in lattice_gtk_chat_free() */
	chat->spelling_id = g_signal_connect(config, "changed::composer.spellcheck", G_CALLBACK(on_spellcheck_option),
	                                     chat);
	return GTK_TEXT_VIEW(view);
#else
	(void)chat;
	return GTK_TEXT_VIEW(gtk_text_view_new());
#endif
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* What an input method is composing, before it is text. */
static void
on_preedit_changed(
	GtkTextView *view,
	const gchar *preedit,
	gpointer     user_data
){
	LatticeGtkChat *chat = user_data;

	(void)view;
	chat->composing = preedit != NULL && *preedit != '\0';
}

static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkChat *chat;
	gboolean shift;
	gboolean ctrl;
	gboolean send_on_enter;

	(void)controller;
	(void)keycode;
	chat = user_data;
	shift = (state & GDK_SHIFT_MASK) != 0;
	ctrl = (state & GDK_CONTROL_MASK) != 0;

	/* an input method has every key while it composes: its Return takes the
	 * word and its arrows choose one; they are not ours to send with.  An
	 * on-screen keyboard composes all the time, and its Return is a Return */
	if (chat->composing && !lattice_gtk_touch_keyboard_up(chat->backend))
		return FALSE;

	/* the completion list has the keys while it shows */
	if (completion_visible(chat))
	{
		guint n = g_list_model_get_n_items(chat->completion_items);

		switch (keyval)
		{
		case GDK_KEY_Up:
			completion_set_active(chat, chat->completion_active <= 0 ? (gint)n - 1 : chat->completion_active - 1);
			return TRUE;
		case GDK_KEY_Down:
			completion_set_active(chat, (chat->completion_active + 1) % (gint)n);
			return TRUE;
		case GDK_KEY_Tab:
		case GDK_KEY_Return:
		case GDK_KEY_KP_Enter:
			if (!shift)
			{
				completion_accept(chat, MAX(chat->completion_active, 0));
				return TRUE;
			}
			break;
		case GDK_KEY_Escape:
			completion_hide(chat);
			return TRUE;
		default:
			break;
		}
	}

	/* C-g is keyboard-quit in doom and emacs (C-c ' edits there) */
	if (ctrl && (keyval == GDK_KEY_g || keyval == GDK_KEY_G) &&
	    lattice_keymap_get_profile(chat->backend->keymap) == LATTICE_KEYMAP_PROFILE_VIM)
	{
		edit_externally(chat);
		return TRUE;
	}
	/* an emoji shown as a picture goes whole; Ctrl deletes a word as ever */
	if (!ctrl && (keyval == GDK_KEY_BackSpace || keyval == GDK_KEY_Delete || keyval == GDK_KEY_KP_Delete) &&
	    lattice_gtk_composer_emoji_delete(chat, keyval != GDK_KEY_BackSpace))
		return TRUE;
	switch (keyval)
	{
	case GDK_KEY_Return:
	case GDK_KEY_KP_Enter:
		send_on_enter = lattice_config_get_boolean(lattice_app_get_config(chat->backend->app),
		                                           lattice_gtk_touch_keyboard_up(chat->backend)
		                                           ? "composer.touch_enter_sends" : "composer.send_on_enter");
		if ((send_on_enter && !shift && !ctrl) || (!send_on_enter && ctrl))
		{
			send_now(chat);
			return TRUE;
		}
		return FALSE;
	case GDK_KEY_Escape:
		return lattice_gtk_composer_cancel(chat);
	case GDK_KEY_Up:
		if (gtk_text_buffer_get_char_count(chat->buffer) == 0 && chat->controller != NULL)
		{
			g_autofree gchar *text = NULL;

			if (lattice_chat_controller_start_edit_last(chat->controller, &text))
			{
				lattice_gtk_composer_begin_edit(chat, text);
				return TRUE;
			}
		}
		return FALSE;
	default:
		return FALSE;
	}
}

/*
 * retag_pills:
 *
 * Every `@user:server` and `#alias:server` the library will send as a
 * pill (lattice_markdown_next_mention()) is drawn as one while typing:
 * a tinted, bold "lattice-pill" tag over the id.
 */
static void
retag_pills(
	LatticeGtkChat *chat
){
	GtkTextTag *tag;
	GtkTextIter start;
	GtkTextIter end;
	g_autofree gchar *text = NULL;
	gsize from = 0;
	gsize s;
	gsize e;

	tag = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(chat->buffer), "lattice-pill");
	if (tag == NULL)
		tag = gtk_text_buffer_create_tag(chat->buffer, "lattice-pill", "background", "rgba(53,132,228,0.22)",
		                                 "weight", PANGO_WEIGHT_BOLD, NULL);
	gtk_text_buffer_get_bounds(chat->buffer, &start, &end);
	gtk_text_buffer_remove_tag(chat->buffer, tag, &start, &end);
	text = gtk_text_buffer_get_text(chat->buffer, &start, &end, FALSE);
	while (lattice_markdown_next_mention(text, from, &s, &e))
	{
		gtk_text_buffer_get_iter_at_offset(chat->buffer, &start, (gint)g_utf8_pointer_to_offset(text, text + s));
		gtk_text_buffer_get_iter_at_offset(chat->buffer, &end, (gint)g_utf8_pointer_to_offset(text, text + e));
		gtk_text_buffer_apply_tag(chat->buffer, tag, &start, &end);
		from = e;
	}
}

static void
on_buffer_changed(
	GtkTextBuffer *buffer,
	gpointer       user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	if (chat->widgets_gone)
		return;
	retag_pills(chat);
	lattice_gtk_composer_emoji_update(chat);
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(buffer) == 0);
	completion_update(chat);
	/* typing notifications: debounced and gated by the library */
	if (chat->composer_bound && !chat->restoring && chat->room_id != NULL)
		lattice_app_set_typing(chat->backend->app, chat->room_id, gtk_text_buffer_get_char_count(buffer) > 0);
}

/* ── binding to a room ───────────────────────────────────────────────── */

/*
 * keep_text:
 *
 * @text is what is written in @controller's conversation: a room's goes to
 * the drafts on disk.  A thread's (the drafts are kept by room), and one
 * longer than the drafts file takes, stays with its controller while lattice
 * runs, and the user is told that it is not on disk.
 *
 * Returns: whether it is kept as a draft (or was nothing)
 */
static gboolean
keep_text(
	LatticeGtkBackend     *self,
	LatticeChatController *controller,
	const gchar           *text
){
	LatticeDraftStore *drafts = lattice_app_get_drafts(self->app);
	const gchar *told = g_object_get_data(G_OBJECT(controller), KEPT_TEXT);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;

	if (text != NULL && *text == '\0')
		text = NULL;
	if (lattice_chat_controller_get_thread_root(controller) != NULL)
	{
		g_object_set_data_full(G_OBJECT(controller), KEPT_TEXT, g_strdup(text), g_free);
		return TRUE;
	}
	if (lattice_chat_controller_keep_draft(controller, drafts, text, &error))
	{
		g_object_set_data(G_OBJECT(controller), KEPT_TEXT, NULL);
		lattice_draft_store_save_in_background(drafts);
		return TRUE;
	}
	if (g_strcmp0(told, text) != 0)
	{
		g_object_set_data_full(G_OBJECT(controller), KEPT_TEXT, g_strdup(text), g_free);
		line = g_strdup_printf("%s: the text stays in its room until lattice quits", error->message);
		if (self->window != NULL && !self->closing)
			lattice_gtk_toast(self, line);
	}
	return FALSE;
}

/* Puts a conversation's kept text back: nobody types it, so nobody is told
 * that somebody does. */
static void
restore_text(
	LatticeGtkChat *chat,
	const gchar    *text
){
	chat->restoring = TRUE;
	lattice_gtk_composer_set_text(chat, text);
	chat->restoring = FALSE;
}

/* the drafts file came in: an untouched composer shows the room's draft */
static void
on_drafts_loaded(
	GObject    *drafts,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat = user_data;

	(void)pspec;
	g_signal_handler_disconnect(drafts, chat->drafts_loaded_id);
	chat->drafts_loaded_id = 0;
	if (!chat->composer_bound || chat->thread_root != NULL || chat->room_id == NULL ||
	    lattice_chat_controller_get_editing(chat->controller) != NULL || gtk_text_buffer_get_char_count(chat->buffer) != 0)
		return;
	restore_text(chat, lattice_chat_controller_get_draft(chat->controller, LATTICE_DRAFT_STORE(drafts)));
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(chat->buffer) == 0);
}

/*
 * lattice_gtk_composer_bind:
 *
 * Attaches the composer to the chat's open room: its controller's mode,
 * its commands, members and rooms for completion, its draft.
 */
void
lattice_gtk_composer_bind(
	LatticeGtkChat *chat
){
	LatticeApp *app;
	LatticeDraftStore *drafts;
	g_autofree gchar *placeholder = NULL;
	const gchar *title;
	const gchar *draft;
	GObject *controller = G_OBJECT(chat->controller);

	app = chat->backend->app;
	/* an editor may have the text of the conversation before */
	gtk_widget_set_sensitive(GTK_WIDGET(chat->text), TRUE);
	lattice_chat_controller_update_completion(chat->controller, chat->completion);
	lattice_composer_completion_set_members(chat->completion, lattice_app_get_members(app, chat->room_id));
	lattice_composer_completion_set_rooms(chat->completion, G_LIST_MODEL(lattice_app_get_rooms(app)));
	lattice_composer_completion_set_emoji_enabled(chat->completion,
	                                              lattice_config_get_boolean(lattice_app_get_config(app),
	                                                                         "composer.emoji_completion"));
	chat->reply_notify_id = g_signal_connect(chat->controller, "notify::reply-to", G_CALLBACK(on_mode_changed), chat);
	chat->edit_notify_id = g_signal_connect(chat->controller, "notify::editing", G_CALLBACK(on_mode_changed), chat);
	banner_update(chat);

	title = adw_window_title_get_title(chat->title);
	if (chat->thread_root != NULL)
		placeholder = g_strdup("Reply in thread");
	else
		placeholder = g_strdup_printf("Message %s", title != NULL ? title : "");
	g_free(chat->room_placeholder);
	chat->room_placeholder = g_steal_pointer(&placeholder);
	strip_show(chat, chat->controller);

	drafts = lattice_app_get_drafts(app);
	chat->composer_bound = TRUE;
	/* drafts on disk are the room's; a thread's text stays with it */
	draft = g_object_get_data(controller, KEPT_TEXT);
	if (draft == NULL && chat->thread_root == NULL)
		draft = lattice_chat_controller_get_draft(chat->controller, drafts);
	/* an edit that was left for another room goes on */
	if (lattice_chat_controller_get_editing(chat->controller) != NULL && g_object_get_data(controller, EDIT_TEXT) != NULL)
	{
		g_object_set_data_full(controller, BEFORE_EDIT, g_strdup(draft != NULL ? draft : ""), g_free);
		draft = g_object_get_data(controller, EDIT_TEXT);
	}
	restore_text(chat, draft);
	/* the drafts file is still being read (off the UI thread): the
	 * room's draft comes in when it is */
	if (chat->thread_root == NULL && !lattice_draft_store_get_loaded(drafts) && chat->drafts_loaded_id == 0)
		chat->drafts_loaded_id = g_signal_connect(drafts, "notify::loaded", G_CALLBACK(on_drafts_loaded), chat);
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(chat->buffer) == 0);
	completion_hide(chat);
	lattice_gtk_voice_room_changed(chat);
}

/* stop waiting for the drafts file */
static void
drafts_wait_stop(
	LatticeGtkChat *chat
){
	if (chat->drafts_loaded_id != 0)
		g_signal_handler_disconnect(lattice_app_get_drafts(chat->backend->app), chat->drafts_loaded_id);
	chat->drafts_loaded_id = 0;
}

/*
 * lattice_gtk_composer_save_draft:
 *
 * Keeps what was typed as the room's draft and writes it on the I/O
 * thread; the composer stays as it is (the window is being hidden).  An
 * edit in progress waits with its room instead, and the draft is what was
 * there before it.
 */
void
lattice_gtk_composer_save_draft(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;

	if (!chat->composer_bound || chat->controller == NULL || chat->room_id == NULL)
		return;
	text = buffer_text(chat);
	if (lattice_chat_controller_get_editing(chat->controller) != NULL)
	{
		g_object_set_data_full(G_OBJECT(chat->controller), EDIT_TEXT, g_steal_pointer(&text), g_free);
		text = g_strdup(g_object_get_data(G_OBJECT(chat->controller), BEFORE_EDIT));
	}
	(void)keep_text(chat->backend, chat->controller, text);
}

/*
 * lattice_gtk_composer_unbind:
 *
 * Keeps what was typed as the room's draft (saved now), and lets go of
 * the controller.
 */
void
lattice_gtk_composer_unbind(
	LatticeGtkChat *chat
){
	if (!chat->composer_bound || chat->controller == NULL || chat->room_id == NULL)
		return;
	lattice_gtk_composer_save_draft(chat);
	/* who leaves the room no longer types in it */
	lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
	chat->composer_bound = FALSE;
	drafts_wait_stop(chat);
	if (chat->reply_notify_id != 0)
		g_signal_handler_disconnect(chat->controller, chat->reply_notify_id);
	if (chat->edit_notify_id != 0)
		g_signal_handler_disconnect(chat->controller, chat->edit_notify_id);
	chat->reply_notify_id = 0;
	chat->edit_notify_id = 0;

	lattice_gtk_composer_set_text(chat, "");
	strip_show(chat, NULL);
	if (!chat->widgets_gone)
	{
		completion_hide(chat);
		lattice_gtk_voice_room_changed(chat);
	}
}

/* ── building ────────────────────────────────────────────────────────── */

static GtkWidget *
icon_button(
	const gchar *icon,
	const gchar *tooltip
){
	GtkWidget *button;

	button = gtk_button_new_from_icon_name(icon);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "circular");
	gtk_widget_set_valign(button, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(button, 6);
	gtk_widget_set_tooltip_text(button, tooltip);
	return button;
}

/*
 * add_button_words:
 *
 * A button that adds something as a row of the "+" menu, with its tooltip
 * as its words (a finger sees no tooltip), or as the icon it is in the
 * composer's row.
 */
static void
add_button_words(
	GtkWidget *button,
	gboolean   words
){
	if (words)
	{
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
		GtkWidget *label = gtk_label_new(gtk_widget_get_tooltip_text(button));

		g_object_set_data_full(G_OBJECT(button), "lattice-icon", g_strdup(gtk_button_get_icon_name(GTK_BUTTON(button))), g_free);
		g_object_set_data(G_OBJECT(button), "lattice-margin", GINT_TO_POINTER(gtk_widget_get_margin_bottom(button)));
		gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name(g_object_get_data(G_OBJECT(button), "lattice-icon")));
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_box_append(GTK_BOX(line), label);
		gtk_button_set_child(GTK_BUTTON(button), line);
		gtk_widget_set_margin_bottom(button, 0);
		g_object_set_data(G_OBJECT(button), "lattice-circular", GINT_TO_POINTER(gtk_widget_has_css_class(button, "circular")));
		gtk_widget_remove_css_class(button, "circular");
	}
	else
	{
		gtk_button_set_icon_name(GTK_BUTTON(button), g_object_get_data(G_OBJECT(button), "lattice-icon"));
		gtk_widget_set_margin_bottom(button, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "lattice-margin")));
		if (g_object_get_data(G_OBJECT(button), "lattice-circular") != NULL)
			gtk_widget_add_css_class(button, "circular");
	}
}

/* the composer's edges are those of the messages */
static void
frame_margins(
	LatticeGtkChat *chat
){
	GtkWidget *outer = chat->composer_clamp != NULL ? adw_clamp_get_child(ADW_CLAMP(chat->composer_clamp)) : NULL;

	if (outer == NULL)
		return;
	gtk_widget_set_margin_start(outer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_end(outer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_start(chat->completion_revealer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_end(chat->completion_revealer, lattice_gtk_timeline_margin(chat));
}

/*
 * lattice_gtk_composer_set_narrow:
 *
 * In a narrow window (a phone) or pane the buttons that add something (files,
 * a sticker, a poll, a location, a game) leave the row for the popover of
 * one "+", so the text keeps its room.
 */
void
lattice_gtk_composer_set_narrow(
	LatticeGtkChat *chat,
	gboolean        narrow
){
	GtkPopover *popover = gtk_menu_button_get_popover(GTK_MENU_BUTTON(chat->composer_more));
	g_autoptr(GtkWidget) extra = g_object_ref(chat->composer_extra);
	GtkWidget *row = gtk_widget_get_parent(chat->composer_more);
	g_autoptr(GtkWidget) attach = g_object_ref(chat->composer_attach);
	g_autoptr(GtkWidget) sticker = g_object_ref(chat->composer_sticker);
	GtkWidget *frame = gtk_widget_get_ancestor(GTK_WIDGET(chat->text), GTK_TYPE_BOX);
	GtkWidget *button;
	GListModel *scheduled;

	frame_margins(chat);
	/* it keeps its line while nobody types, so that nothing jumps; a phone
	 * has the header for it.  A narrow pane of a wide window keeps it */
	gtk_widget_set_visible(chat->typing_revealer, !chat->narrow);
	/* that line was also what kept the newest message off the text */
	gtk_widget_set_margin_top(gtk_widget_get_parent(chat->typing_revealer), chat->narrow ? 14 : 6);
	if (narrow == gtk_widget_get_visible(chat->composer_more))
		return;
	g_object_set_data(G_OBJECT(chat->scheduled_button), "lattice-narrow", GINT_TO_POINTER(narrow));
	scheduled = g_object_get_data(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list");
	if (scheduled != NULL)
		on_scheduled_changed(scheduled, 0, 0, 0, chat->scheduled_button);
	if (narrow)
	{
		gtk_box_remove(GTK_BOX(row), attach);
		gtk_box_prepend(GTK_BOX(extra), attach);
		gtk_box_remove(GTK_BOX(frame), sticker);
		gtk_box_append(GTK_BOX(extra), sticker);
		for (button = gtk_widget_get_first_child(extra); button != NULL; button = gtk_widget_get_next_sibling(button))
			add_button_words(button, TRUE);
		gtk_orientable_set_orientation(GTK_ORIENTABLE(extra), GTK_ORIENTATION_VERTICAL);
		gtk_box_remove(GTK_BOX(row), extra);
		gtk_popover_set_child(popover, extra);
	}
	else
	{
		gtk_popover_popdown(popover);
		gtk_popover_set_child(popover, NULL);
		for (button = gtk_widget_get_first_child(extra); button != NULL; button = gtk_widget_get_next_sibling(button))
			add_button_words(button, FALSE);
		gtk_orientable_set_orientation(GTK_ORIENTABLE(extra), GTK_ORIENTATION_HORIZONTAL);
		gtk_box_remove(GTK_BOX(extra), attach);
		gtk_box_remove(GTK_BOX(extra), sticker);
		gtk_box_append(GTK_BOX(frame), sticker);
		gtk_box_insert_child_after(GTK_BOX(row), extra, gtk_widget_get_prev_sibling(chat->composer_more));
		gtk_box_prepend(GTK_BOX(row), attach);
	}
	gtk_widget_set_visible(chat->composer_more, narrow);
}

static void
on_revealer_moved(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GtkRevealer *revealer = GTK_REVEALER(object);

	(void)pspec;
	(void)user_data;
	gtk_widget_set_visible(GTK_WIDGET(revealer), gtk_revealer_get_reveal_child(revealer) ||
	                                             gtk_revealer_get_child_revealed(revealer));
}

/*
 * lattice_gtk_revealer_hide_closed:
 *
 * A closed GtkRevealer that slides down still asks for its child's width;
 * this hides @revealer while it is closed, so a wide bar that is not
 * shown does not make the window wider.
 */
void
lattice_gtk_revealer_hide_closed(
	GtkWidget *revealer
){
	g_signal_connect(revealer, "notify::reveal-child", G_CALLBACK(on_revealer_moved), NULL);
	g_signal_connect(revealer, "notify::child-revealed", G_CALLBACK(on_revealer_moved), NULL);
	on_revealer_moved(G_OBJECT(revealer), NULL, NULL);
}

/*
 * lattice_gtk_composer_new:
 *
 * The composer, clamped to ui.chat_width like the transcript so the two
 * share a left edge.
 */
GtkWidget *
lattice_gtk_composer_new(
	LatticeGtkChat *chat
){
	GtkWidget *outer;
	GtkWidget *banner;
	GtkWidget *close;
	GtkWidget *scroller;
	GtkWidget *row;
	GtkWidget *frame;
	GtkWidget *overlay;
	GtkWidget *attach;
	GtkWidget *emoji;
	GtkWidget *sticker;
	GtkWidget *send;
	GtkEventController *keys;

	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_start(outer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_end(outer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_top(outer, 6);
	gtk_widget_set_margin_bottom(outer, 12);

	/* who is typing, right above the text (the header shows it too) */
	chat->typing_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->typing_label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->typing_label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(chat->typing_label, "lattice-typing");
	gtk_widget_set_margin_start(chat->typing_label, 12);
	chat->typing_revealer = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(chat->typing_revealer), GTK_REVEALER_TRANSITION_TYPE_CROSSFADE);
	gtk_revealer_set_child(GTK_REVEALER(chat->typing_revealer), chat->typing_label);
	gtk_accessible_update_property(GTK_ACCESSIBLE(chat->typing_label), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               "Typing", -1);
	gtk_box_append(GTK_BOX(outer), chat->typing_revealer);

	/* reply / edit banner */
	banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(banner, "lattice-composer-banner");
	chat->banner_icon = gtk_image_new_from_icon_name("mail-reply-sender-symbolic");
	gtk_box_append(GTK_BOX(banner), chat->banner_icon);
	chat->banner_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->banner_label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->banner_label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(chat->banner_label, TRUE);
	gtk_box_append(GTK_BOX(banner), chat->banner_label);
	close = gtk_button_new_from_icon_name("window-close-symbolic");
	gtk_widget_add_css_class(close, "flat");
	gtk_widget_add_css_class(close, "circular");
	gtk_widget_set_tooltip_text(close, "Cancel (Escape)");
	g_signal_connect(close, "clicked", G_CALLBACK(on_banner_close), chat);
	gtk_box_append(GTK_BOX(banner), close);
	chat->banner_revealer = gtk_revealer_new();
	gtk_revealer_set_child(GTK_REVEALER(chat->banner_revealer), banner);
	gtk_box_append(GTK_BOX(outer), chat->banner_revealer);
	/* closed, it has no height, but the space between two children */
	gtk_widget_set_visible(chat->banner_revealer, FALSE);
	lattice_gtk_revealer_hide_closed(chat->banner_revealer);

	/* completion, right above the composer */
	chat->completion_list = GTK_LIST_BOX(gtk_list_box_new());
	gtk_list_box_set_selection_mode(chat->completion_list, GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(chat->completion_list, TRUE);
	g_signal_connect(chat->completion_list, "row-activated", G_CALLBACK(on_completion_activated), chat);
	gtk_widget_add_css_class(GTK_WIDGET(chat->completion_list), "lattice-completion");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 260);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(chat->completion_list));
	chat->completion_revealer = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(chat->completion_revealer),
	                                 GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
	gtk_revealer_set_child(GTK_REVEALER(chat->completion_revealer), scroller);
	/* over the end of the messages, not between them and the text: a phone
	 * on its side has no height left for it, and nothing moves as it opens */
	gtk_widget_set_valign(chat->completion_revealer, GTK_ALIGN_END);
	gtk_widget_set_margin_start(chat->completion_revealer, lattice_gtk_timeline_margin(chat));
	gtk_widget_set_margin_end(chat->completion_revealer, lattice_gtk_timeline_margin(chat));
	gtk_overlay_add_overlay(GTK_OVERLAY(chat->overlay), chat->completion_revealer);

	/* attachment chips */
	chat->chips = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(chat->chips), GTK_SELECTION_NONE);
	gtk_widget_set_visible(chat->chips, FALSE);
	gtk_box_append(GTK_BOX(outer), chat->chips);

	/* the row: attach, text, emoji, stickers, send */
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	attach = icon_button("list-add-symbolic", "Attach files");
	g_signal_connect(attach, "clicked", G_CALLBACK(on_attach_clicked), chat);
	chat->composer_attach = attach;
	gtk_box_append(GTK_BOX(row), attach);
	/* "New poll" and "Share location" (lattice-gtk-poll.c) */
	lattice_gtk_poll_composer_buttons(chat, row);
#ifdef LATTICE_GTK_IOS
	{
		GtkWidget *photos = icon_button("image-x-generic-symbolic", "Photos and videos");

		g_signal_connect(photos, "clicked", G_CALLBACK(on_photos_clicked), chat);
		gtk_box_prepend(GTK_BOX(chat->composer_extra), photos);
	}
#endif
	chat->composer_more = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(chat->composer_more), "list-add-symbolic");
	gtk_widget_set_tooltip_text(chat->composer_more, "Attach files, a sticker, a poll, a location or a game");
	gtk_widget_add_css_class(chat->composer_more, "flat");
	gtk_widget_set_valign(chat->composer_more, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(chat->composer_more, 6);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(chat->composer_more), gtk_popover_new());
	gtk_widget_set_visible(chat->composer_more, FALSE);
	gtk_box_append(GTK_BOX(row), chat->composer_more);

	chat->text = composer_view(chat);
	chat->buffer = g_object_ref(gtk_text_view_get_buffer(chat->text));
	gtk_text_view_set_wrap_mode(chat->text, GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(chat->text, 7);
	gtk_text_view_set_bottom_margin(chat->text, 7);
	gtk_text_view_set_left_margin(chat->text, 2);
	gtk_text_view_set_accepts_tab(chat->text, FALSE);
	/* a keyboard on the screen starts a sentence with a capital letter, and
	 * corrects what is typed */
	gtk_text_view_set_input_hints(chat->text, GTK_INPUT_HINT_UPPERCASE_SENTENCES | GTK_INPUT_HINT_SPELLCHECK);
	gtk_widget_set_hexpand(GTK_WIDGET(chat->text), TRUE);
	g_signal_connect(chat->buffer, "changed", G_CALLBACK(on_buffer_changed), chat);
	/* Ctrl+V of files or an image attaches them (on_paste_clipboard) */
	g_signal_connect(chat->text, "paste-clipboard", G_CALLBACK(on_paste_clipboard), chat);
#ifdef __ANDROID__
	/* keyboards offer stickers and GIFs only where they are taken */
	{
		static const gchar *const types[] = {
			"image/png", "image/gif", "image/jpeg", "image/webp", "image/webp.wasticker", NULL
		};

		libredroid_keyboard_images_accept(GTK_WIDGET(chat->text), types, on_keyboard_image, chat, NULL);
	}
#endif
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), chat);
	gtk_widget_add_controller(GTK_WIDGET(chat->text), keys);
	g_signal_connect(chat->text, "preedit-changed", G_CALLBACK(on_preedit_changed), chat);

	/*
	 * EXTERNAL, not AUTOMATIC: a scrollbar's own minimum height would make
	 * an empty composer two lines tall.  The text still scrolls (to the
	 * cursor) past max-content-height.
	 */
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), TEXT_MAX_PX);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(chat->text));

	g_signal_connect_object(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), "changed",
	                        G_CALLBACK(on_text_height), chat->text, 0);

	/* a GtkTextView has no placeholder; a dim label sits over it */
	overlay = gtk_overlay_new();
	gtk_widget_set_valign(overlay, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(overlay, TRUE);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), scroller);
	chat->placeholder = gtk_label_new("Message");
	gtk_widget_add_css_class(chat->placeholder, "lattice-composer-placeholder");
	gtk_widget_set_halign(chat->placeholder, GTK_ALIGN_START);
	gtk_widget_set_valign(chat->placeholder, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start(chat->placeholder, 2);
	/* one line, ellipsized: a GtkOverlay never makes an overlay narrower
	 * than its minimum width, and an unellipsized label's minimum is the
	 * whole "Message <room name>", which ran out of the box over the
	 * emoji and sticker buttons for a long room name */
	gtk_label_set_ellipsize(GTK_LABEL(chat->placeholder), PANGO_ELLIPSIZE_END);
	gtk_label_set_single_line_mode(GTK_LABEL(chat->placeholder), TRUE);
	gtk_widget_set_can_target(chat->placeholder, FALSE);
	/* measured, with the text's margins: GTK gives an empty text no line
	 * until it is first focused, and the composer grew by one then, away
	 * from under the finger that was held on it */
	gtk_widget_set_margin_top(chat->placeholder, 7);
	gtk_widget_set_margin_bottom(chat->placeholder, 7);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), chat->placeholder);
	gtk_overlay_set_measure_overlay(GTK_OVERLAY(overlay), chat->placeholder, TRUE);

	frame = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(frame, "lattice-composer");
	gtk_widget_set_hexpand(frame, TRUE);
	gtk_box_append(GTK_BOX(frame), overlay);

	emoji = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(emoji), "face-smile-symbolic");
	gtk_widget_set_tooltip_text(emoji, "Emoji");
	gtk_widget_add_css_class(emoji, "flat");
	gtk_widget_set_valign(emoji, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(emoji, 3);
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(emoji), create_emoji_chooser, chat, NULL);
	gtk_box_append(GTK_BOX(frame), emoji);

	sticker = gtk_button_new_from_icon_name("insert-image-symbolic");
	gtk_widget_set_tooltip_text(sticker, "Stickers");
	gtk_widget_add_css_class(sticker, "flat");
	gtk_widget_set_valign(sticker, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(sticker, 3);
	g_signal_connect(sticker, "clicked", G_CALLBACK(on_sticker_clicked), chat);
	chat->composer_sticker = sticker;
	/* what the "+" menu offers closes it */
	{
		GtkPopover *more = gtk_menu_button_get_popover(GTK_MENU_BUTTON(chat->composer_more));
		GtkWidget *button;

		g_signal_connect_object(attach, "clicked", G_CALLBACK(gtk_popover_popdown), more, G_CONNECT_SWAPPED);
		g_signal_connect_object(sticker, "clicked", G_CALLBACK(gtk_popover_popdown), more, G_CONNECT_SWAPPED);
		for (button = gtk_widget_get_first_child(chat->composer_extra); button != NULL;
		     button = gtk_widget_get_next_sibling(button))
			g_signal_connect_object(button, "clicked", G_CALLBACK(gtk_popover_popdown), more, G_CONNECT_SWAPPED);
	}
	gtk_box_append(GTK_BOX(frame), sticker);
	gtk_box_append(GTK_BOX(row), frame);

	/* voice messages: the microphone button and the recording bar (GST=1) */
	lattice_gtk_voice_composer_button(chat, outer, row);

	/* send later: the menu, and how many wait (M-x scheduled-messages) */
	gtk_box_append(GTK_BOX(row), later_menu_button(chat));
	chat->scheduled_button = gtk_button_new_with_label("Scheduled");
	gtk_widget_add_css_class(chat->scheduled_button, "flat");
	gtk_widget_set_valign(chat->scheduled_button, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(chat->scheduled_button, 6);
	gtk_widget_set_tooltip_text(chat->scheduled_button, "Messages waiting to be sent later");
	gtk_widget_set_visible(chat->scheduled_button, FALSE);
	g_signal_connect(chat->scheduled_button, "clicked", G_CALLBACK(on_scheduled_clicked), chat);
	gtk_box_append(GTK_BOX(row), chat->scheduled_button);
	lattice_gtk_composer_follow_scheduled(chat);

	send = gtk_button_new_from_icon_name("go-up-symbolic");
	gtk_widget_add_css_class(send, "circular");
	gtk_widget_add_css_class(send, "suggested-action");
	gtk_widget_set_valign(send, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(send, 6);
	gtk_widget_set_margin_start(send, 4);
	gtk_widget_set_tooltip_text(send, "Send (Enter)");
	/* a phone's keyboard stays as it is: up while one writes on, away
	 * when it was put away */
	if (lattice_gtk_is_touch())
		gtk_widget_set_focus_on_click(send, FALSE);
	g_signal_connect(send, "clicked", G_CALLBACK(on_send_clicked), chat);
	gtk_box_append(GTK_BOX(row), send);
	gtk_box_append(GTK_BOX(outer), row);

	chat->composer_clamp = adw_clamp_new();
	adw_clamp_set_child(ADW_CLAMP(chat->composer_clamp), outer);
	return chat->composer_clamp;
}

/**
 * lattice_gtk_composer_get_text:
 * @chat: a pane
 *
 * Returns: (transfer full): the composer's text (ai-rephrase works on it)
 */
gchar *
lattice_gtk_composer_get_text(
	LatticeGtkChat *chat
){
	g_return_val_if_fail(chat != NULL, NULL);
	return buffer_text(chat);
}
