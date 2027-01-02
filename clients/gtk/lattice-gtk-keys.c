/* lattice-gtk-keys.c - key sequences, M-x and the minibuffer in GTK
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library does the work (lattice-keymap.c, lattice-minibuffer.c,
 * lattice-commands.c); this file gives it keys and draws it:
 *
 *   - a capture-phase key controller on the window turns every key into
 *     its canonical name (lattice_key_name()) and hands it to the open
 *     prompt, else to the keymap with whether the user is typing (a text
 *     widget has the keyboard).  A half-typed sequence shows the which-key
 *     list; a completed one runs its command;
 *   - doom and vim are modal: Escape in the composer (when it had nothing
 *     of its own to cancel) gives the keyboard to the transcript, the
 *     normal state, where j / k scroll, g g / G go to the top / bottom,
 *     J / K switch rooms, i / a / o go back to the composer, and in doom
 *     SPC is the leader;
 *   - the GTK commands (send-message, clear-message, scrolling, panes,
 *     preferences, ...) are registered here; the library's own emit
 *     ::open-room, ::attach-file, ::focus-composer and ::composer-text,
 *     carried out here;
 *   - the minibuffer at the bottom of the window, three rows as gsurf
 *     draws it: the matches (at most MB_ROWS, the matched characters in
 *     the error colour and bold), with the prompt's note and its actions
 *     under them whatever part of the matches is in view, the status line
 *     (the prompt and the input with a caret, the keys half typed, or a
 *     message) and the hint line (key / what it does pairs).  Hidden when
 *     it has nothing.  A click on a match or an action chooses it.
 *
 * Keys are left alone while a dialog is open (it has its own).
 */

#include "lattice-gtk-private.h"

#include <string.h>

#define MB_ROWS (12)
/* stickers: taller rows, fewer of them; their thumbnails, and how many are kept */
#define MB_STICKER_ROWS (8)
/* the touch layout: as many as a finger scrolls through, and how tall they get */
#define MB_TOUCH_ROWS (40)
#define MB_TOUCH_HEIGHT (420)
#define MB_STICKER_SIZE (32)
#define MB_PICTURES_MAX (512)

static void apply_profile(LatticeGtkBackend *self);

/* ── drawing the minibuffer ──────────────────────────────────────────── */

/* A theme colour, or @fallback. */
static const gchar *
color(
	LatticeGtkBackend *self,
	const gchar       *name,
	const gchar       *fallback
){
	const gchar *c = self->app != NULL ? lattice_theme_get_color(lattice_app_get_theme(self->app), name) : NULL;

	return c != NULL ? c : fallback;
}

/* @text as markup, the characters at @positions highlighted. */
static void
append_highlighted(
	GString     *out,
	const gchar *text,
	GArray      *positions,
	const gchar *highlight
){
	const gchar *p;
	guint i = 0;
	guint next = 0;

	for (p = text; p != NULL && *p != '\0'; p = g_utf8_next_char(p), i++)
	{
		g_autofree gchar *one = g_markup_escape_text(p, g_utf8_next_char(p) - p);
		gboolean hit = positions != NULL && next < positions->len && g_array_index(positions, guint, next) == i;

		if (hit)
		{
			g_string_append_printf(out, "<span foreground=\"%s\" weight=\"bold\">%s</span>", highlight, one);
			next++;
		}
		else
			g_string_append(out, one);
	}
}

static void
clear_box(
	GtkWidget *box
){
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

/*
 * match_picture:
 *
 * The thumbnail of a sticker's row.  The rows are drawn again at every
 * key: the pictures are kept meanwhile (until the prompt closes), so each
 * is read and decoded once.  A local file or an mxc:// image only (the
 * library lets no other through), decoded off the UI thread.
 */
static GtkWidget *
match_picture(
	LatticeGtkBackend *self,
	const gchar       *image
){
	GtkWidget *picture = NULL;

	if (self->mb_pictures == NULL)
		self->mb_pictures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	if (image != NULL)
		picture = g_hash_table_lookup(self->mb_pictures, image);
	/* free once its old row is gone; the same image twice in view needs two */
	if (picture != NULL && gtk_widget_get_parent(picture) == NULL)
		return picture;
	picture = lattice_gtk_stickers_thumbnail(self, image, MB_STICKER_SIZE);
	if (image == NULL)
		return picture;
	if (g_hash_table_size(self->mb_pictures) >= MB_PICTURES_MAX)
		g_hash_table_remove_all(self->mb_pictures);
	if (!g_hash_table_contains(self->mb_pictures, image))
		g_hash_table_insert(self->mb_pictures, g_strdup(image), g_object_ref_sink(picture));
	return picture;
}

/*
 * stack_match:
 *
 * The touch layout's window is a phone's: the detail goes under the label,
 * each with the whole width, instead of beside it in a column.
 */
static void
stack_match(
	GtkWidget *row,
	GtkWidget *label,
	GtkWidget *detail
){
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

	gtk_label_set_width_chars(GTK_LABEL(label), -1);
	gtk_label_set_max_width_chars(GTK_LABEL(label), -1);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_lines(GTK_LABEL(label), 2);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(lines), label);
	if (detail != NULL)
	{
		gtk_label_set_width_chars(GTK_LABEL(detail), -1);
		gtk_widget_add_css_class(detail, "caption");
		gtk_box_append(GTK_BOX(lines), detail);
	}
	gtk_box_append(GTK_BOX(row), lines);
}

/* The row of match @i: its label, its detail, its number for a click. */
static GtkWidget *
match_row(
	LatticeGtkBackend *self,
	guint              i
){
	LatticeMinibuffer *mb = self->minibuffer;
	const LatticeCandidate *c = lattice_minibuffer_get_match(mb, i);
	const gchar *hl = color(self, "error_color", "#e01b24");
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *label = gtk_label_new(NULL);
	GtkWidget *detail = NULL;
	g_autoptr(GString) markup = g_string_new(NULL);
	LatticeCandidateKind kind = lattice_candidate_get_kind(c);
	gboolean action = kind == LATTICE_CANDIDATE_ACTION;
	gboolean message = kind == LATTICE_CANDIDATE_MESSAGE;

	g_object_set_data(G_OBJECT(row), "lattice-match", GUINT_TO_POINTER(i + 1));
	gtk_widget_add_css_class(row, "lattice-minibuffer-row");
	if (action)
		gtk_widget_add_css_class(row, "lattice-minibuffer-action");
	if ((gint)i == lattice_minibuffer_get_selected(mb))
		gtk_widget_add_css_class(row, "selected");
	if (kind == LATTICE_CANDIDATE_DIRECTORY || kind == LATTICE_CANDIDATE_ROOM)
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name(kind == LATTICE_CANDIDATE_ROOM
		                                                           ? "user-available-symbolic"
		                                                           : "folder-symbolic"));
	if (kind == LATTICE_CANDIDATE_STICKER)
		gtk_box_append(GTK_BOX(row), match_picture(self, lattice_candidate_get_image(c)));
	append_highlighted(markup, lattice_candidate_get_label(c), lattice_minibuffer_get_match_positions(mb, i, FALSE),
	                   hl);
	gtk_label_set_markup(GTK_LABEL(label), markup->str);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	/* an action is read in full, a message as far as the window is wide;
	 * the other matches line up in a column */
	if (message)
	{
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_widget_set_hexpand(label, TRUE);
	}
	else if (!action)
	{
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_label_set_width_chars(GTK_LABEL(label), lattice_candidate_get_detail(c) != NULL ? 32 : -1);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
	}
	gtk_widget_add_css_class(label, "lattice-minibuffer-name");
	if (lattice_candidate_get_detail(c) != NULL)
	{
		g_autoptr(GString) dm = g_string_new(NULL);

		detail = gtk_label_new(NULL);
		append_highlighted(dm, lattice_candidate_get_detail(c), lattice_minibuffer_get_match_positions(mb, i, TRUE), hl);
		gtk_label_set_markup(GTK_LABEL(detail), dm->str);
		gtk_label_set_xalign(GTK_LABEL(detail), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(detail), message ? PANGO_ELLIPSIZE_START : PANGO_ELLIPSIZE_END);
		if (message)
			gtk_label_set_width_chars(GTK_LABEL(detail), 12);
		gtk_widget_set_hexpand(detail, !message);
		gtk_widget_add_css_class(detail, "dim-label");
	}
	if (self->mb_scroller != NULL)
	{
		stack_match(row, label, detail);
		return row;
	}
	gtk_box_append(GTK_BOX(row), label);
	if (detail != NULL)
		gtk_box_append(GTK_BOX(row), detail);
	return row;
}

