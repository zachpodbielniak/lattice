/* lattice-gtk-composer-emoji.c - custom emoji as pictures while typing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A `:shortcode:` that will be sent as a custom emoji
 * (lattice_sticker_packs_next_emoticon()) is shown as its picture in the
 * composer.  The text stays what it is, so drafts, copies, completion,
 * the external editor and sending see `:shortcode:`: text tags make
 * it unseen and as wide as the picture, which lies over it.  The cursor
 * steps over it as over one character, and Backspace and Delete take it
 * whole.
 */

#include "lattice-gtk-private.h"

#include <string.h>

#define EMOJI_SIZE (20)

/* as good as unseen; GTK draws text whose alpha is 0 as if it had none */
#define UNSEEN "rgba(0,0,0,0.005)"

typedef struct
{
	gint       start;    /* characters */
	gint       end;
	gchar     *url;
	GtkWidget *picture;  /* a child of the text view */
	gint       x;
	gint       y;
	GtkTextTag *room;    /* the tag of all but the last colon, borrowed */
} Shown;

typedef struct
{
	LatticeGtkChat *chat;     /* the text view is one of its widgets */
	GArray         *shown;    /* Shown, in the order of the text */
	GArray         *spare;    /* Shown: hidden pictures, for when their emoji comes back */
	GtkTextTag     *last;     /* the last colon: a line's height */
	GHashTable     *rooms;    /* how many characters before it -> GtkTextTag */
	GListModel     *packs;    /* the room's emoji, watched */
	gulong          packs_id;
	guint           place_id;
	gint            size;
	gint            cursor;   /* where it was last */
	gboolean        moving;
} State;

static void
shown_clear(
	gpointer data
){
	g_free(((Shown *)data)->url);
}

static void
state_free(
	gpointer data
){
	State *state = data;

	if (state->place_id != 0)
		g_source_remove(state->place_id);
	if (state->packs != NULL)
		g_signal_handler_disconnect(state->packs, state->packs_id);
	g_clear_object(&state->packs);
	g_array_unref(state->shown);
	g_array_unref(state->spare);
	g_hash_table_unref(state->rooms);
	g_free(state);
}

static State *
state_of(
	LatticeGtkChat *chat
){
	return g_object_get_data(G_OBJECT(chat->text), "lattice-composer-emoji");
}

static GtkTextIter
iter_at(
	State *state,
	gint   offset
){
	GtkTextIter iter;

	gtk_text_buffer_get_iter_at_offset(state->chat->buffer, &iter, offset);
	return iter;
}

/* Lays every picture over its text, wherever that is now. */
static gboolean
place(
	gpointer user_data
){
	State *state = user_data;
	guint i;

	state->place_id = 0;
	if (state->chat->widgets_gone)
		return G_SOURCE_REMOVE;
	for (i = 0; i < state->shown->len; i++)
	{
		Shown *shown = &g_array_index(state->shown, Shown, i);
		GtkTextIter start = iter_at(state, shown->start);
		GtkTextIter last = iter_at(state, shown->end - 1);
		GdkRectangle at;
		GdkRectangle colon;
		gint x;
		gint y;

		gtk_text_view_get_iter_location(state->chat->text, &start, &at);
		gtk_text_view_get_iter_location(state->chat->text, &last, &colon);
		/* a line may end between the two: then a line's height above it */
		if (colon.y > at.y + at.height)
			colon.y -= colon.height;
		x = at.x + state->size / 10;
		y = colon.y + (colon.height - state->size) / 2;
		if (x == shown->x && y == shown->y)
			continue;
		shown->x = x;
		shown->y = y;
		gtk_text_view_move_overlay(state->chat->text, shown->picture, x, y);
	}
	return G_SOURCE_REMOVE;
}

/* Lines move when they are laid out again: after this, before drawing. */
static void
place_soon(
	State *state
){
	if (state->place_id == 0 && state->shown->len > 0)
		state->place_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, place, state, NULL);
}

static void
on_width(
	GtkAdjustment *adjustment,
	gpointer       user_data
){
	State *state = g_object_get_data(user_data, "lattice-composer-emoji");

	(void)adjustment;
	if (state != NULL)
		place_soon(state);
}

