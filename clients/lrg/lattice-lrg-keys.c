/* lattice-lrg-keys.c - key sequences, commands and the minibuffer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library does the work (lattice-keymap.c, lattice-minibuffer.c,
 * lattice-commands.c); this gives it key names and draws it.  An open
 * prompt takes every key; otherwise the key map does, and what it leaves
 * goes to the widget with the focus.
 *
 * The minibuffer is a panel over the bottom of the window: the matches,
 * the selected one lit, the matched letters in the accent colour, and the
 * input line under them.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <string.h>

#define MB_ROWS     (10)
#define MB_ROW      (30.0f)
#define MB_LINE     (40.0f)
#define HINT_WIDTH  (240.0f)

/* ── feeding keys ─────────────────────────────────────────────────────── */

static void
run(
	LatticeLrgBackend *self,
	const gchar       *command
){
	lattice_commands_set_room_id(self->commands, self->pane->room_id);
	(void)lattice_commands_run(self->commands, command);
}

/* Whether what is typed is text: a field or the composer has the focus. */
gboolean
lattice_lrg_keys_typing(
	LatticeLrgBackend *self
){
	LrgWidget *focus = lrg_canvas_get_focused_widget(self->canvas);

	return focus != NULL && (LRG_IS_TEXT_AREA(focus) || LRG_IS_TEXT_INPUT(focus));
}

/* The most that is pasted into a prompt */
#define PROMPT_PASTE_MAX (64 * 1024)

/* The clipboard's text, for the prompt if it still is open. */
static void
on_prompt_pasted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autofree gchar *text = lrg_clipboard_reader_read_text_finish(LRG_CLIPBOARD_READER(source), result, NULL);

	if (text == NULL || self->minibuffer == NULL || self->app == NULL ||
	    lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT)
		return;
	lattice_minibuffer_insert(self->minibuffer, text);
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_keys_feed:
 *
 * One key by its canonical name.  Returns whether it was used; a page (the
 * lock above all) keeps the key maps out entirely.
 */
gboolean
lattice_lrg_keys_feed(
	LatticeLrgBackend *self,
	const gchar       *key
){
	g_autofree gchar *command = NULL;
	gboolean typing;

	if (key == NULL || self->page != LRG_PAGE_NONE || lattice_lrg_is_locked(self))
	{
		/* Escape closes what may be closed */
		if (key != NULL && strcmp(key, "ESC") == 0 && !lattice_lrg_is_locked(self) &&
		    (self->page == LRG_PAGE_CONFIRM || self->page == LRG_PAGE_TEXT || self->page == LRG_PAGE_PIN))
		{
			lattice_lrg_close_page(self);
			return TRUE;
		}
		/* back a step of signing in, or no passphrase after all */
		if (key != NULL && strcmp(key, "ESC") == 0 && !lattice_lrg_is_locked(self) &&
		    (self->page == LRG_PAGE_LOGIN || self->page == LRG_PAGE_PASSPHRASE))
		{
			lattice_lrg_dialog_back(self);
			return TRUE;
		}
		return key != NULL && !lattice_lrg_is_locked(self) && lattice_lrg_dialog_key(self, key);
	}
	if (lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT && lattice_lrg_form_is_open(self))
		return lattice_lrg_form_key(self, key);
	if (lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT && lattice_lrg_video_key(self, key))
		return TRUE;
	if (lattice_lrg_picker_key(self, key))
		return TRUE;
	/* typed into the picker's search: no key of the room's */
	if (lattice_lrg_picker_is_open(self))
		return FALSE;
	if (lattice_lrg_menu_key(self, key) || (lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT &&
	                                        lattice_lrg_viewer_key(self, key)))
		return TRUE;
	if (lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
	{
		if (strcmp(key, "C-y") == 0 || strcmp(key, "S-Insert") == 0)
		{
			const gchar *text;

			/* GNOME tells the reader what there is, and not the window library */
			if (self->clipboard != NULL && lrg_clipboard_reader_has_text(self->clipboard))
			{
				lrg_clipboard_reader_read_text_async(self->clipboard, PROMPT_PASTE_MAX, self->media_cancel, on_prompt_pasted,
				                                     g_object_ref(self));
				return TRUE;
			}
			text = GetClipboardText();
			if (text != NULL && g_utf8_validate(text, -1, NULL))
				lattice_minibuffer_insert(self->minibuffer, text);
			return TRUE;
		}
		/* what the prompt has no use for is not the composer's behind it */
		(void)lattice_minibuffer_handle_key(self->minibuffer, key);
		return TRUE;
	}
	/* a click on a message took the focus: pasting is still for the entry */
	if ((strcmp(key, "C-v") == 0 || strcmp(key, "S-Insert") == 0) && !lattice_keymap_is_modal(self->keymap) &&
	    self->pane->controller != NULL && lrg_canvas_get_focused_widget(self->canvas) == NULL)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	if (lattice_keymap_get_pending(self->keymap) == NULL &&
	    (lattice_lrg_composer_key(self->pane, key) || lattice_lrg_dashboard_key(self, key)))
		return TRUE;

	typing = !lattice_keymap_is_modal(self->keymap) || lattice_lrg_keys_typing(self);
	if (!typing && lattice_keymap_get_pending(self->keymap) == NULL && lattice_lrg_count_feed(&self->key_count, key))
	{
		g_autofree gchar *shown = g_strdup_printf("%u", self->key_count);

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
		if (count > 1 && (g_str_has_prefix(command, "select-") || g_str_has_prefix(command, "scroll-")))
		{
			g_autofree gchar *counted = g_strdup_printf("%s %u", command, count);

			run(self, counted);
		}
		else
			run(self, command);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_QUIT:
		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, "Quit");
		return TRUE;
	case LATTICE_KEY_RESULT_UNDEFINED:
	{
		g_autofree gchar *text = g_strdup_printf("%s is undefined", command);

		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, text);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_PASS:
	default:
		if (self->key_count > 0)
			lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		self->key_count = 0;
		break;
	}
	/* modal profiles: Escape leaves the composer for normal mode */
	if (strcmp(key, "ESC") == 0 && typing && lattice_keymap_is_modal(self->keymap))
	{
		lrg_canvas_set_focused_widget(self->canvas, NULL);
		return TRUE;
	}
	/* nothing has the focus and the profile has no modes: just type */
	if (!lattice_keymap_is_modal(self->keymap) && lrg_canvas_get_focused_widget(self->canvas) == NULL &&
	    self->pane->controller != NULL && g_utf8_strlen(key, -1) == 1)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	return FALSE;
}