/* The matches around the selection, the prompt's note, its actions. */
static void
draw_list(
	LatticeGtkBackend *self
){
	LatticeMinibuffer *mb = self->minibuffer;
	gboolean prompt = lattice_minibuffer_get_state(mb) == LATTICE_MINIBUFFER_PROMPT;
	guint n = lattice_minibuffer_get_n_matches(mb);
	guint rows = n - lattice_minibuffer_get_n_actions(mb);
	guint most = self->mb_scroller != NULL ? MB_TOUCH_ROWS
	             : n > 0 && lattice_candidate_get_kind(lattice_minibuffer_get_match(mb, 0)) == LATTICE_CANDIDATE_STICKER
	             ? MB_STICKER_ROWS : MB_ROWS;
	guint first = lattice_minibuffer_get_first_visible(mb, most);
	const gchar *note = lattice_minibuffer_get_note(mb);
	guint i;

	clear_box(self->mb_list);
	clear_box(self->mb_actions);
	gtk_widget_set_visible(self->mb_list, prompt && rows > 0);
	if (self->mb_scroller != NULL)
	{
		const gchar *typed = prompt ? lattice_minibuffer_get_input(mb) : NULL;

		gtk_widget_set_visible(self->mb_scroller, prompt && rows > 0);
		/* other matches: from the best one on */
		if (g_strcmp0(typed, self->mb_typed) != 0)
		{
			g_free(self->mb_typed);
			self->mb_typed = g_strdup(typed);
			gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->mb_scroller)), 0.0);
		}
	}
	gtk_widget_set_visible(self->mb_actions, prompt && n > rows);
	gtk_widget_set_visible(self->mb_note, prompt && note != NULL);
	gtk_label_set_text(GTK_LABEL(self->mb_note), note != NULL ? note : "");
	for (i = first; i < rows && i < first + most; i++)
		gtk_box_append(GTK_BOX(self->mb_list), match_row(self, i));
	for (i = rows; i < n; i++)
		gtk_box_append(GTK_BOX(self->mb_actions), match_row(self, i));
	if (!prompt)
		g_clear_pointer(&self->mb_pictures, g_hash_table_unref);
}

/*
 * on_match_released:
 *
 * A click on a match or an action chooses it, as RET on it does.  The
 * gesture is on the box: choosing draws the rows again, which must not
 * take the gesture's own widget away.
 */
static void
on_match_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *box = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	GtkWidget *at;

	(void)n_press;
	if (self->minibuffer == NULL || lattice_gtk_is_locked(self))
		return;
	for (at = gtk_widget_pick(box, x, y, GTK_PICK_DEFAULT); at != NULL && at != box; at = gtk_widget_get_parent(at))
	{
		guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(at), "lattice-match"));

		if (index > 0)
		{
			lattice_minibuffer_choose(self->minibuffer, index - 1);
			return;
		}
	}
}

static void
add_match_click(
	LatticeGtkBackend *self,
	GtkWidget         *box
){
	GtkGesture *click = gtk_gesture_click_new();

	g_signal_connect(click, "released", G_CALLBACK(on_match_released), self);
	gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(click));
}

/* The status line: the prompt and input, the keys so far, or a message. */
static void
draw_status(
	LatticeGtkBackend *self
){
	LatticeMinibuffer *mb = self->minibuffer;
	g_autoptr(GString) markup = g_string_new(NULL);
	const gchar *accent = color(self, "accent_color", "#3584e4");
	const gchar *message = lattice_minibuffer_get_message(mb);

	switch (lattice_minibuffer_get_state(mb))
	{
	case LATTICE_MINIBUFFER_PROMPT:
	{
		g_autofree gchar *prompt = g_markup_escape_text(lattice_minibuffer_get_prompt(mb), -1);
		const gchar *input = lattice_minibuffer_get_input(mb);
		const gchar *at = g_utf8_offset_to_pointer(input, lattice_minibuffer_get_cursor(mb));
		g_autofree gchar *before = g_markup_escape_text(input, at - input);
		g_autofree gchar *after = g_markup_escape_text(at, -1);

		g_string_append_printf(markup, "<span foreground=\"%s\" weight=\"bold\">%s</span> %s"
		                       "<span foreground=\"%s\">\xe2\x96\x8f</span>%s", accent, prompt, before, accent, after);
		if (message != NULL)
		{
			g_autofree gchar *m = g_markup_escape_text(message, -1);

			g_string_append_printf(markup, "   <span alpha=\"60%%\">[%s]</span>", m);
		}
		break;
	}
	case LATTICE_MINIBUFFER_ECHO:
	{
		g_autofree gchar *seq = g_markup_escape_text(lattice_minibuffer_get_sequence(mb), -1);

		g_string_append_printf(markup, "<span foreground=\"%s\" weight=\"bold\">%s-</span>", accent, seq);
		break;
	}
	case LATTICE_MINIBUFFER_MESSAGE:
	{
		g_autofree gchar *m = g_markup_escape_text(message, -1);

		g_string_append(markup, m);
		break;
	}
	case LATTICE_MINIBUFFER_HIDDEN:
	default:
		break;
	}
	gtk_label_set_markup(GTK_LABEL(self->mb_status), markup->str);
}

/* The hint line: key / what it does, the key in the accent colour. */
static void
draw_hints(
	LatticeGtkBackend *self
){
	GPtrArray *hints = lattice_minibuffer_get_hints(self->minibuffer);
	g_autoptr(GString) markup = g_string_new(NULL);
	const gchar *accent = color(self, "accent_color", "#3584e4");
	const gchar *prefix = color(self, "lattice_link", "#1c71d8");
	guint i;

	for (i = 0; hints != NULL && i < hints->len; i++)
	{
		LatticeKeyHint *h = g_ptr_array_index(hints, i);
		g_autofree gchar *key = g_markup_escape_text(lattice_key_hint_get_key(h), -1);
		g_autofree gchar *what = g_markup_escape_text(lattice_key_hint_get_description(h) != NULL
		                                              ? lattice_key_hint_get_description(h) : "", -1);

		/* a no-break space keeps each pair on one line */
		g_string_append_printf(markup, "%s<span foreground=\"%s\" weight=\"bold\">%s</span>\xc2\xa0", i > 0 ? "    " : "",
		                       accent, key);
		if (lattice_key_hint_get_is_prefix(h))
			g_string_append_printf(markup, "<span foreground=\"%s\">%s</span>", prefix, what);
		else
			g_string_append_printf(markup, "<span alpha=\"70%%\">%s</span>", what);
	}
	gtk_label_set_markup(GTK_LABEL(self->mb_hints), markup->str);
	/* a finger has no RET and no C-g: buttons say it there */
	gtk_widget_set_visible(self->mb_hints, markup->len > 0 && self->mb_buttons == NULL);
	if (self->mb_buttons != NULL)
		gtk_widget_set_visible(self->mb_buttons,
		                       lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT);
}

/*
 * follow_prompt:
 *
 * The touch layout: a prompt takes the focus from the field that had it.
 * Its cursor handle floats over the whole window, the prompt's buttons
 * too, and took their taps.  What is typed goes to the prompt whoever has
 * the focus, but the on-screen keyboard is there for a text field only:
 * one that nobody sees, at once when there is something to type, and for a
 * list (which wants the room) when the line is tapped.  Afterwards the
 * field has it back.
 */