/* The emoji @offset lies inside of (not at its edges), or NULL. */
static Shown *
around(
	State *state,
	gint   offset
){
	guint i;

	for (i = 0; i < state->shown->len; i++)
	{
		Shown *shown = &g_array_index(state->shown, Shown, i);

		if (offset > shown->start && offset < shown->end)
			return shown;
	}
	return NULL;
}

/* What makes @n characters as wide as a picture together: next to nothing
 * themselves, with the spacing between them.  One tag for all of them, or
 * a line could be broken between two. */
static GtkTextTag *
room_for(
	State *state,
	gint   n
){
	GtkTextTag *tag = g_hash_table_lookup(state->rooms, GINT_TO_POINTER(n));

	if (tag == NULL)
	{
		tag = gtk_text_buffer_create_tag(state->chat->buffer, NULL, "foreground", UNSEEN, "underline",
		                                 PANGO_UNDERLINE_NONE, "size", 1, "allow-breaks", FALSE, NULL);
		g_hash_table_insert(state->rooms, GINT_TO_POINTER(n), tag);
	}
	g_object_set(tag, "letter-spacing", state->size * PANGO_SCALE / n, NULL);
	return tag;
}

/* The cursor never stands inside of a picture: it goes on the way it went. */
static void
on_cursor(
	GtkTextBuffer *buffer,
	GParamSpec    *pspec,
	gpointer       user_data
){
	State *state = g_object_get_data(user_data, "lattice-composer-emoji");
	GtkTextIter iter;
	GtkTextIter start;
	Shown *shown;
	gint offset;

	(void)pspec;
	if (state == NULL || state->moving || state->chat->widgets_gone)
		return;
	gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));
	offset = gtk_text_iter_get_offset(&iter);
	shown = around(state, offset);
	if (shown != NULL)
		start = iter_at(state, shown->start);
	/* not while the text is changing, and what is known of it is old; the
	 * other end of a selection stays where it is */
	if (shown != NULL && gtk_text_iter_starts_tag(&start, shown->room))
	{
		gboolean selection = gtk_text_buffer_get_has_selection(buffer);

		offset = offset < state->cursor ? shown->start : shown->end;
		iter = iter_at(state, offset);
		state->moving = TRUE;
		if (selection)
			gtk_text_buffer_move_mark(buffer, gtk_text_buffer_get_insert(buffer), &iter);
		else
			gtk_text_buffer_place_cursor(buffer, &iter);
		state->moving = FALSE;
	}
	state->cursor = offset;
}

/*
 * on_delete_range:
 *
 * A phone's keyboard deletes characters of the text, not with a key that
 * lattice_gtk_composer_emoji_delete() sees: of an emoji it would take the
 * last colon only, and ":name" would appear.  One character at the edge
 * of an emoji stands for all of it.  (A desktop's undo takes back single
 * characters this way, and is left alone.)
 */
static void
on_delete_range(
	GtkTextBuffer *buffer,
	GtkTextIter   *from,
	GtkTextIter   *to,
	gpointer       user_data
){
	State *state = g_object_get_data(user_data, "lattice-composer-emoji");
	gint start = gtk_text_iter_get_offset(from);
	gint end = gtk_text_iter_get_offset(to);
	guint i;

	(void)buffer;
	if (state == NULL || !lattice_gtk_is_touch() || state->chat->widgets_gone || end - start != 1)
		return;
	for (i = 0; i < state->shown->len; i++)
	{
		Shown *shown = &g_array_index(state->shown, Shown, i);
		GtkTextIter first;

		if (shown->end != end && shown->start != start)
			continue;
		first = iter_at(state, shown->start);
		/* what is known of the text is old */
		if (!gtk_text_iter_starts_tag(&first, shown->room))
			return;
		/* the buffer deletes what these two say after this */
		*from = first;
		*to = iter_at(state, shown->end);
		return;
	}
}