/* ── the commands a frontend has to bring ─────────────────────────────── */

/* The backend, for commands registered with a piece of data. */
static LatticeLrgBackend *
owner(
	LatticeCommands *commands
){
	return g_object_get_data(G_OBJECT(commands), "lattice-lrg-backend");
}

static guint
count_of(
	const gchar *argument
){
	return argument != NULL && *argument != '\0' ? (guint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 9999) : 1;
}

static void
scroll(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *how = user_data;
	gfloat page = lrg_widget_get_height(LRG_WIDGET(self->pane->timeline_list));
	gfloat n = (gfloat)count_of(argument);
	gfloat distance = 0.0f;

	if (self->pane->controller == NULL)
		return;
	if (strcmp(how, "top") == 0)
	{
		lrg_flow_list_scroll_to(self->pane->timeline_list, 0, 0.0f, TRUE);
		return;
	}
	if (strcmp(how, "bottom") == 0)
	{
		lrg_flow_list_scroll_to_end(self->pane->timeline_list, TRUE);
		return;
	}
	if (g_str_has_prefix(how, "half"))
		distance = page * 0.5f;
	else if (g_str_has_prefix(how, "line"))
		distance = 48.0f;
	else
		distance = page * 0.9f;
	lrg_flow_list_scroll_by(self->pane->timeline_list, g_str_has_suffix(how, "up") ? -distance * n : distance * n, TRUE);
}

static void
cmd_room(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	gint n = (gint)count_of(argument);
	g_autofree gchar *room = g_strdup(lattice_lrg_sidebar_model_step(self->sidebar, self->pane->room_id,
	                                                                 GPOINTER_TO_INT(user_data) * n));

	if (room != NULL)
		lattice_lrg_open_room(self, room);
}

static void
cmd_search_rooms(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);

	(void)argument;
	(void)user_data;
	lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->room_filter));
	lrg_text_input_select_all(self->room_filter);
}

static void
cmd_send(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_composer_send(owner(commands)->pane);
}

static void
cmd_focus_composer(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);

	(void)argument;
	(void)user_data;
	if (self->pane->controller != NULL)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
}

/* Out of every field: normal mode, and nothing marked. */
static void
cmd_select_none(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lrg_canvas_set_focused_widget(owner(commands)->canvas, NULL);
	lattice_lrg_cursor_clear(owner(commands));
}

/* The marked text of the field with the focus. */
static void
cmd_copy_selection(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	LrgWidget *focus = lrg_canvas_get_focused_widget(self->canvas);

	(void)argument;
	(void)user_data;
	if (focus != NULL && LRG_IS_TEXT_AREA(focus) && lrg_text_area_copy(LRG_TEXT_AREA(focus)))
		lattice_minibuffer_message(self->minibuffer, "Copied");
	else if (focus != NULL && LRG_IS_TEXT_INPUT(focus) && !lrg_text_input_get_password_mode(LRG_TEXT_INPUT(focus)))
		lrg_text_input_copy_clipboard(LRG_TEXT_INPUT(focus));
	else
		lattice_minibuffer_message(self->minibuffer, "Nothing is selected");
}

/* There is one pane so far: closing it closes the room. */
static void
cmd_close_pane(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	/* the last one only closes its room */
	lattice_lrg_pane_close(owner(commands)->pane);
}

void
lattice_lrg_set_layout(
	LatticeLrgBackend *self,
	const gchar       *layout
){
	g_autoptr(GError) error = NULL;

	/* the panes follow the option (LatticeConfig::changed) */
	if (!lattice_config_set_string(self->config, "ui.tile_layout", layout, &error))
		lattice_lrg_set_status(self, error->message);
	else
		lattice_config_save_in_background(self->config);
}

typedef struct
{
	LatticeLrgBackend *self;
	const gchar       *layout;
} Split;

static void
split_free(
	gpointer data
){
	g_object_unref(((Split *)data)->self);
	g_free(data);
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
	lattice_lrg_open_beside(s->self, value, s->layout);
}

static void
cmd_split(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	g_autoptr(GPtrArray) rooms = lattice_commands_room_candidates(commands);
	Split *s = g_new0(Split, 1);

	(void)argument;
	s->self = g_object_ref(self);
	s->layout = user_data;
	lattice_minibuffer_read(self->minibuffer, strcmp(s->layout, "rows") == 0 ? "Room below: " : "Room beside: ", NULL, rooms, NULL,
	                        NULL, NULL, TRUE, on_split_room, s, split_free);
}

static void
cmd_other_pane(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	lattice_lrg_panes_step(owner(commands), GPOINTER_TO_INT(user_data));
}

static void
cmd_close_others(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_panes_close_others(owner(commands));
}

static void
cmd_next_layout(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	g_autofree gchar *now = lattice_config_get_string(self->config, "ui.tile_layout");
	const gchar *next = argument != NULL && *argument != '\0' ? argument : lattice_lrg_tiles_next(now);

	(void)user_data;
	lattice_lrg_set_layout(self, next);
	lattice_lrg_set_status(self, next);
}

static void
cmd_clear(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);

	(void)argument;
	(void)user_data;
	/* an edit is what is cleared then; what was being written before is back */
	if (self->pane->controller != NULL && lattice_chat_controller_get_editing(self->pane->controller) != NULL)
	{
		lattice_lrg_composer_leave_mode(self->pane);
		return;
	}
	if (self->pane->controller != NULL)
		lattice_chat_controller_cancel(self->pane->controller);
	lrg_text_area_replace_range(self->pane->entry, 0, G_MAXSIZE, "");
	lattice_lrg_composer_mode_changed(self->pane);
}

static void
cmd_quit(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	owner(commands)->quit = TRUE;
}

static void
on_config_saved(
	LatticeLrgBackend *self,
	GError            *error
){
	if (error != NULL)
		lattice_lrg_set_status(self, error->message);
	lattice_config_save_in_background(self->config);
}

static void
cmd_zoom(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	gint step = GPOINTER_TO_INT(user_data);
	gint64 zoom = step == 0 ? 100 : CLAMP(lattice_config_get_int(self->config, "ui.zoom") + step * 10, 50, 300);
	g_autoptr(GError) error = NULL;

	(void)argument;
	(void)lattice_config_set_int(self->config, "ui.zoom", zoom, &error);
	on_config_saved(self, error);
	lattice_lrg_wake(self);
}