static void
follow_prompt(
	LatticeGtkBackend *self,
	gboolean           open
){
	GtkWidget *before;

	if (self->mb_keys == NULL || open == self->mb_prompting)
		return;
	self->mb_prompting = open;
	if (open)
	{
		g_set_weak_pointer(&self->mb_before, gtk_root_get_focus(GTK_ROOT(self->window)));
		if (!lattice_minibuffer_get_require_match(self->minibuffer))
			gtk_widget_grab_focus(self->mb_keys);
		else
			gtk_window_set_focus(GTK_WINDOW(self->window), NULL);
		return;
	}
	before = self->mb_before;
	g_clear_weak_pointer(&self->mb_before);
	/* unless the answer went somewhere else already (a room, a dialog) */
	if (gtk_root_get_focus(GTK_ROOT(self->window)) == self->mb_keys)
		gtk_window_set_focus(GTK_WINDOW(self->window), NULL);
	if (before != NULL && gtk_widget_get_mapped(before) && gtk_root_get_focus(GTK_ROOT(self->window)) == NULL &&
	    adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) == NULL)
		gtk_widget_grab_focus(before);
}

static void
on_minibuffer_changed(
	LatticeMinibuffer *mb,
	gpointer           user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->mb_root == NULL)
		return;
	follow_prompt(self, lattice_minibuffer_get_state(mb) == LATTICE_MINIBUFFER_PROMPT);
	gtk_widget_set_visible(self->mb_root, lattice_minibuffer_get_state(mb) != LATTICE_MINIBUFFER_HIDDEN);
	draw_list(self);
	draw_status(self);
	draw_hints(self);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* A GDK key's canonical name, or NULL (a bare modifier). */
gchar *
lattice_gtk_key_name(
	guint           keyval,
	GdkModifierType state
){
	gunichar ch = gdk_keyval_to_unicode(keyval);
	LatticeKeyModifiers mods = LATTICE_KEY_NONE;

	if (state & GDK_CONTROL_MASK)
		mods |= LATTICE_KEY_CTRL;
	if (state & GDK_ALT_MASK)
		mods |= LATTICE_KEY_ALT;
	if (state & GDK_SHIFT_MASK)
		mods |= LATTICE_KEY_SHIFT;
	if (state & GDK_SUPER_MASK)
		mods |= LATTICE_KEY_SUPER;
	/* Return, Tab, BackSpace and Escape map to control codes: by name */
	if (ch < 0x20 || ch == 0x7f)
		ch = 0;
	return lattice_key_name(ch, gdk_keyval_name(keyval), mods);
}

/* Whether a text widget has the keyboard (the composer, a search entry). */
static gboolean
is_typing(
	LatticeGtkBackend *self
){
	GtkWidget *focus = self->window != NULL ? gtk_root_get_focus(GTK_ROOT(self->window)) : NULL;

	return focus != NULL && (GTK_IS_TEXT_VIEW(focus) || GTK_IS_TEXT(focus) || GTK_IS_EDITABLE(focus));
}

static void
on_clipboard_text(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);

	if (text != NULL && self->minibuffer != NULL)
		lattice_minibuffer_insert(self->minibuffer, text);
	g_object_unref(self);
}

/*
 * copy_selection:
 *
 * The text selected in the widget with the keyboard (a message's label,
 * the composer, an entry) onto the clipboard.  Returns how many
 * characters were copied: 0 when nothing is selected (then nothing is
 * touched).
 */
static glong
copy_selection(
	LatticeGtkBackend *self
){
	GtkWidget *focus;
	g_autofree gchar *text = NULL;
	gint start = 0;
	gint end = 0;

	focus = self->window != NULL ? gtk_root_get_focus(GTK_ROOT(self->window)) : NULL;
	if (focus == NULL)
		return 0;
	if (GTK_IS_LABEL(focus) && gtk_label_get_selection_bounds(GTK_LABEL(focus), &start, &end) && end > start)
	{
		/* character offsets into the label's text (markup removed) */
		const gchar *all = gtk_label_get_text(GTK_LABEL(focus));
		glong length = g_utf8_strlen(all, -1);
		const gchar *from = g_utf8_offset_to_pointer(all, MIN(start, length));
		const gchar *to = g_utf8_offset_to_pointer(all, MIN(end, length));

		text = g_strndup(from, (gsize)(to - from));
	}
	else if (GTK_IS_TEXT_VIEW(focus))
	{
		GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(focus));
		GtkTextIter a;
		GtkTextIter b;

		if (gtk_text_buffer_get_selection_bounds(buffer, &a, &b))
			text = gtk_text_buffer_get_text(buffer, &a, &b, FALSE);
	}
	else if (GTK_IS_EDITABLE(focus) && gtk_editable_get_selection_bounds(GTK_EDITABLE(focus), &start, &end))
		text = gtk_editable_get_chars(GTK_EDITABLE(focus), start, end);
	if (text == NULL || *text == '\0')
		return 0;
	gdk_clipboard_set_text(gtk_widget_get_clipboard(self->window), text);
	return g_utf8_strlen(text, -1);
}

/**
 * lattice_gtk_run_command:
 * @self: the backend
 * @command: a command and its arguments, as after M-x
 *
 * Runs @command for the focused pane's room: what a key, a button or a
 * menu runs is about the room on show, not the one of the last key.
 */
void
lattice_gtk_run_command(
	LatticeGtkBackend *self,
	const gchar       *command
){
	lattice_commands_set_room_id(self->commands, self->chat != NULL ? self->chat->room_id : NULL);
	lattice_commands_run(self->commands, command);
}

/**
 * lattice_gtk_keys_feed_name:
 * @self: the backend
 * @key: a key's canonical name
 * @typing: whether a text widget has the keyboard
 *
 * One key through the prompt, then the keymap (also what make
 * gui-smoke types with).
 *
 * Returns: whether the key was taken
 */