static State *
state_new(
	LatticeGtkChat *chat
){
	State *state = g_new0(State, 1);

	state->chat = chat;
	state->shown = g_array_new(FALSE, TRUE, sizeof(Shown));
	g_array_set_clear_func(state->shown, shown_clear);
	state->spare = g_array_new(FALSE, TRUE, sizeof(Shown));
	g_array_set_clear_func(state->spare, shown_clear);
	state->rooms = g_hash_table_new(NULL, NULL);
	state->last = gtk_text_buffer_create_tag(chat->buffer, "lattice-emoji", "foreground", UNSEEN, "underline",
	                                         PANGO_UNDERLINE_NONE, NULL);
	g_object_set_data_full(G_OBJECT(chat->text), "lattice-composer-emoji", state, state_free);
	g_signal_connect_object(chat->buffer, "notify::cursor-position", G_CALLBACK(on_cursor), chat->text, 0);
	g_signal_connect_object(chat->buffer, "delete-range", G_CALLBACK(on_delete_range), chat->text, 0);
	g_signal_connect_object(gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(chat->text)), "changed",
	                        G_CALLBACK(on_width), chat->text, 0);
	return state;
}

/* A picture of @url in @from, which has it no more then, or NULL. */
static GtkWidget *
take_from(
	GArray      *from,
	const gchar *url,
	gint        *x,
	gint        *y
){
	guint i;

	for (i = 0; i < from->len; i++)
	{
		Shown *shown = &g_array_index(from, Shown, i);
		GtkWidget *picture = shown->picture;

		if (picture == NULL || strcmp(shown->url, url) != 0)
			continue;
		*x = shown->x;
		*y = shown->y;
		shown->picture = NULL;
		return picture;
	}
	return NULL;
}

/* The picture of @emoji: one of @old, a spare one, or a new one. */
static GtkWidget *
take_picture(
	State          *state,
	GArray         *old,
	LatticeSticker *emoji,
	gint           *x,
	gint           *y
){
	const gchar *url = lattice_sticker_get_url(emoji);
	g_autofree gchar *name = NULL;
	GtkWidget *picture = take_from(old, url, x, y);

	if (picture == NULL && (picture = take_from(state->spare, url, x, y)) != NULL)
		gtk_widget_set_visible(picture, TRUE);
	if (picture != NULL)
		return picture;
	name = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(emoji));
	picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
	gtk_widget_set_size_request(picture, state->size, state->size);
	/* clicks are the text's */
	gtk_widget_set_can_target(picture, FALSE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(picture), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
	lattice_gtk_media_load_picture(state->chat->backend, picture, url, (guint)state->size, (guint)state->size);
	*x = 0;
	*y = 0;
	gtk_text_view_add_overlay(state->chat->text, picture, 0, 0);
	return picture;
}

/* The pictures no text needs are hidden and kept: GTK has no way to take
 * an overlay out of a text view again, and the same emoji often comes back. */
static void
keep_spare(
	State  *state,
	GArray *old
){
	guint i;

	for (i = 0; i < old->len; i++)
	{
		Shown *shown = &g_array_index(old, Shown, i);
		Shown spare = { 0 };

		if (shown->picture == NULL)
			continue;
		gtk_widget_set_visible(shown->picture, FALSE);
		spare = *shown;
		shown->url = NULL;
		g_array_append_val(state->spare, spare);
	}
}

/* The pictures of @list at state->size, loaded again for it. */
static void
resize(
	State  *state,
	GArray *list
){
	guint i;

	for (i = 0; i < list->len; i++)
	{
		Shown *shown = &g_array_index(list, Shown, i);

		if (shown->picture == NULL)
			continue;
		gtk_widget_set_size_request(shown->picture, state->size, state->size);
		lattice_gtk_media_load_picture(state->chat->backend, shown->picture, shown->url, (guint)state->size,
		                               (guint)state->size);
	}
}

static void
on_packs_changed(
	GListModel *packs,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	State *state = user_data;

	(void)packs;
	(void)position;
	(void)removed;
	(void)added;
	if (!state->chat->widgets_gone)
		lattice_gtk_composer_emoji_update(state->chat);
}