/* Shows another scene and keeps it in the configuration. */
static void
use_scene(
	LatticeLrgBackend *self,
	LatticeScene      *scene
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = g_strdup_printf("Scene: %s", lattice_scene_get_label(scene));

	(void)lattice_config_set_string(self->config, "lrg.scene", lattice_scene_get_nick(scene), &error);
	on_config_saved(self, error);
	lattice_lrg_look_refresh(self);
	lattice_minibuffer_message(self->minibuffer, text);
}

static void
cmd_next_scene(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	guint n = g_list_model_get_n_items(self->scenes);
	guint i;

	(void)argument;
	(void)user_data;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeScene) scene = g_list_model_get_item(self->scenes, i);

		if (scene == self->scene)
		{
			g_autoptr(LatticeScene) next = g_list_model_get_item(self->scenes, (i + 1) % n);

			use_scene(self, next);
			return;
		}
	}
}

static void
on_scene_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(LatticeScene) scene = lattice_scene_find(self->scenes, value);

	(void)candidate;
	if (value != NULL && scene != NULL)
		use_scene(self, scene);
}

/* A list of words with explanations, chosen from in the minibuffer. */
static void
cmd_switch_scene(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	guint i;

	(void)user_data;
	if (argument != NULL && *argument != '\0')
	{
		on_scene_chosen(argument, NULL, self);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(self->scenes); i++)
	{
		g_autoptr(LatticeScene) scene = g_list_model_get_item(self->scenes, i);

		g_ptr_array_add(all, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, lattice_scene_get_label(scene),
		                                           lattice_scene_is_user_scene(scene) ? "yours" : "",
		                                           lattice_scene_get_nick(scene)));
	}
	lattice_minibuffer_read(self->minibuffer, "Scene: ", "", all, NULL, NULL, NULL, TRUE, on_scene_chosen, self, NULL);
}

static void
on_effects_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	(void)lattice_config_set_string(self->config, "lrg.effects", value, &error);
	on_config_saved(self, error);
	lattice_lrg_look_refresh(self);
}

static void
cmd_effects(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	static const struct { const gchar *value; const gchar *what; } levels[] = {
		{ "off", "still and plain" }, { "subtle", "glass, short transitions" },
		{ "balanced", "moving background, particles for events" }, { "full", "everything, at the full frame rate" }
	};
	LatticeLrgBackend *self = owner(commands);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	guint i;

	(void)user_data;
	if (argument != NULL && *argument != '\0')
	{
		on_effects_chosen(argument, NULL, self);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(levels); i++)
		g_ptr_array_add(all, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, levels[i].value, levels[i].what, levels[i].value));
	lattice_minibuffer_read(self->minibuffer, "Effects: ", "", all, NULL, NULL, NULL, TRUE, on_effects_chosen, self, NULL);
}

static void
cmd_reload_scenes(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_look_load_scenes(owner(commands));
	lattice_minibuffer_message(owner(commands)->minibuffer, "Scenes read again");
}

static void
cmd_preferences(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	lattice_lrg_open_preferences(owner(commands), argument != NULL && *argument != '\0' ? argument : NULL);
}

static void
cmd_edit_scene(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_open_scene_editor(owner(commands));
}

static void
cmd_room_page(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	lattice_lrg_open_room_page(owner(commands), NULL, user_data);
}

/* The room's panel at the right edge; its page where there is no space. */
static void
cmd_room_info(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_info_toggle(owner(commands));
}

/* The pages that are not about the open room; @user_data says which. */
static void
cmd_page(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *which = user_data;
	const gchar *space;

	if (strcmp(which, "directory") == 0)
		lattice_lrg_open_directory(self, argument);
	else if (strcmp(which, "room") == 0)
		lattice_lrg_open_new(self, LATTICE_LRG_NEW_ROOM);
	else if (strcmp(which, "space") == 0)
		lattice_lrg_open_new(self, LATTICE_LRG_NEW_SPACE);
	else if (strcmp(which, "chat") == 0)
		lattice_lrg_open_new(self, LATTICE_LRG_NEW_CHAT);
	else if (strcmp(which, "plugins") == 0)
		lattice_lrg_open_plugins(self);
	else if (strcmp(which, "add") == 0)
		lattice_lrg_open_add(self);
	else if (strcmp(which, "poll") == 0)
		lattice_lrg_open_new_poll(self);
	else if (strcmp(which, "place") == 0)
		lattice_lrg_open_share_place(self);
	else if (strcmp(which, "later") == 0)
		lattice_lrg_open_send_later(self);
	else if (strcmp(which, "packs") == 0)
		lattice_lrg_open_sticker_packs(self);
	else if (strcmp(which, "spell") == 0)
		lattice_lrg_spell_offer(self);
	else if (strcmp(which, "about") == 0)
	{
		g_autofree gchar *text = g_strdup_printf("lattice %s\n\nA Matrix client, library first, drawn by libregnum %s.\n\n"
		                                         "Copyright (C) 2026 Zach Podbielniak\nLicense: AGPL-3.0-or-later. There is no warranty.",
		                                         lattice_get_version(), LRG_VERSION_STRING);

		lattice_lrg_show_text(self, "About lattice", text);
	}
	else if (strcmp(which, "export") == 0)
		lattice_lrg_open_export(self, self->pane->room_id, argument);
	else if (strcmp(which, "groups") == 0)
		lattice_lrg_open_groups(self);
	else if (strcmp(which, "explore") == 0)
	{
		if ((space = lattice_room_list_model_get_space(self->rooms)) != NULL)
			lattice_lrg_open_space(self, space);
		else
			lattice_lrg_set_status(self, "Choose a space on the left first");
	}
	else if (strcmp(which, "room-menu") == 0)
	{
		if (self->pane->room_id != NULL)
			lattice_lrg_open_room_menu(self, self->pane->room_id);
		else
			lattice_lrg_set_status(self, "Open a room first");
	}
	else
		lattice_lrg_open_notifications(self, which);
}

/* What the library lists of the open room, on a page. */
static void
cmd_room_list(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *which = user_data;

	(void)argument;
	if (self->pane->room_id == NULL)
		lattice_lrg_set_status(self, "Open a room first");
	else
		lattice_lrg_open_room_list(self, self->pane->room_id, strcmp(which, "files") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_FILES
		                           : strcmp(which, "polls") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_POLLS
		                           : LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS);
}