gboolean
lattice_gtk_keys_feed_name(
	LatticeGtkBackend *self,
	const gchar       *key,
	gboolean           typing
){
	g_autofree gchar *command = NULL;

	if (key == NULL || self->minibuffer == NULL)
		return FALSE;
	/* locked: no key reaches the prompt or the keymap (the lock page's
	 * entry gets its keys from GTK, not from here) */
	if (lattice_gtk_is_locked(self))
		return FALSE;
	if (lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
	{
		if (strcmp(key, "C-y") == 0)
		{
			gdk_clipboard_read_text_async(gtk_widget_get_clipboard(self->window), NULL, on_clipboard_text,
			                              g_object_ref(self));
			return TRUE;
		}
		return lattice_minibuffer_handle_key(self->minibuffer, key);
	}
	/*
	 * y on selected message text copies it (yank, as in vim), in the
	 * profiles where Ctrl+C starts a key sequence instead of copying
	 * (doom, emacs; in none Ctrl+C copies as everywhere else).
	 * Not while typing: y is a letter there.  Without a selection the
	 * key goes on (doom's normal state binds y to copy-selection too).
	 */
	if (!typing && strcmp(key, "y") == 0 && lattice_keymap_get_pending(self->keymap) == NULL &&
	    (lattice_keymap_get_profile(self->keymap) == LATTICE_KEYMAP_PROFILE_DOOM ||
	     lattice_keymap_get_profile(self->keymap) == LATTICE_KEYMAP_PROFILE_EMACS))
	{
		glong copied = copy_selection(self);

		if (copied > 0)
		{
			g_autofree gchar *text = g_strdup_printf("Copied %ld character%s", copied, copied == 1 ? "" : "s");

			lattice_minibuffer_message(self->minibuffer, text);
			return TRUE;
		}
	}
	/* a count before a key in the normal state: 5k, 12 C-e */
	if (!typing && lattice_keymap_get_pending(self->keymap) == NULL &&
	    lattice_keymap_is_modal(self->keymap) && key[0] >= '0' &&
	    key[0] <= '9' && key[1] == '\0' && (key[0] != '0' || self->key_count > 0))
	{
		g_autofree gchar *shown = NULL;

		self->key_count = MIN(self->key_count * 10 + (guint)(key[0] - '0'), 9999u);
		shown = g_strdup_printf("%u", self->key_count);
		lattice_minibuffer_echo(self->minibuffer, shown, NULL);
		return TRUE;
	}
	switch (lattice_keymap_feed(self->keymap, key, typing, &command))
	{
	case LATTICE_KEY_RESULT_PENDING:
	{
		g_autoptr(GPtrArray) hints = lattice_keymap_get_continuations(self->keymap, typing);

		lattice_minibuffer_echo(self->minibuffer, lattice_keymap_get_pending(self->keymap), hints);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_COMMAND:
	{
		guint count = self->key_count;

		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		/* the motions take the count; other commands ignore it */
		if (count > 1 && (g_str_has_prefix(command, "select-") || g_str_has_prefix(command, "scroll-")))
		{
			g_autofree gchar *counted = g_strdup_printf("%s %u", command, count);

			lattice_gtk_run_command(self, counted);
		}
		else
			lattice_gtk_run_command(self, command);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_QUIT:
		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, "Quit");
		return TRUE;
	case LATTICE_KEY_RESULT_UNDEFINED:
	{
		self->key_count = 0;
		g_autofree gchar *text = g_strdup_printf("%s is undefined", command);

		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, text);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_PASS:
	default:
		self->key_count = 0;
		return FALSE;
	}
}

static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *key = NULL;

	(void)controller;
	(void)keycode;
	/* a dialog has its own keys (the viewer, preferences, ...) */
	if (adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window)) != NULL)
		return FALSE;
	/* a phone's Back is no key to type with: it closes the prompt */
	if (keyval == GDK_KEY_Back && lattice_gtk_is_touch())
		return FALSE;
	key = lattice_gtk_key_name(keyval, state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK | GDK_SUPER_MASK));
	return lattice_gtk_keys_feed_name(self, key, is_typing(self));
}

/*
 * on_key_bubbled:
 *
 * Escape that nobody took (the composer had no reply, edit or
 * completion to cancel): in the modal profiles (doom, vim), the normal state: the
 * transcript of the composer's own pane gets the keyboard (the thread's,
 * from the thread's composer: j / k then move in the thread).
 */
static gboolean
on_key_bubbled(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkBackend *self = user_data;

	(void)controller;
	(void)keycode;
	if (keyval != GDK_KEY_Escape || (state & (GDK_CONTROL_MASK | GDK_ALT_MASK)) != 0 || self->chat == NULL ||
	    !lattice_keymap_is_modal(self->keymap) || !is_typing(self))
		return FALSE;
	{
		GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(self->window));
		LatticeGtkChat *thread = lattice_gtk_threads_get_chat(self);
		LatticeGtkChat *pane;

		self->cursor_in_thread = thread != NULL && focus != NULL && gtk_widget_is_ancestor(focus, thread->root);
		pane = self->cursor_in_thread ? thread : self->chat;
		/* the transcript takes the keyboard; failing that (it cannot be
		 * focused now), nothing keeps it: never the composer */
		gtk_widget_set_focusable(GTK_WIDGET(pane->view), TRUE);
		if (!gtk_widget_grab_focus(GTK_WIDGET(pane->view)))
			gtk_root_set_focus(GTK_ROOT(self->window), NULL);
	}
	lattice_minibuffer_message(self->minibuffer, "-- NORMAL --");
	return TRUE;
}

/* ── the GTK commands ────────────────────────────────────────────────── */

/* The focused pane's transcript scrolled by @pages of its height
 * (negative: up). */
static void
scroll_by(
	LatticeGtkBackend *self,
	gdouble            pages
){
	GtkAdjustment *adj;

	if (self->chat == NULL)
		return;
	adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller));
	lattice_gtk_chat_smooth_stop(self->chat);
	lattice_gtk_chat_reader_scrolls(self->chat);
	gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + pages * gtk_adjustment_get_page_size(adj));
}

/* @lines lines of the transcript's text (negative: up), gliding: vim's
 * C-e / C-y, a line and a half at a time */
static void
scroll_lines(
	LatticeGtkBackend *self,
	gdouble            lines
){
	LatticeGtkChat *chat = lattice_gtk_cursor_pane(self);
	PangoFontMetrics *metrics;
	gdouble height;

	if (chat == NULL)
		return;
	metrics = pango_context_get_metrics(gtk_widget_get_pango_context(chat->scroller), NULL, NULL);
	height = (gdouble)pango_font_metrics_get_height(metrics) / PANGO_SCALE;
	pango_font_metrics_unref(metrics);
	if (height < 8.0)
		height = 20.0;
	lattice_gtk_chat_smooth_scroll(chat, lines * height);
}

static void
cmd_scroll(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = g_object_get_data(G_OBJECT(commands), "lattice-backend");
	const gchar *how = user_data;
	/* a count (5 C-e) repeats it */
	gdouble count = argument != NULL ? CLAMP(g_ascii_strtod(argument, NULL), 1.0, 9999.0) : 1.0;

	if (self == NULL || self->chat == NULL)
		return;
	if (strcmp(how, "down") == 0)
		scroll_by(self, 0.15 * count);
	else if (strcmp(how, "up") == 0)
		scroll_by(self, -0.15 * count);
	else if (strcmp(how, "line-down") == 0)
		scroll_lines(self, 1.5 * count);
	else if (strcmp(how, "line-up") == 0)
		scroll_lines(self, -1.5 * count);
	else if (strcmp(how, "half-down") == 0)
		scroll_by(self, 0.5 * count);
	else if (strcmp(how, "half-up") == 0)
		scroll_by(self, -0.5 * count);
	else if (strcmp(how, "top") == 0)
	{
		lattice_gtk_chat_leave_bottom(self->chat);
		lattice_gtk_chat_reader_scrolls(self->chat);
		gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->chat->scroller)), 0.0);
	}
	else
		lattice_gtk_chat_scroll_to_bottom(self->chat);
}

/* A command that activates an application action ("app.preferences"). */
static void
cmd_action(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = g_object_get_data(G_OBJECT(commands), "lattice-backend");
	const gchar *action = user_data;

	(void)argument;
	if (self == NULL)
		return;
	if (g_str_has_prefix(action, "app."))
		g_action_group_activate_action(G_ACTION_GROUP(self->adw_app), action + 4, NULL);
	else
		gtk_widget_activate_action(self->window, action, NULL);
}

#define BACKEND(commands) ((LatticeGtkBackend *)g_object_get_data(G_OBJECT(commands), "lattice-backend"))

static void
cmd_send(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->chat != NULL)
		lattice_gtk_composer_send(self->chat);
}

static void
cmd_held(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && !lattice_gtk_held_show(self))
		lattice_minibuffer_message(self->minibuffer, "Every message was sent");
}

static void
cmd_clear(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self == NULL || self->chat == NULL)
		return;
	lattice_gtk_composer_set_text(self->chat, "");
	lattice_minibuffer_message(self->minibuffer, "Cleared");
}

static void
cmd_focus_composer(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	/* on the dashboard, a (i, o) adds a widget */
	if (self != NULL && lattice_gtk_dashboard_key(self, "add"))
		return;
	/* the composer of the pane the keys act on (the thread's, in one) */
	if (self != NULL && lattice_gtk_cursor_pane(self) != NULL)
		lattice_gtk_composer_focus(lattice_gtk_cursor_pane(self));
}

static void
cmd_room_step(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	if (self != NULL)
		lattice_gtk_sidebar_move(self, GPOINTER_TO_INT(user_data));
}

static void
cmd_search_rooms(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_gtk_sidebar_focus_search(self);
}