/* A draft is often there before the room's emoji are. */
static void
watch_packs(
	State      *state,
	GListModel *packs
){
	if (packs == state->packs)
		return;
	if (state->packs != NULL)
		g_signal_handler_disconnect(state->packs, state->packs_id);
	g_set_object(&state->packs, packs);
	if (packs != NULL)
		state->packs_id = g_signal_connect(packs, "items-changed", G_CALLBACK(on_packs_changed), state);
}

/* Over the tags of the spelling and the pills.  Their order among
 * themselves does not matter: no character has two of them. */
static void
on_top(
	GtkTextTagTable *tags,
	GtkTextTag      *tag
){
	gint top = gtk_text_tag_table_get_size(tags) - 1;

	if (gtk_text_tag_get_priority(tag) != top)
		gtk_text_tag_set_priority(tag, top);
}

/**
 * lattice_gtk_composer_emoji_stop:
 * @chat: the chat, which is going; its widgets may stay a while
 */
void
lattice_gtk_composer_emoji_stop(
	LatticeGtkChat *chat
){
	g_object_set_data(G_OBJECT(chat->text), "lattice-composer-emoji", NULL);
}

/**
 * lattice_gtk_composer_emoji_update:
 * @chat: the chat
 *
 * Shows the custom emoji of the composer's text as pictures: after every
 * change of it, and when the room or its emoji changed.
 */
void
lattice_gtk_composer_emoji_update(
	LatticeGtkChat *chat
){
	State *state = state_of(chat);
	GListModel *packs = chat->controller != NULL ? lattice_chat_controller_get_custom_emoji(chat->controller) : NULL;
	GtkTextTagTable *tags = gtk_text_buffer_get_tag_table(chat->buffer);
	g_autoptr(GArray) old = NULL;
	g_autofree gchar *text = NULL;
	GtkTextIter start;
	GtkTextIter end;
	gint size = lattice_gtk_zoom_px(chat->backend, EMOJI_SIZE);
	gsize from = 0;
	gsize s;
	gsize e;
	guint i;

	if (state == NULL)
		state = state_new(chat);
	watch_packs(state, packs);
	old = state->shown;
	state->shown = g_array_new(FALSE, TRUE, sizeof(Shown));
	g_array_set_clear_func(state->shown, shown_clear);
	if (size != state->size)
	{
		/* a new zoom: pictures of the new size */
		state->size = size;
		resize(state, old);
		resize(state, state->spare);
	}

	gtk_text_buffer_get_bounds(chat->buffer, &start, &end);
	if (old->len > 0)
		gtk_text_buffer_remove_tag(chat->buffer, state->last, &start, &end);
	for (i = 0; i < old->len; i++)
		gtk_text_buffer_remove_tag(chat->buffer, g_array_index(old, Shown, i).room, &start, &end);
	text = gtk_text_buffer_get_text(chat->buffer, &start, &end, TRUE);
	while (packs != NULL)
	{
		g_autoptr(LatticeSticker) emoji = lattice_sticker_packs_next_emoticon(packs, text, from, &s, &e);
		GtkTextIter colon;
		Shown shown = { 0 };

		if (emoji == NULL)
			break;
		shown.start = (gint)g_utf8_pointer_to_offset(text, text + s);
		shown.end = (gint)g_utf8_pointer_to_offset(text, text + e);
		shown.url = g_strdup(lattice_sticker_get_url(emoji));
		shown.picture = take_picture(state, old, emoji, &shown.x, &shown.y);
		start = iter_at(state, shown.start);
		colon = iter_at(state, shown.end - 1);
		end = iter_at(state, shown.end);
		shown.room = room_for(state, shown.end - 1 - shown.start);
		on_top(tags, shown.room);
		on_top(tags, state->last);
		gtk_text_buffer_apply_tag(chat->buffer, shown.room, &start, &colon);
		gtk_text_buffer_apply_tag(chat->buffer, state->last, &colon, &end);
		g_array_append_val(state->shown, shown);
		from = e;
	}
	keep_spare(state, old);
	on_cursor(chat->buffer, NULL, chat->text);
	place_soon(state);
}