static void
cmd_dashboard(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *what = user_data;

	(void)argument;
	if (strcmp(what, "home") == 0)
		lattice_lrg_open_room(self, NULL);
	else if (strcmp(what, "next") == 0)
		lattice_lrg_dashboard_next(self);
	else if (strcmp(what, "edit") == 0)
		lattice_lrg_dashboard_edit(self);
	else if (strcmp(what, "menu") == 0)
		lattice_lrg_open_dashboard_menu(self);
	else if (strcmp(what, "refresh") == 0)
		lattice_lrg_dashboard_refresh(self);
	else
		lattice_lrg_open_widget_add(self, self->pane->room_id);
}

static void
cmd_copy_room_link(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	g_autoptr(LatticeRoomSidebar) info = NULL;
	g_autofree gchar *link = NULL;

	(void)argument;
	(void)user_data;
	if (self->pane->room_id != NULL)
	{
		info = lattice_room_sidebar_new(self->app, self->pane->room_id);
		link = lattice_room_sidebar_get_permalink(info);
	}
	if (link != NULL)
		g_signal_emit_by_name(commands, "copy-text", link);
	lattice_lrg_set_status(self, link != NULL ? "Link copied" : "No room to link to");
}

static void
cmd_accounts(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_open_accounts(owner(commands));
}

static void
cmd_security(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_open_security(owner(commands));
}

static void
cmd_threads(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_show_threads(owner(commands));
}

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeChatController *controller;   /* whose draft it is */
	gchar                 *before;       /* what was given to the editor */
} Editing;

static void
on_edited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Editing *e = user_data;
	LatticeLrgBackend *self = e->self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = lattice_editor_edit_finish(result, &error);
	LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_with(self, e->controller) : NULL;

	(void)source;
	if (pane != NULL)
	{
		const gchar *now = lrg_text_area_get_text(pane->entry);

		lrg_text_area_set_editable(pane->entry, TRUE);
		if (text != NULL)
		{
			/* left and opened again, and written in meanwhile: both are kept */
			g_autofree gchar *both = *now != '\0' && strcmp(now, e->before) != 0 ? g_strconcat(text, "\n", now, NULL) : g_strdup(text);

			lrg_text_area_set_text(pane->entry, both);
			lrg_text_area_set_cursor(pane->entry, strlen(both));
		}
	}
	/* closed meanwhile: it is that conversation's draft */
	else if (text != NULL && self->app != NULL)
		lattice_lrg_composer_keep_written(self, e->controller, text);
	if (error != NULL && self->app != NULL)
		lattice_lrg_set_status(self, error->message);
	g_object_unref(e->controller);
	g_object_unref(e->self);
	g_free(e->before);
	g_free(e);
}

static void
cmd_edit_in_editor(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	LatticeLrgPane *pane = self->pane;
	Editing *e;

	(void)argument;
	(void)user_data;
	if (pane->controller == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return;
	}
	if (!lrg_text_area_get_editable(pane->entry))
		return;
	e = g_new0(Editing, 1);
	e->self = g_object_ref(self);
	e->controller = g_object_ref(pane->controller);
	e->before = g_strdup(lrg_text_area_get_text(pane->entry));
	/* one place at a time to write it in */
	lrg_text_area_set_editable(pane->entry, FALSE);
	lattice_editor_edit_async(self->config, lrg_text_area_get_text(pane->entry), NULL, on_edited, e);
}

static void
cmd_new_game(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_lrg_open_new_game(owner(commands));
}

static void
cmd_call(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *slash = user_data;

	if (strcmp(slash, "return") == 0)
		lattice_lrg_call_return(self);
	else if (self->incoming_call != NULL && (strcmp(slash, "answer") == 0 || strcmp(slash, "decline") == 0))
		lattice_lrg_call_answer(self, strcmp(slash, "answer") == 0);
	else
		(void)lattice_lrg_call_command(self, self->pane->room_id, slash, argument);
}