static void
cmd_room_settings(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_room_settings_show(self, self->chat->room_id);
	else if (self != NULL)
		lattice_minibuffer_message(self->minibuffer, "Open a room first");
}

static void
cmd_room_info(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_room_info_toggle(self);
	else if (self != NULL)
		lattice_minibuffer_message(self->minibuffer, "Open a room first");
}

/* the room info's entries by name: room-people, room-files, ... */
static void
cmd_room_entry(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	if (self == NULL || self->chat == NULL || self->chat->room_id == NULL)
	{
		if (self != NULL)
			lattice_minibuffer_message(self->minibuffer, "Open a room first");
		return;
	}
	lattice_gtk_room_info_show(self);
	lattice_gtk_room_info_activate(self, (LatticeRoomSidebarEntryKind)GPOINTER_TO_INT(user_data));
}

static void
cmd_dashboard(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	const gchar *what = user_data;

	(void)argument;
	if (self == NULL)
		return;
	if (strcmp(what, "home") == 0)
		lattice_gtk_show_home(self);
	else if (strcmp(what, "add") == 0)
		/* in a room: its sidebar; else the dashboard */
		lattice_gtk_widget_add_show(self, self->chat != NULL ? self->chat->room_id : NULL);
	else if (strcmp(what, "refresh") == 0)
		lattice_gtk_dashboard_refresh_all(self);
	else if (strcmp(what, "edit") == 0)
	{
		lattice_gtk_show_home(self);
		lattice_gtk_dashboard_toggle_edit(self);
	}
	else if (strcmp(what, "next") == 0)
	{
		lattice_gtk_show_home(self);
		lattice_gtk_dashboard_next(self);
	}
	else if (strcmp(what, "reset") == 0)
	{
		lattice_dashboard_reset(lattice_app_get_dashboard(self->app));
		lattice_minibuffer_message(self->minibuffer, "The dashboards are back to the default");
	}
}

static void
cmd_threads(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_gtk_threads_toggle(self);
}

static void
cmd_close_others(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	g_autoptr(GPtrArray) others = NULL;
	guint i;

	(void)argument;
	(void)user_data;
	if (self == NULL || self->panes == NULL)
		return;
	others = g_ptr_array_new();
	for (i = 0; i < self->panes->len; i++)
		if (g_ptr_array_index(self->panes, i) != self->chat)
			g_ptr_array_add(others, g_ptr_array_index(self->panes, i));
	for (i = 0; i < others->len; i++)
		lattice_gtk_tiles_close(self, g_ptr_array_index(others, i));
}

/* split-right / split-below: a room beside the focused one. */
typedef struct
{
	LatticeGtkBackend *self;
	gchar             *layout;
} Split;

static void
split_free(
	gpointer p
){
	Split *s = p;

	g_object_unref(s->self);
	g_free(s->layout);
	g_free(s);
}

static void
on_split_room(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Split *s = user_data;

	if (value == NULL || candidate == NULL)
		return;
	g_action_group_activate_action(G_ACTION_GROUP(s->self->adw_app), "tile-layout", g_variant_new_string(s->layout));
	lattice_gtk_tiles_open(s->self, value, s->self->chat);
}

static void
cmd_split(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	g_autoptr(GPtrArray) rooms = NULL;
	Split *s;

	(void)argument;
	if (self == NULL)
		return;
	rooms = lattice_commands_room_candidates(commands);
	s = g_new0(Split, 1);
	s->self = g_object_ref(self);
	s->layout = g_strdup(user_data);
	lattice_minibuffer_read(self->minibuffer, strcmp(user_data, "rows") == 0 ? "Room below:" : "Room beside:", NULL,
	                        rooms, NULL, NULL, NULL, TRUE, on_split_room, s, split_free);
}

static void
cmd_edit_in_editor(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_composer_edit_externally(self->chat);
}

/* copy-selection (y, M-w): the selected text onto the clipboard. */
static void
cmd_copy_selection(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	glong copied;
	g_autofree gchar *text = NULL;

	(void)argument;
	(void)user_data;
	if (self == NULL)
		return;
	copied = copy_selection(self);
	if (copied == 0)
		text = g_strdup("Nothing selected: select text in a message first");
	else
		text = g_strdup_printf("Copied %ld character%s", copied, copied == 1 ? "" : "s");
	lattice_minibuffer_message(self->minibuffer, text);
}

/* select-next / select-previous [COUNT] (j / k), select-first / select-last
 * (g g / G), select-none (Escape), thread-enter / thread-leave (l / h) */
static void
cmd_select(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	const gchar *how = user_data;
	gint count = argument != NULL ? (gint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 9999) : 1;

	if (self == NULL)
		return;
	/* on the dashboard the same keys move between widgets */
	if (lattice_gtk_dashboard_key(self, strcmp(how, "next") == 0 ? "down" : strcmp(how, "previous") == 0 ? "up"
	                                    : strcmp(how, "thread-enter") == 0 ? "right"
	                                    : strcmp(how, "thread-leave") == 0 ? "left" : how))
		return;
	if (strcmp(how, "next") == 0)
		lattice_gtk_cursor_move(self, count);
	else if (strcmp(how, "previous") == 0)
		lattice_gtk_cursor_move(self, -count);
	else if (strcmp(how, "first") == 0)
		lattice_gtk_cursor_ends(self, FALSE);
	else if (strcmp(how, "last") == 0)
		lattice_gtk_cursor_ends(self, TRUE);
	else if (strcmp(how, "none") == 0)
		lattice_gtk_cursor_clear(lattice_gtk_cursor_pane(self));
	else if (strcmp(how, "thread-enter") == 0)
		lattice_gtk_cursor_enter_thread(self);
	else if (strcmp(how, "thread-leave") == 0)
		lattice_gtk_cursor_leave_thread(self);
}

/*
 * message-reply, message-edit, ... : the message menu's entry on the
 * selected message (j / k).  Without one, reply and edit act on the
 * newest message as before (reply-last, edit-last); copy copies the
 * selected text, if any, before the message.
 */
static void
cmd_on_message(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);
	const gchar *action = user_data;
	LatticeGtkChat *chat;
	LatticeTimelineItem *item;
	LatticeRoom *room;

	(void)argument;
	if (self == NULL)
		return;
	/* on the dashboard: RET and e its settings, r refresh, d d remove */
	if ((strcmp(action, "menu") == 0 || strcmp(action, "edit") == 0) && lattice_gtk_dashboard_key(self, "settings"))
		return;
	if (strcmp(action, "reply") == 0 && lattice_gtk_dashboard_key(self, "refresh"))
		return;
	if (strcmp(action, "remove") == 0 && lattice_gtk_dashboard_key(self, "remove"))
		return;
	if (strcmp(action, "copy-markdown") == 0 && copy_selection(self) > 0)
	{
		lattice_minibuffer_message(self->minibuffer, "Copied the selected text");
		return;
	}
	chat = lattice_gtk_cursor_pane(self);
	item = lattice_gtk_cursor_item(self);
	if (item == NULL)
	{
		if (strcmp(action, "reply") == 0)
			lattice_gtk_run_command(self, "reply-last");
		else if (strcmp(action, "edit") == 0)
			lattice_gtk_run_command(self, "edit-last");
		else
			lattice_minibuffer_message(self->minibuffer, "Select a message first (j / k)");
		return;
	}
	if (strcmp(action, "menu") == 0)
	{
		GtkWidget *row = lattice_gtk_cursor_row(chat);
		GtkWidget *menu = lattice_gtk_chat_show_menu(chat, item, row != NULL ? row : chat->overlay, 48.0, 8.0);

		/* kept (weakly) while it is open */
		if (chat->menu != NULL)
			g_object_remove_weak_pointer(G_OBJECT(chat->menu), (gpointer *)&chat->menu);
		chat->menu = menu;
		if (menu != NULL)
			g_object_add_weak_pointer(G_OBJECT(menu), (gpointer *)&chat->menu);
		return;
	}
	if (strcmp(action, "link") == 0)
	{
		const gchar *users[3] = { lattice_timeline_item_get_sender_id(item),
		                          lattice_app_get_own_user_id(self->app), NULL };
		g_autofree gchar *link = lattice_permalink_for_event(chat->room_id, lattice_timeline_item_get_event_id(item),
		                                                     (const gchar * const *)users);

		if (link == NULL)
		{
			lattice_minibuffer_message(self->minibuffer, "This message has no link yet");
			return;
		}
		gdk_clipboard_set_text(gtk_widget_get_clipboard(self->window), link);
		lattice_minibuffer_message(self->minibuffer, "Copied the link");
		return;
	}
	if (strcmp(action, "pin") == 0)
	{
		room = lattice_app_get_room(self->app, chat->room_id);
		if (room != NULL && lattice_room_is_pinned(room, lattice_timeline_item_get_event_id(item)))
			action = "unpin";
	}
	if (strcmp(action, "edit") == 0 &&
	    (chat->controller == NULL || !lattice_chat_controller_can_edit(chat->controller, item)))
	{
		lattice_minibuffer_message(self->minibuffer, "Only your own messages can be edited");
		return;
	}
	if (strcmp(action, "remove") == 0 &&
	    (chat->controller == NULL || !lattice_chat_controller_can_redact(chat->controller, item)))
	{
		lattice_minibuffer_message(self->minibuffer, "You cannot remove this message");
		return;
	}
	lattice_gtk_message_action(chat, item, action, lattice_gtk_cursor_row(chat));
}