/**
 * lattice_gtk_composer_emoji_delete:
 * @chat: the chat
 * @forward: Delete, not Backspace
 *
 * Deletes the emoji beside the cursor, whole.
 *
 * Returns: whether there was one; else the key does what it does
 */
gboolean
lattice_gtk_composer_emoji_delete(
	LatticeGtkChat *chat,
	gboolean        forward
){
	State *state = state_of(chat);
	GtkTextIter start;
	GtkTextIter end;
	gint cursor;
	guint i;

	if (state == NULL || gtk_text_buffer_get_has_selection(chat->buffer))
		return FALSE;
	gtk_text_buffer_get_iter_at_mark(chat->buffer, &start, gtk_text_buffer_get_insert(chat->buffer));
	cursor = gtk_text_iter_get_offset(&start);
	for (i = 0; i < state->shown->len; i++)
	{
		Shown *shown = &g_array_index(state->shown, Shown, i);

		if ((forward ? shown->start : shown->end) != cursor)
			continue;
		start = iter_at(state, shown->start);
		end = iter_at(state, shown->end);
		gtk_text_buffer_begin_user_action(chat->buffer);
		(void)gtk_text_buffer_delete_interactive(chat->buffer, &start, &end, gtk_text_view_get_editable(chat->text));
		gtk_text_buffer_end_user_action(chat->buffer);
		return TRUE;
	}
	return FALSE;
}

/* ── the check of make gui-smoke ─────────────────────────────────────── */

/**
 * lattice_gtk_composer_emoji_smoke:
 * @chat: the chat
 *
 * Says where the pictures lie in the composer's text, and what the
 * cursor keys and Backspace make of the last one.
 */
void
lattice_gtk_composer_emoji_smoke(
	LatticeGtkChat *chat
){
	State *state = state_of(chat);
	GtkTextIter iter;
	gint left;
	gint right;
	guint fine = 0;
	guint i;

	if (state == NULL)
		return;
	for (i = 0; i < state->shown->len; i++)
	{
		Shown *shown = &g_array_index(state->shown, Shown, i);
		GdkRectangle from;
		GdkRectangle to;

		iter = iter_at(state, shown->start);
		gtk_text_view_get_iter_location(chat->text, &iter, &from);
		iter = iter_at(state, shown->end - 1);
		gtk_text_view_get_iter_location(chat->text, &iter, &to);
		/* loaded, and within its room (the last colon is some of it) */
		if (gtk_picture_get_paintable(GTK_PICTURE(shown->picture)) != NULL &&
		    gtk_widget_get_width(shown->picture) == state->size && shown->x >= from.x &&
		    (to.x < from.x || shown->x + state->size <= to.x + to.width) &&
		    ABS(shown->y + state->size / 2 - (to.y + to.height / 2)) <= 1)
			fine++;
	}
	g_printerr("gui-smoke: composer emoji: %u pictures, %u over their text\n", state->shown->len, fine);
	if (state->shown->len == 0)
		return;
	iter = iter_at(state, g_array_index(state->shown, Shown, state->shown->len - 1).end);
	gtk_text_buffer_place_cursor(chat->buffer, &iter);
	g_signal_emit_by_name(chat->text, "move-cursor", GTK_MOVEMENT_VISUAL_POSITIONS, -1, FALSE);
	g_object_get(chat->buffer, "cursor-position", &left, NULL);
	g_signal_emit_by_name(chat->text, "move-cursor", GTK_MOVEMENT_VISUAL_POSITIONS, 1, FALSE);
	g_object_get(chat->buffer, "cursor-position", &right, NULL);
	g_printerr("gui-smoke: composer emoji: left of the last is %d, right of it is %d\n", left, right);
	if (lattice_gtk_composer_emoji_delete(chat, FALSE))
	{
		g_autofree gchar *text = NULL;
		GtkTextIter end;

		gtk_text_buffer_get_bounds(chat->buffer, &iter, &end);
		text = gtk_text_buffer_get_text(chat->buffer, &iter, &end, TRUE);
		g_printerr("gui-smoke: composer emoji: after Backspace \"%s\", %u pictures\n", text, state->shown->len);
	}
}