static void
register_commands(
	LatticeLrgBackend *self
){
	/* said openly instead of being missing: another frontend has them */
	static const struct { const gchar *name; const gchar *slash; const gchar *what; } calls[] = {
		{ "voice-call", "call", "Start or join a voice call in this room" },
		{ "video-call", "videocall", "Start or join a video call in this room" },
		{ "answer-call", "answer", "Answer the call that rings" },
		{ "decline-call", "decline", "Decline the call that rings" },
		{ "hang-up", "hangup", "Leave the call" },
		{ "mute", "mute", "Mute or unmute your microphone in the call" },
		{ "camera", "camera", "Turn your camera on or off in the call" },
		{ "share-screen", "screenshare", "Share your screen in the call, or stop" }
	};
	LatticeCommands *c = self->commands;

	g_object_set_data(G_OBJECT(c), "lattice-lrg-backend", self);
	lattice_lrg_actions_register(self);
	guint i;

	lattice_commands_register(c, "threads", "The room's threads: choose one to open it", cmd_threads, NULL, NULL);
	lattice_commands_register(c, "send-message", "Send what is written", cmd_send, NULL, NULL);
	lattice_commands_register(c, "focus-composer", "Write a message", cmd_focus_composer, NULL, NULL);
	lattice_commands_register(c, "select-none", "Leave the field that has the focus", cmd_select_none, NULL, NULL);
	lattice_commands_register(c, "copy-selection", "Copy the marked text", cmd_copy_selection, NULL, NULL);
	lattice_commands_register(c, "close-pane", "Close this pane, or the open room", cmd_close_pane, NULL, NULL);
	lattice_commands_register(c, "split-right", "Open a room beside this one", cmd_split, "columns", NULL);
	lattice_commands_register(c, "split-below", "Open a room below this one", cmd_split, "rows", NULL);
	lattice_commands_register(c, "other-pane", "The next pane", cmd_other_pane, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "previous-pane", "The pane before", cmd_other_pane, GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "close-other-panes", "Close every other pane", cmd_close_others, NULL, NULL);
	lattice_commands_register(c, "next-layout", "Arrange the panes another way: columns, rows, grid, main", cmd_next_layout, NULL,
	                          NULL);
	lattice_commands_register(c, "clear-message", "Clear the composer", cmd_clear, NULL, NULL);
	lattice_commands_register(c, "scroll-down", "Scroll down a page", scroll, "page-down", NULL);
	lattice_commands_register(c, "scroll-up", "Scroll up a page", scroll, "page-up", NULL);
	lattice_commands_register(c, "scroll-half-down", "Scroll down half a page", scroll, "half-down", NULL);
	lattice_commands_register(c, "scroll-half-up", "Scroll up half a page", scroll, "half-up", NULL);
	lattice_commands_register(c, "scroll-line-down", "Scroll down a little", scroll, "line-down", NULL);
	lattice_commands_register(c, "scroll-line-up", "Scroll up a little", scroll, "line-up", NULL);
	lattice_commands_register(c, "scroll-top", "Go to the oldest message loaded", scroll, "top", NULL);
	lattice_commands_register(c, "scroll-bottom", "Go to the newest message", scroll, "bottom", NULL);
	lattice_commands_register(c, "next-room", "Open the next room", cmd_room, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "previous-room", "Open the previous room", cmd_room, GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "search-rooms", "Filter the room list", cmd_search_rooms, NULL, NULL);
	lattice_commands_register(c, "zoom-in", "Make everything larger", cmd_zoom, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "zoom-out", "Make everything smaller", cmd_zoom, GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "zoom-reset", "Back to the usual size", cmd_zoom, GINT_TO_POINTER(0), NULL);
	lattice_commands_register(c, "preferences", "Every setting (with a name: that one)", cmd_preferences, NULL, NULL);
	lattice_commands_register(c, "accounts", "Your accounts: switch, add, profile, password, sign out", cmd_accounts, NULL, NULL);
	lattice_commands_register(c, "security", "Verification, recovery, key backup, your sessions", cmd_security, NULL, NULL);
	lattice_commands_register(c, "room-info", "Show or hide the room info (members, pins, files, widgets)", cmd_room_info, NULL, NULL);
	lattice_commands_register(c, "room-about", "The room's page: people, settings, moderation, widgets", cmd_room_page, "about", NULL);
	lattice_commands_register(c, "room-people", "The room's members", cmd_room_page, "people", NULL);
	lattice_commands_register(c, "room-settings", "The room's settings", cmd_room_page, "settings", NULL);
	lattice_commands_register(c, "room-moderation", "Server access, spaces, upgrading and reporting the room", cmd_room_page,
	                          "moderation", NULL);
	lattice_commands_register(c, "room-directory", "Find public rooms, or go to an address", cmd_page, "directory", NULL);
	lattice_commands_register(c, "new-room", "Make a room", cmd_page, "room", NULL);
	lattice_commands_register(c, "new-space", "Make a space", cmd_page, "space", NULL);
	lattice_commands_register(c, "new-chat", "Start a chat with somebody", cmd_page, "chat", NULL);
	lattice_commands_register(c, "explore-space", "What is in the space shown, joined or not", cmd_page, "explore", NULL);
	lattice_commands_register(c, "room-menu", "The open room's group, notifications, and leaving it", cmd_page, "room-menu", NULL);
	lattice_commands_register(c, "room-groups", "The groups of the room list", cmd_page, "groups", NULL);
	lattice_commands_register(c, "notification-rules", "What notifies, on every device", cmd_page, "rules", NULL);
	lattice_commands_register(c, "push-gateways", "Where notifications are forwarded to", cmd_page, "gateways", NULL);
	lattice_commands_register(c, "ignored-people", "Whom you do not hear", cmd_page, "ignored", NULL);
	lattice_commands_register(c, "plugins", "Plugins, and what they may do", cmd_page, "plugins", NULL);
	lattice_commands_register(c, "export-room", "Write the room's messages to a file", cmd_page, "export", NULL);
	lattice_commands_register(c, "room-files", "The files, pictures and sounds of the room", cmd_room_list, "files", NULL);
	lattice_commands_register(c, "room-polls", "The room's polls", cmd_room_list, "polls", NULL);
	lattice_commands_register(c, "room-extensions", "The widgets other clients put into the room", cmd_room_list, "extensions", NULL);
	lattice_commands_register(c, "dashboard", "Home: the dashboard", cmd_dashboard, "home", NULL);
	lattice_commands_register(c, "dashboard-next", "The next dashboard", cmd_dashboard, "next", NULL);
	lattice_commands_register(c, "dashboard-edit", "Arrange the dashboard: drag the cards", cmd_dashboard, "edit", NULL);
	lattice_commands_register(c, "dashboard-menu", "Dashboards: another one, its name, columns, a widget's size", cmd_dashboard, "menu",
	                          NULL);
	lattice_commands_register(c, "dashboard-reset", "Go back to the dashboards lattice came with", cmd_dashboard, "menu", NULL);
	lattice_commands_register(c, "widget-add", "Add a widget, to this room or to the dashboard", cmd_dashboard, "add", NULL);
	lattice_commands_register(c, "widget-refresh", "Refresh every widget of the dashboard", cmd_dashboard, "refresh", NULL);
	lattice_commands_register(c, "copy-room-link", "Copy a matrix.to link to the room", cmd_copy_room_link, NULL, NULL);
	lattice_commands_register(c, "edit-scene", "Change the look while you watch, and save it", cmd_edit_scene, NULL, NULL);
	lattice_commands_register(c, "switch-scene", "Choose the look", cmd_switch_scene, NULL, NULL);
	lattice_commands_register(c, "next-scene", "Show the next look", cmd_next_scene, NULL, NULL);
	lattice_commands_register(c, "reload-scenes", "Read your scene files again", cmd_reload_scenes, NULL, NULL);
	lattice_commands_register(c, "effects-level", "How much moves and glows", cmd_effects, NULL, NULL);
	lattice_commands_register(c, "quit", "Quit lattice", cmd_quit, NULL, NULL);
	for (i = 0; i < G_N_ELEMENTS(calls); i++)
		lattice_commands_register(c, calls[i].name, calls[i].what, cmd_call, (gpointer)calls[i].slash, NULL);
	lattice_commands_register(c, "new-game", "Start a game in this room: chess, Battleship, blackjack, hold'em", cmd_new_game, NULL, NULL);
	lattice_commands_register(c, "add", "Add files, a poll, a place or a game to the conversation", cmd_page, "add", NULL);
	lattice_commands_register(c, "new-poll", "Ask the room something", cmd_page, "poll", NULL);
	lattice_commands_register(c, "share-place", "Share a place with the room, once or live", cmd_page, "place", NULL);
	lattice_commands_register(c, "send-later", "Send what is written at a time you choose", cmd_page, "later", NULL);
	lattice_commands_register(c, "sticker-packs", "Publish sticker packs, or use a room's everywhere", cmd_page, "packs", NULL);
	lattice_commands_register(c, "spell-suggest", "Other words for the misspelled one at the cursor", cmd_page, "spell", NULL);
	lattice_commands_register(c, "about", "Which lattice this is", cmd_page, "about", NULL);
	lattice_commands_register(c, "return-to-call", "Show the call you are in", cmd_call, "return", NULL);
	lattice_commands_register(c, "edit-in-editor", "Write the message in your editor (composer.editor)", cmd_edit_in_editor, NULL,
	                          NULL);
	lattice_lrg_ai_connect(self);
}