static void
cmd_keyboard_quit(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self == NULL)
		return;
	lattice_keymap_reset(self->keymap);
	if (self->chat != NULL)
		lattice_gtk_composer_cancel(self->chat);
	lattice_minibuffer_message(self->minibuffer, "Quit");
}

/* ── the library's requests ──────────────────────────────────────────── */

static gboolean
focus_composer_idle(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->chat != NULL && self->chat->room_id != NULL)
		lattice_gtk_composer_focus(self->chat);
	g_object_unref(self);
	return G_SOURCE_REMOVE;
}

static void
on_open_room(
	LatticeCommands *commands,
	const gchar     *room_id,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)commands;
	/* a room in another pane: focus that pane; else open it here */
	if (lattice_gtk_tiles_find(self, room_id) != NULL)
		lattice_gtk_tiles_focus(self, lattice_gtk_tiles_find(self, room_id));
	else
		lattice_gtk_sidebar_select_room(self, room_id);
	g_idle_add(focus_composer_idle, g_object_ref(self));
}

/* A search result chosen: its room, scrolled to it. */
static void
on_open_event(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *event_id,
	gint64           ts_ms,
	gpointer         user_data
){
	(void)commands;
	lattice_gtk_query_jump(user_data, room_id, event_id, ts_ms);
}

/* message-actions (M-x): Copy text (as ...), Copy link, Share */
static void
on_copy_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)commands;
	if (self->window != NULL)
		gdk_clipboard_set_text(gtk_widget_get_clipboard(self->window), text);
}

/*
 * lattice_gtk_show_text:
 *
 * @text to read and select, in a dialog titled @title: View source,
 * Share (message-actions), a plugin's answer (lattice.show()).
 */
void
lattice_gtk_show_text(
	LatticeGtkBackend *self,
	const gchar       *title,
	const gchar       *text
){
	AdwDialog *dialog;
	GtkWidget *scroller;
	GtkWidget *label;

	if (self->window == NULL)
		return;
	label = gtk_label_new(text);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "monospace");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 420);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), label);
	dialog = adw_alert_dialog_new(title, NULL);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), scroller);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_set_content_width(dialog, 600);
	adw_dialog_present(dialog, self->window);
}

/* message-actions (M-x): View source, Share */
static void
on_show_text(
	LatticeCommands *commands,
	const gchar     *title,
	const gchar     *text,
	gpointer         user_data
){
	(void)commands;
	lattice_gtk_show_text(user_data, title, text);
}

/* message-actions (M-x): Reply in thread */
static void
on_open_thread(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *root_id,
	gpointer         user_data
){
	(void)commands;
	lattice_gtk_threads_open(user_data, room_id, root_id);
}

static gboolean
on_propose_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_gtk_query_propose(user_data, query);
	return TRUE;
}

static void
on_open_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_gtk_query_open(user_data, query);
}

static void
on_attach_file(
	LatticeCommands *commands,
	const gchar     *path,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)commands;
	if (self->chat == NULL)
		return;
	lattice_gtk_composer_attach_path(self->chat, path);
	lattice_gtk_composer_focus(self->chat);
}

static void
on_focus_composer(
	LatticeCommands *commands,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)commands;
	if (self->chat != NULL)
		lattice_gtk_composer_focus(self->chat);
}

static void
on_composer_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)commands;
	if (self->chat == NULL)
		return;
	lattice_gtk_composer_set_text(self->chat, text);
	lattice_gtk_composer_focus(self->chat);
}

/* ── set up ──────────────────────────────────────────────────────────── */

/*
 * Ctrl+F, in every profile and also while writing: search the open room,
 * where desktop applications have their search.  The none profile has it
 * in the library already (for the terminal too); doom, emacs and vim get
 * it here, in GTK only: in their terminal Ctrl+F is the line editor's and
 * the pager's.
 */
static void
bind_desktop_keys(
	LatticeGtkBackend *self
){
	lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-f", "search-room", NULL);
}

/* The user's keys.bindings, over everything. */
static void
bind_user_keys(
	LatticeGtkBackend *self
){
	g_auto(GStrv) lines = lattice_config_get_string_list(lattice_app_get_config(self->app), "keys.bindings");
	guint i;

	for (i = 0; lines != NULL && lines[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_keymap_bind_from_string(self->keymap, lines[i], &error))
			g_warning("keys.bindings: %s", error->message);
	}
}

/* The profile (ui.keymap), the frontend's keys, the user's keys. */
static void
apply_profile(
	LatticeGtkBackend *self
){
	g_autofree gchar *profile = lattice_config_get_string(lattice_app_get_config(self->app), "ui.keymap");
	g_autoptr(LatticeKeymap) fresh = lattice_keymap_new(lattice_keymap_profile_from_string(profile));
	LatticeKeymap *old = self->keymap;

	/* a new keymap: the frontend's normal keys depend on the profile */
	self->keymap = g_steal_pointer(&fresh);
	lattice_keymap_bind_messages(self->keymap);
	bind_desktop_keys(self);
	bind_user_keys(self);
	if (old != NULL)
		g_object_unref(old);
}

static void
on_keymap_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	(void)config;
	(void)key;
	lattice_gtk_keys_free(self);
	(void)lattice_gtk_keys_init(self);
}