/* ── what the commands ask for ────────────────────────────────────────── */

static void
on_open_room(
	LatticeCommands *commands,
	const gchar     *room_id,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_open_room(user_data, room_id);
}

static void
on_open_event(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *event_id,
	gint64           timestamp,
	gpointer         user_data
){
	(void)commands;
	(void)timestamp;
	lattice_lrg_reveal_event(user_data, room_id, event_id);
}

static void
on_open_thread(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *root_id,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_open_thread(user_data, room_id, root_id);
}

static void
on_focus_composer(
	LatticeCommands *commands,
	gpointer         user_data
){
	LatticeLrgBackend *self = user_data;

	(void)commands;
	if (self->pane->controller != NULL)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	lattice_lrg_composer_mode_changed(self->pane);
}

static void
on_composer_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeLrgBackend *self = user_data;

	(void)commands;
	if (self->pane->controller != NULL && lattice_chat_controller_get_editing(self->pane->controller) != NULL)
	{
		lattice_lrg_composer_begin_edit(self->pane, text);
		return;
	}
	lrg_text_area_replace_range(self->pane->entry, 0, G_MAXSIZE, text);
	lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	lattice_lrg_composer_mode_changed(self->pane);
}

static void
on_copy_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	(void)commands;
	if (LATTICE_LRG_BACKEND(user_data)->has_window)
		SetClipboardText(text);
}

static void
on_show_text(
	LatticeCommands *commands,
	const gchar     *title,
	const gchar     *text,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_show_text(user_data, title, text);
}

static void
on_attach_file(
	LatticeCommands *commands,
	const gchar     *path,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_attach_path(LATTICE_LRG_BACKEND(user_data)->pane, path);
}

/* A model wrote it: in place of the page that waited for an answer, and not run. */
static gboolean
on_propose_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_ai_close(user_data);
	lattice_lrg_show_query(user_data, query);
	return TRUE;
}

static void
on_open_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_lrg_open_query(user_data, query);
}

/* ── drawing the minibuffer ───────────────────────────────────────────── */

static LrgIcon
candidate_icon(
	LatticeCandidateKind kind
){
	switch (kind)
	{
	case LATTICE_CANDIDATE_ROOM:
		return LRG_ICON_USER;
	case LATTICE_CANDIDATE_FILE:
		return LRG_ICON_FILE;
	case LATTICE_CANDIDATE_DIRECTORY:
		return LRG_ICON_FOLDER;
	case LATTICE_CANDIDATE_COMMAND:
		return LRG_ICON_CHEVRON_RIGHT;
	case LATTICE_CANDIDATE_MESSAGE:
		return LRG_ICON_SEARCH;
	case LATTICE_CANDIDATE_ACTION:
		return LRG_ICON_STAR;
	case LATTICE_CANDIDATE_STICKER:
		return LRG_ICON_HEART;
	default:
		return LRG_ICON_NONE;
	}
}

/*
 * paint_matched:
 *
 * A candidate's text with the characters the input matched in the accent
 * colour.
 */
static gfloat
paint_matched(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *text,
	GArray            *positions,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             size,
	const GrlColor    *color
){
	g_autoptr(LrgTextLayout) layout = lrg_text_layout_new(text);
	const gchar *clean = lrg_text_layout_get_text(layout);
	glong length = g_utf8_strlen(clean, -1);
	GrlColor hit = lattice_lrg_color(self->palette.highlight, 1.0);
	gfloat w = 0.0f;
	guint i;

	lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL,
	                          self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(layout, size);
	lrg_text_layout_set_width(layout, MAX(20.0f, width));
	lrg_text_layout_set_max_lines(layout, 1);
	for (i = 0; positions != NULL && i < positions->len; i++)
	{
		glong at = (glong)g_array_index(positions, guint, i);
		const gchar *p;

		if (at >= length)
			continue;
		p = g_utf8_offset_to_pointer(clean, at);
		lrg_text_layout_add_span(layout, (gsize)(p - clean), (gsize)(g_utf8_next_char(p) - clean),
		                         LRG_TEXT_LAYOUT_STYLE_BOLD, &hit, NULL, 1.0f, NULL);
	}
	lrg_text_layout_paint(layout, list, x, y, color);
	lrg_text_layout_get_size(layout, &w, NULL);
	return w;
}

/* The keys that may follow what was typed so far, in columns. */
static guint
hint_columns(
	gfloat width
){
	return MAX(1, (guint)((width - 40.0f) / HINT_WIDTH));
}

/* Whether, and how tall, the panel is. */
static gfloat
minibuffer_height(
	LatticeLrgBackend *self,
	gfloat             width
){
	switch (lattice_minibuffer_get_state(self->minibuffer))
	{
	case LATTICE_MINIBUFFER_PROMPT:
	{
		const gchar *note = lattice_minibuffer_get_note(self->minibuffer);
		guint n = MIN(lattice_minibuffer_get_n_matches(self->minibuffer), MB_ROWS);

		return MB_LINE + (gfloat)n * MB_ROW + (n > 0 ? 10.0f : 0.0f) + (note != NULL && *note != '\0' ? 22.0f : 0.0f);
	}
	case LATTICE_MINIBUFFER_ECHO:
	{
		GPtrArray *hints = lattice_minibuffer_get_hints(self->minibuffer);
		guint n = hints != NULL ? hints->len : 0;
		guint columns = hint_columns(width);

		return MB_LINE + (gfloat)((n + columns - 1) / columns) * 24.0f + (n > 0 ? 10.0f : 0.0f);
	}
	case LATTICE_MINIBUFFER_MESSAGE:
		return MB_LINE;
	default:
		return 0.0f;
	}
}

static void
paint_prompt(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	LatticeMinibuffer *mb = self->minibuffer;
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	guint total = lattice_minibuffer_get_n_matches(mb);
	guint first = lattice_minibuffer_get_first_visible(mb, MB_ROWS);
	gint selected = lattice_minibuffer_get_selected(mb);
	const gchar *note = lattice_minibuffer_get_note(mb);
	const gchar *input = lattice_minibuffer_get_input(mb);
	gfloat at = y + 8.0f;
	gfloat line = y + height - MB_LINE;
	gfloat left;
	guint i;

	for (i = first; i < total && i < first + MB_ROWS; i++)
	{
		const LatticeCandidate *c = lattice_minibuffer_get_match(mb, i);
		GArray *in_label = lattice_minibuffer_get_match_positions(mb, i, FALSE);
		GArray *in_detail = lattice_minibuffer_get_match_positions(mb, i, TRUE);
		LrgIcon icon = candidate_icon(lattice_candidate_get_kind(c));
		gboolean over = lattice_lrg_view_hit(view, x + 8.0f, at, width - 16.0f, MB_ROW, (gint)i, NULL);
		gfloat w;

		lattice_lrg_paint_selection(self, list, x + 8.0f, at, width - 16.0f, MB_ROW,
		                            (gint)i == selected ? 1.0 : over ? 0.45 : 0.0);
		if (icon != LRG_ICON_NONE)
			lrg_paint_list_icon(list, icon, x + 22.0f, at + 8.0f, 14.0f, 1.7f, (gint)i == selected ? &hot : &dim);
		w = paint_matched(self, list, lattice_candidate_get_label(c), in_label, x + 46.0f, at + 6.0f, width * 0.5f, 14.0f, &fg);
		if (lattice_candidate_get_detail(c) != NULL)
			(void)paint_matched(self, list, lattice_candidate_get_detail(c), in_detail, x + 62.0f + w, at + 7.5f,
			                    width - w - 86.0f, 12.0f, &dim);
		at += MB_ROW;
	}
	if (note != NULL && *note != '\0')
		lattice_lrg_paint_label(self, list, note, x + 20.0f, line - 20.0f, width - 40.0f, 12.0f, LRG_FACE_REGULAR, &dim);

	/* the input line: prompt, text, a glowing caret, how many there are */
	left = x + 20.0f;
	left += lattice_lrg_paint_label(self, list, lattice_minibuffer_get_prompt(mb), left, line + 11.0f, 0.0f, 14.5f, LRG_FACE_BOLD, &hot);
	left += 4.0f;
	{
		/* what an input method composes stands at the caret, not entered yet */
		const gchar *end = g_utf8_offset_to_pointer(input, MIN((glong)lattice_minibuffer_get_cursor(mb), g_utf8_strlen(input, -1)));
		g_autofree gchar *typed = g_strndup(input, (gsize)(end - input));
		g_autofree gchar *before = g_strconcat(typed, self->preedit, NULL);
		g_autofree gchar *shown = g_strconcat(before, end, NULL);
		gfloat cx = left + lattice_lrg_label_width(self, before, 14.5f, LRG_FACE_REGULAR);
		GrlColor glow = lattice_lrg_color(p->highlight, 0.6);

		lattice_lrg_paint_label(self, list, shown, left, line + 11.0f, MAX(20.0f, x + width - left - 90.0f), 14.5f, LRG_FACE_REGULAR, &fg);
		if (self->input_method != NULL)
			lrg_input_method_set_client_rect(self->input_method, cx, line + 8.0f, 22.0f);

		if (self->effects.bloom)
			lrg_paint_list_shadow(list, cx, line + 11.0f, 2.0f, 19.0f, 1.0f, 8.0f, 0.0f, 0.0f, 0.0f, &glow);
		lrg_paint_list_rect(list, cx, line + 11.0f, 2.0f, 19.0f, 1.0f, &hot);
	}
	if (total > 0)
	{
		g_autofree gchar *n = g_strdup_printf("%d/%u", selected + 1, total);
		gfloat w = lattice_lrg_label_width(self, n, 12.0f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, n, x + width - 20.0f - w, line + 13.0f, 0.0f, 12.0f, LRG_FACE_REGULAR, &dim);
	}
}

static void
paint_echo(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
){
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor hot = lattice_lrg_color(self->palette.highlight, 1.0);
	GPtrArray *hints = lattice_minibuffer_get_hints(self->minibuffer);
	guint n = hints != NULL ? hints->len : 0;
	guint columns = hint_columns(width);
	guint rows = (n + columns - 1) / columns;
	guint i;

	for (i = 0; i < n; i++)
	{
		const LatticeKeyHint *h = g_ptr_array_index(hints, i);
		gfloat left = x + 20.0f + (gfloat)(i / MAX(rows, 1)) * HINT_WIDTH;
		gfloat top = y + 10.0f + (gfloat)(i % MAX(rows, 1)) * 24.0f;
		gfloat w = lattice_lrg_paint_label(self, list, lattice_key_hint_get_key(h), left, top, 0.0f, 13.0f, LRG_FACE_MONO, &hot);

		lattice_lrg_paint_label(self, list, lattice_key_hint_get_description(h), left + MAX(w, 34.0f) + 10.0f, top,
		                        HINT_WIDTH - w - 24.0f, 13.0f, LRG_FACE_REGULAR, &fg);
	}
	lattice_lrg_paint_label(self, list, lattice_minibuffer_get_sequence(self->minibuffer), x + 20.0f, y + height - 29.0f, 0.0f,
	                        14.0f, LRG_FACE_MONO, &hot);
}

/* The minibuffer, or a passing message, at the bottom of the window. */
static void
minibuffer_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	const gchar *message = NULL;
	gfloat w = MIN(width - 32.0f, 980.0f);
	gfloat left = x + (width - w) * 0.5f;
	gfloat h = minibuffer_height(self, w);

	if (h > 0.0f && lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_MESSAGE)
	{
		gfloat top = y + height - h - 16.0f;

		lattice_lrg_paint_sheet(self, list, left, top, w, h);
		if (lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
			paint_prompt(view, list, left, top, w, h);
		else
			paint_echo(self, list, left, top, w, h);
		return;
	}
	message = h > 0.0f ? lattice_minibuffer_get_message(self->minibuffer)
	          : self->status != NULL && g_get_monotonic_time() < self->status_until ? self->status : NULL;
	if (message != NULL && *message != '\0')
	{
		gfloat text = MIN(lattice_lrg_label_width(self, message, 13.5f, LRG_FACE_REGULAR), w - 40.0f);
		gfloat mx = x + (width - text) * 0.5f;

		/* not over the buttons of a call */
		if (lattice_lrg_call_is_shown(self->pane) && !lattice_lrg_is_locked(self))
			y -= 84.0f;

		lattice_lrg_paint_sheet(self, list, mx - 20.0f, y + height - 60.0f, text + 40.0f, 40.0f);
		lattice_lrg_paint_label(self, list, message, mx, y + height - 48.0f, w - 40.0f, 13.5f, LRG_FACE_REGULAR, &fg);
	}
}