static void
register_gtk_commands(
	LatticeGtkBackend *self
){
	LatticeCommands *c = self->commands;

	g_object_set_data(G_OBJECT(c), "lattice-backend", self);
	lattice_commands_register(c, "held-messages", "Messages an earlier run did not send: send or discard them", cmd_held,
	                          NULL, NULL);
	lattice_commands_register(c, "send-message", "Send what is in the composer", cmd_send, NULL, NULL);
	lattice_commands_register(c, "clear-message", "Clear the composer", cmd_clear, NULL, NULL);
	lattice_commands_register(c, "focus-composer", "Write: the composer takes the keyboard", cmd_focus_composer, NULL,
	                          NULL);
	lattice_commands_register(c, "scroll-down", "Scroll the transcript down a little", cmd_scroll, "down", NULL);
	lattice_commands_register(c, "scroll-up", "Scroll the transcript up a little", cmd_scroll, "up", NULL);
	lattice_commands_register(c, "scroll-line-down", "Scroll down one line (vim C-e)", cmd_scroll, "line-down", NULL);
	lattice_commands_register(c, "scroll-line-up", "Scroll up one line (vim C-y)", cmd_scroll, "line-up", NULL);
	lattice_commands_register(c, "scroll-half-down", "Scroll down half a page", cmd_scroll, "half-down", NULL);
	lattice_commands_register(c, "scroll-half-up", "Scroll up half a page", cmd_scroll, "half-up", NULL);
	lattice_commands_register(c, "scroll-top", "Scroll to the oldest message loaded", cmd_scroll, "top", NULL);
	lattice_commands_register(c, "scroll-bottom", "Scroll to the newest message", cmd_scroll, "bottom", NULL);
	lattice_commands_register(c, "next-room", "The next room in the list", cmd_room_step, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "previous-room", "The previous room in the list", cmd_room_step,
	                          GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "search-rooms", "Search the room list", cmd_search_rooms, NULL, NULL);
	lattice_commands_register(c, "room-info", "Show or hide the room info pane (members, pins, files, widgets)",
	                          cmd_room_info, NULL, NULL);
	lattice_commands_register(c, "room-people", "The room's members (room info)", cmd_room_entry,
	                          GINT_TO_POINTER(LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE), NULL);
	lattice_commands_register(c, "room-files", "The files sent to the room (room info)", cmd_room_entry,
	                          GINT_TO_POINTER(LATTICE_ROOM_SIDEBAR_ENTRY_FILES), NULL);
	lattice_commands_register(c, "room-polls", "The room's polls (room info)", cmd_room_entry,
	                          GINT_TO_POINTER(LATTICE_ROOM_SIDEBAR_ENTRY_POLLS), NULL);
	lattice_commands_register(c, "room-extensions", "The room's widgets (room info)", cmd_room_entry,
	                          GINT_TO_POINTER(LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS), NULL);
	lattice_commands_register(c, "copy-room-link", "Copy a matrix.to link to the room", cmd_room_entry,
	                          GINT_TO_POINTER(LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK), NULL);
	lattice_commands_register(c, "dashboard", "Home: the dashboard", cmd_dashboard, "home", NULL);
	lattice_commands_register(c, "widget-add", "Add a widget (to this room's sidebar, or the dashboard)",
	                          cmd_dashboard, "add", NULL);
	lattice_commands_register(c, "widget-refresh", "Refresh every widget on the dashboard", cmd_dashboard,
	                          "refresh", NULL);
	lattice_commands_register(c, "dashboard-edit", "Arrange the dashboard (drag widgets)", cmd_dashboard, "edit",
	                          NULL);
	lattice_commands_register(c, "dashboard-next", "The next dashboard", cmd_dashboard, "next", NULL);
	lattice_commands_register(c, "dashboard-reset", "Go back to the default dashboards and sidebar widgets",
	                          cmd_dashboard, "reset", NULL);
	lattice_commands_register(c, "room-settings", "The room's settings and members", cmd_room_settings, NULL, NULL);
	lattice_commands_register(c, "threads", "Show or hide the threads pane", cmd_threads, NULL, NULL);
	lattice_commands_register(c, "split-right", "Open a room beside this one", cmd_split, "columns", NULL);
	lattice_commands_register(c, "split-below", "Open a room below this one", cmd_split, "rows", NULL);
	lattice_commands_register(c, "close-pane", "Close this pane", cmd_action, "app.pane-close", NULL);
	lattice_commands_register(c, "close-other-panes", "Close every other pane", cmd_close_others, NULL, NULL);
	lattice_commands_register(c, "other-pane", "The next pane", cmd_action, "app.pane-next", NULL);
	lattice_commands_register(c, "preferences", "Preferences", cmd_action, "app.preferences", NULL);
	lattice_commands_register(c, "zoom-in", "Zoom in", cmd_action, "app.zoom-in", NULL);
	lattice_commands_register(c, "zoom-out", "Zoom out", cmd_action, "app.zoom-out", NULL);
	lattice_commands_register(c, "zoom-reset", "Zoom to 100 %", cmd_action, "app.zoom-reset", NULL);
	lattice_commands_register(c, "quit", "Close lattice", cmd_action, "app.quit", NULL);
	lattice_commands_register(c, "keyboard-quit", "Cancel: keys, a reply, an edit", cmd_keyboard_quit, NULL, NULL);
	lattice_commands_register(c, "edit-in-editor", "Write the message in $EDITOR (composer.editor)",
	                          cmd_edit_in_editor, NULL, NULL);
	lattice_commands_register(c, "copy-selection", "Copy the selected text to the clipboard",
	                          cmd_copy_selection, NULL, NULL);
	lattice_commands_register(c, "select-next", "Select the next message (j; 5j: five)", cmd_select, "next", NULL);
	lattice_commands_register(c, "select-previous", "Select the previous message (k; 5k: five)", cmd_select,
	                          "previous", NULL);
	lattice_commands_register(c, "select-first", "Select the oldest message loaded (g g)", cmd_select, "first", NULL);
	lattice_commands_register(c, "select-last", "Select the newest message, at the bottom (G)", cmd_select, "last",
	                          NULL);
	lattice_commands_register(c, "select-none", "No message selected", cmd_select, "none", NULL);
	lattice_commands_register(c, "thread-enter", "Into the selected message's thread (l)", cmd_select,
	                          "thread-enter", NULL);
	lattice_commands_register(c, "thread-leave", "Out of the thread, back to the room (h)", cmd_select,
	                          "thread-leave", NULL);
	lattice_commands_register(c, "message-reply", "Reply to the selected message (else the newest)", cmd_on_message,
	                          "reply", NULL);
	lattice_commands_register(c, "message-thread", "Reply in the selected message's thread", cmd_on_message,
	                          "thread", NULL);
	lattice_commands_register(c, "message-edit", "Edit the selected message (yours; else your newest)",
	                          cmd_on_message, "edit", NULL);
	lattice_commands_register(c, "message-react", "React to the selected message", cmd_on_message, "react", NULL);
	lattice_commands_register(c, "message-pin", "Pin or unpin the selected message", cmd_on_message, "pin", NULL);
	lattice_commands_register(c, "message-forward", "Forward the selected message", cmd_on_message, "forward",
	                          NULL);
	lattice_commands_register(c, "message-share", "Share the selected message (link, QR code)", cmd_on_message,
	                          "share", NULL);
	lattice_commands_register(c, "message-copy", "Copy the selected message as Markdown (or the selected text)",
	                          cmd_on_message, "copy-markdown", NULL);
	lattice_commands_register(c, "message-copy-plain", "Copy the selected message as plain text", cmd_on_message,
	                          "copy-plain", NULL);
	lattice_commands_register(c, "message-copy-org", "Copy the selected message as org", cmd_on_message, "copy-org",
	                          NULL);
	lattice_commands_register(c, "message-copy-link", "Copy a link to the selected message", cmd_on_message, "link",
	                          NULL);
	lattice_commands_register(c, "message-source", "The selected message's source", cmd_on_message, "source", NULL);
	lattice_commands_register(c, "message-remove", "Remove the selected message (with a reason)", cmd_on_message,
	                          "remove", NULL);
	lattice_commands_register(c, "message-menu", "Every action on the selected message (RET)", cmd_on_message,
	                          "menu", NULL);
}

static void
on_prompt_ok(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	(void)button;
	if (self->minibuffer != NULL && !lattice_gtk_is_locked(self))
		(void)lattice_gtk_keys_feed_name(self, "RET", FALSE);
}

static void
on_prompt_cancel(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	(void)button;
	if (self->minibuffer != NULL)
		lattice_minibuffer_cancel(self->minibuffer);
}

static void
on_prompt_paste(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	(void)lattice_gtk_keys_feed_name(user_data, "C-y", FALSE);
}