static gboolean
minibuffer_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgHit *hit;

	/* only a prompt takes the pointer; else it goes to what is under */
	if (lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT)
		return FALSE;
	hit = lattice_lrg_view_clicked(view, event);
	if (hit != NULL)
		lattice_minibuffer_choose(self->minibuffer, (guint)hit->id);
	else if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_UP &&
	         lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event)) == NULL)
		lattice_minibuffer_cancel(self->minibuffer);
	return TRUE;
}

static const LatticeLrgViewFuncs minibuffer_funcs = { NULL, NULL, minibuffer_paint, NULL, NULL, minibuffer_event };

/* What an input method enters into, and shows in, the prompt. */
static void
on_prompt_composed(
	LrgInputMethod *method,
	const gchar    *commit,
	const gchar    *preedit,
	gint            cursor,
	gpointer        user_data
){
	LatticeLrgBackend *self = user_data;

	(void)method;
	(void)cursor;
	g_free(self->preedit);
	self->preedit = g_strdup(preedit);
	if (commit != NULL)
		lattice_minibuffer_insert(self->minibuffer, commit);
	lattice_lrg_wake(self);
}

static void
on_minibuffer_changed(
	LatticeMinibuffer *minibuffer,
	gpointer           user_data
){
	LatticeLrgBackend *self = user_data;

	/* without a prompt it must not stand between the pointer and the rest */
	lrg_widget_set_pointer_transparent(LRG_WIDGET(self->minibuffer_view),
	                                   lattice_minibuffer_get_state(minibuffer) != LATTICE_MINIBUFFER_PROMPT);
	/* the prompt is no widget: an input method writes into it, not into the
	 * composer behind it */
	if (self->input_method != NULL)
	{
		gboolean prompt = lattice_minibuffer_get_state(minibuffer) == LATTICE_MINIBUFFER_PROMPT;

		if (prompt != self->method_in_prompt)
		{
			self->method_in_prompt = prompt;
			g_clear_pointer(&self->preedit, g_free);
			lrg_input_method_set_client(self->input_method, prompt ? on_prompt_composed : NULL, prompt ? self : NULL, NULL);
		}
	}
	lattice_lrg_wake(self);
}

/* ── set up ───────────────────────────────────────────────────────────── */

static void
apply_profile(
	LatticeLrgBackend *self
){
	static const struct { const gchar *key; const gchar *command; } desktop[] = {
		{ "M-Up", "previous-room" }, { "M-Down", "next-room" }, { "M-End", "scroll-bottom" }, { "C-W", "close-pane" },
		{ "C-M-Right", "other-pane" }, { "C-M-Left", "previous-pane" }, { "C-M-l", "next-layout" }, { "M-$", "spell-suggest" }
	};
	g_autofree gchar *profile = lattice_config_get_string(self->config, "ui.keymap");
	g_auto(GStrv) lines = lattice_config_get_string_list(self->config, "keys.bindings");
	guint i;

	if (self->keymap != NULL)
		lattice_keymap_set_profile(self->keymap, lattice_keymap_profile_from_string(profile));
	else
		self->keymap = lattice_keymap_new(lattice_keymap_profile_from_string(profile));
	lattice_keymap_bind_messages(self->keymap);
	/* what a desktop application has, in every profile that leaves it free */
	if (lattice_keymap_lookup(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-k") == NULL)
		(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-k", "switch-room", NULL);
	for (i = 0; i < G_N_ELEMENTS(desktop); i++)
		if (lattice_keymap_lookup(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, desktop[i].key) == NULL)
			(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, desktop[i].key, desktop[i].command, NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-=", "zoom-in", NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-+", "zoom-in", NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C--", "zoom-out", NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-0", "zoom-reset", NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "Page_Up", "scroll-up", NULL);
	(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "Page_Down", "scroll-down", NULL);
	if (lattice_keymap_get_profile(self->keymap) == LATTICE_KEYMAP_PROFILE_NONE)
		(void)lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_GLOBAL, "C-q", "quit", NULL);
	for (i = 0; lines != NULL && lines[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_keymap_bind_from_string(self->keymap, lines[i], &error))
		{
			g_autofree gchar *text = g_strdup_printf("keys.bindings: %s", error->message);

			lattice_lrg_set_status(self, text);
		}
	}
}

/* Another profile, or other keys of the user's.  A key that was taken out
 * of the list works until the next start. */
void
lattice_lrg_keys_refresh(
	LatticeLrgBackend *self
){
	apply_profile(self);
	lattice_lrg_wake(self);
}

void
lattice_lrg_keys_init(
	LatticeLrgBackend *self
){
	apply_profile(self);
	self->minibuffer = lattice_minibuffer_new();
	self->commands = lattice_commands_new(self->app, self->minibuffer, self->keymap);
	register_commands(self);
	g_signal_connect(self->commands, "open-room", G_CALLBACK(on_open_room), self);
	g_signal_connect(self->commands, "open-event", G_CALLBACK(on_open_event), self);
	g_signal_connect(self->commands, "open-thread", G_CALLBACK(on_open_thread), self);
	g_signal_connect(self->commands, "open-query", G_CALLBACK(on_open_query), self);
	g_signal_connect(self->commands, "propose-query", G_CALLBACK(on_propose_query), self);
	g_signal_connect(self->commands, "focus-composer", G_CALLBACK(on_focus_composer), self);
	g_signal_connect(self->commands, "composer-text", G_CALLBACK(on_composer_text), self);
	g_signal_connect(self->commands, "copy-text", G_CALLBACK(on_copy_text), self);
	g_signal_connect(self->commands, "show-text", G_CALLBACK(on_show_text), self);
	g_signal_connect(self->commands, "attach-file", G_CALLBACK(on_attach_file), self);

	self->minibuffer_view = lattice_lrg_view_new(self, &minibuffer_funcs, NULL, NULL);
	lrg_widget_set_pointer_transparent(LRG_WIDGET(self->minibuffer_view), TRUE);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->minibuffer_view));
	g_object_unref(self->minibuffer_view);
	g_signal_connect(self->minibuffer, "changed", G_CALLBACK(on_minibuffer_changed), self);
}

void
lattice_lrg_keys_clear(
	LatticeLrgBackend *self
){
	if (self->minibuffer != NULL)
		g_signal_handlers_disconnect_by_data(self->minibuffer, self);
	if (self->commands != NULL)
		g_signal_handlers_disconnect_by_data(self->commands, self);
	g_clear_object(&self->commands);
	g_clear_object(&self->minibuffer);
	g_clear_object(&self->keymap);
}