/* A finger on what is typed: the keyboard. */
static void
on_prompt_tapped(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;

	(void)gesture;
	(void)n_press;
	(void)x;
	(void)y;
	if (self->minibuffer != NULL && lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		gtk_widget_grab_focus(self->mb_keys);
}

/* What the touch layout has in the place of the hints. */
static GtkWidget *
prompt_buttons_new(
	LatticeGtkBackend *self
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *cancel = gtk_button_new_with_label("Cancel");
	GtkWidget *paste = gtk_button_new_with_label("Paste");
	GtkWidget *ok = gtk_button_new_with_label("OK");
	GtkGesture *tap = gtk_gesture_click_new();

	gtk_widget_add_css_class(box, "lattice-minibuffer-buttons");
	gtk_widget_add_css_class(ok, "suggested-action");
	gtk_box_set_homogeneous(GTK_BOX(box), TRUE);
	gtk_box_append(GTK_BOX(box), cancel);
	gtk_box_append(GTK_BOX(box), paste);
	gtk_box_append(GTK_BOX(box), ok);
	/* pressed, they leave the keyboard where it is */
	gtk_widget_set_focus_on_click(cancel, FALSE);
	gtk_widget_set_focus_on_click(paste, FALSE);
	gtk_widget_set_focus_on_click(ok, FALSE);
	g_signal_connect(paste, "clicked", G_CALLBACK(on_prompt_paste), self);
	g_signal_connect(cancel, "clicked", G_CALLBACK(on_prompt_cancel), self);
	g_signal_connect(ok, "clicked", G_CALLBACK(on_prompt_ok), self);
	g_signal_connect(tap, "released", G_CALLBACK(on_prompt_tapped), self);
	gtk_widget_add_controller(self->mb_status, GTK_EVENT_CONTROLLER(tap));
	return box;
}

/* The minibuffer's widgets (the window's bottom rows). */
static GtkWidget *
build_widgets(
	LatticeGtkBackend *self
){
	self->mb_root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->mb_root, "lattice-minibuffer");
	gtk_widget_set_name(self->mb_root, "lattice-minibuffer");
	self->mb_list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->mb_list, "lattice-minibuffer-list");
	add_match_click(self, self->mb_list);
	self->mb_note = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->mb_note), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(self->mb_note), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(self->mb_note), PANGO_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(self->mb_note, "lattice-minibuffer-note");
	self->mb_actions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->mb_actions, "lattice-minibuffer-list");
	add_match_click(self, self->mb_actions);
	self->mb_status = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->mb_status), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(self->mb_status), PANGO_ELLIPSIZE_START);
	gtk_widget_add_css_class(self->mb_status, "lattice-minibuffer-status");
	self->mb_hints = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->mb_hints), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(self->mb_hints), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(self->mb_hints), PANGO_WRAP_WORD);
	gtk_widget_add_css_class(self->mb_hints, "lattice-minibuffer-hints");
	if (lattice_gtk_is_touch())
	{
		/* keys walk through the matches; a finger scrolls */
		self->mb_scroller = gtk_scrolled_window_new();
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->mb_scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(self->mb_scroller), TRUE);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(self->mb_scroller), MB_TOUCH_HEIGHT);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->mb_scroller), self->mb_list);
		gtk_box_append(GTK_BOX(self->mb_root), self->mb_scroller);
	}
	else
		gtk_box_append(GTK_BOX(self->mb_root), self->mb_list);
	gtk_box_append(GTK_BOX(self->mb_root), self->mb_note);
	gtk_box_append(GTK_BOX(self->mb_root), self->mb_actions);
	if (lattice_gtk_is_touch())
	{
		GtkWidget *over = gtk_overlay_new();

		/* the question and the answer, in as many lines as they take */
		gtk_label_set_ellipsize(GTK_LABEL(self->mb_status), PANGO_ELLIPSIZE_NONE);
		gtk_label_set_wrap(GTK_LABEL(self->mb_status), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(self->mb_status), PANGO_WRAP_WORD_CHAR);
		self->mb_keys = gtk_text_new();
		gtk_widget_set_opacity(self->mb_keys, 0.0);
		gtk_widget_set_can_target(self->mb_keys, FALSE);
		gtk_widget_set_halign(self->mb_keys, GTK_ALIGN_START);
		gtk_overlay_set_child(GTK_OVERLAY(over), self->mb_status);
		gtk_overlay_add_overlay(GTK_OVERLAY(over), self->mb_keys);
		gtk_box_append(GTK_BOX(self->mb_root), over);
	}
	else
		gtk_box_append(GTK_BOX(self->mb_root), self->mb_status);
	gtk_box_append(GTK_BOX(self->mb_root), self->mb_hints);
	if (lattice_gtk_is_touch())
	{
		self->mb_buttons = prompt_buttons_new(self);
		gtk_box_append(GTK_BOX(self->mb_root), self->mb_buttons);
	}
	gtk_widget_set_visible(self->mb_root, FALSE);
	return self->mb_root;
}

/**
 * lattice_gtk_keys_init:
 * @self: the backend
 *
 * The keymap (ui.keymap, keys.bindings), the minibuffer and the commands;
 * the window's key controllers (once).  Called again when ui.keymap or
 * keys.bindings change.
 *
 * Returns: (transfer none): the minibuffer's widget, to pack at the
 *   bottom of the window (the first time; afterwards the same widget)
 */
GtkWidget *
lattice_gtk_keys_init(
	LatticeGtkBackend *self
){
	gboolean first = self->mb_root == NULL;

	if (first)
	{
		GtkEventController *capture = gtk_event_controller_key_new();
		GtkEventController *bubble = gtk_event_controller_key_new();

		build_widgets(self);
		gtk_event_controller_set_propagation_phase(capture, GTK_PHASE_CAPTURE);
		g_signal_connect(capture, "key-pressed", G_CALLBACK(on_key_pressed), self);
		gtk_widget_add_controller(self->window, capture);
		g_signal_connect(bubble, "key-pressed", G_CALLBACK(on_key_bubbled), self);
		gtk_widget_add_controller(self->window, bubble);
		g_signal_connect_object(lattice_app_get_config(self->app), "changed::ui.keymap",
		                        G_CALLBACK(on_keymap_changed), self, 0);
		g_signal_connect_object(lattice_app_get_config(self->app), "changed::keys.bindings",
		                        G_CALLBACK(on_keymap_changed), self, 0);
	}
	apply_profile(self);
	if (self->minibuffer == NULL)
	{
		self->minibuffer = lattice_minibuffer_new();
		self->mb_changed_id = g_signal_connect(self->minibuffer, "changed", G_CALLBACK(on_minibuffer_changed), self);
	}
	self->commands = lattice_commands_new(self->app, self->minibuffer, self->keymap);
	register_gtk_commands(self);
	lattice_gtk_ai_connect(self);
	g_signal_connect(self->commands, "open-room", G_CALLBACK(on_open_room), self);
	g_signal_connect(self->commands, "attach-file", G_CALLBACK(on_attach_file), self);
	g_signal_connect(self->commands, "focus-composer", G_CALLBACK(on_focus_composer), self);
	g_signal_connect(self->commands, "composer-text", G_CALLBACK(on_composer_text), self);
	g_signal_connect(self->commands, "open-event", G_CALLBACK(on_open_event), self);
	g_signal_connect(self->commands, "copy-text", G_CALLBACK(on_copy_text), self);
	g_signal_connect(self->commands, "show-text", G_CALLBACK(on_show_text), self);
	g_signal_connect(self->commands, "open-thread", G_CALLBACK(on_open_thread), self);
	g_signal_connect(self->commands, "open-query", G_CALLBACK(on_open_query), self);
	g_signal_connect(self->commands, "propose-query", G_CALLBACK(on_propose_query), self);
	return self->mb_root;
}

/**
 * lattice_gtk_keys_free:
 * @self: the backend
 *
 * Lets go of the commands and the keymap (the minibuffer and its widgets
 * stay with the window).
 */
void
lattice_gtk_keys_free(
	LatticeGtkBackend *self
){
	if (self->commands != NULL)
		g_signal_handlers_disconnect_by_data(self->commands, self);
	g_clear_object(&self->commands);
	g_clear_object(&self->keymap);
}
