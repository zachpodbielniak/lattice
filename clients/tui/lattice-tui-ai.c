/* lattice-tui-ai.c - the terminal's AI overlay and list picker
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only; the library decides, gathers and asks
 * (src/ai/, src/keys/lattice-commands-ai.c).
 *
 * The AI overlay (TUI_OVERLAY_AI) shows a request's answer as it streams
 * in (LatticeCommands::ai-started, ::ai-delta, ::ai-failed, ::ai-result):
 * the feature, where it went (local or remote), the text wrapped and
 * scrollable, the notice and the transcript.  Keys: j/k scroll, y copies
 * (OSC 52), i puts the answer in the composer (a rephrase: only in the
 * room the draft came from), c captures it to org (/capture, when the
 * org-capture plugin is on), s stops a running request, Esc closes.
 * Everything is drawn as text; the library has already removed control
 * characters and escapes, and ncurses draws what is left literally.
 *
 * The list picker (TUI_OVERLAY_PICK) chooses an AI option's value from a
 * list instead of typing it: the provider's models, the levels a model
 * takes, an enum's choices.  Typing filters, j/k (or arrows) move, Enter
 * chooses, Esc goes back to the settings.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* ── the AI overlay ──────────────────────────────────────────────────── */

static void
ai_clear(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->ai_result, lattice_ai_result_unref);
	g_free(self->ai_source);
	self->ai_source = NULL;
	g_free(self->ai_room_id);
	self->ai_room_id = NULL;
	if (self->ai_text != NULL)
		g_string_truncate(self->ai_text, 0);
}

static void
on_ai_started(
	LatticeCommands  *commands,
	LatticeAiRequest *request,
	const gchar      *destination,
	gpointer          user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	ai_clear(self);
	if (self->ai_text == NULL)
		self->ai_text = g_string_new(NULL);
	self->ai_feature = lattice_ai_request_get_feature(request);
	self->ai_source = g_strdup_printf("via %s", destination);
	self->ai_room_id = g_strdup(lattice_ai_request_get_room_id(request) != NULL ?
	                            lattice_ai_request_get_room_id(request) : self->room_id);
	self->ai_running = TRUE;
	lattice_tui_overlay_open(self, TUI_OVERLAY_AI);
}

static void
on_ai_delta(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	if (!self->ai_running || self->ai_text == NULL)
		return;
	g_string_append(self->ai_text, text);
	lattice_tui_queue_redraw(self);
}

static void
on_ai_failed(
	LatticeCommands *commands,
	const gchar     *message,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	if (!self->ai_running)
		return;
	self->ai_running = FALSE;
	if (self->ai_text != NULL)
		g_string_append_printf(self->ai_text, "%s\xe2\x80\x94 %s", self->ai_text->len > 0 ? "\n\n" : "",
		                       message != NULL && *message != '\0' ? message : "Stopped.");
	lattice_tui_queue_redraw(self);
}

static gboolean
on_ai_result(
	LatticeCommands *commands,
	LatticeAiResult *result,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	if (self->ai_text == NULL)
		self->ai_text = g_string_new(NULL);
	g_clear_pointer(&self->ai_result, lattice_ai_result_unref);
	self->ai_result = lattice_ai_result_ref(result);
	self->ai_feature = lattice_ai_result_get_feature(result);
	g_free(self->ai_source);
	self->ai_source = lattice_ai_result_describe_source(result);
	/* the whole, cleaned answer replaces the pieces */
	g_string_assign(self->ai_text, lattice_ai_result_get_text(result));
	if (lattice_ai_result_get_notice(result) != NULL)
		g_string_append_printf(self->ai_text, "\n\n(%s)", lattice_ai_result_get_notice(result));
	if (lattice_ai_result_get_transcript(result) != NULL)
		g_string_append_printf(self->ai_text, "\n\nTranscript:\n%s", lattice_ai_result_get_transcript(result));
	self->ai_running = FALSE;
	if (self->overlay != TUI_OVERLAY_AI)
		lattice_tui_overlay_open(self, TUI_OVERLAY_AI);
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* the org-capture plugin's /capture, when it is on */
static gboolean
can_capture(
	LatticeTuiBackend *self
){
	LatticePluginManager *plugins = self->app != NULL ? lattice_app_get_plugins(self->app) : NULL;

	return plugins != NULL && lattice_plugin_manager_is_command(plugins, "/capture x");
}

void
lattice_tui_ai_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *title = NULL;
	GString *keys;
	gint y;
	gint x;
	gint h;
	gint w;
	gint shown;
	gint i;
	gboolean remote = self->ai_result != NULL ? lattice_ai_result_get_remote(self->ai_result) :
	                  self->ai_source != NULL && strstr(self->ai_source, "(remote)") != NULL;

	title = g_strdup_printf("%s%s", lattice_ai_feature_get_label(self->ai_feature),
	                        self->ai_running ? " \xe2\x80\xa6" : "");
	w = MIN(self->cols - 2, 100);
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, title);
	/* the box's title is on y + 1 */
	lattice_tui_draw_text(y + 2, x + 2, w - 4, self->ai_source != NULL ? self->ai_source : "", A_NORMAL,
	                      remote ? PAIR_WARNING : PAIR_POPUP_DIM);
	rows = lattice_tui_wrap_rows(self->ai_text != NULL && self->ai_text->len > 0 ? self->ai_text->str : "\xe2\x80\xa6",
	                             w - 4);
	shown = MAX(h - 7, 1);
	/* while it streams, follow the end */
	if (self->ai_running)
		self->ov_top = MAX((gint)rows->len - shown, 0);
	self->ov_top = CLAMP(self->ov_top, 0, MAX((gint)rows->len - shown, 0));
	for (i = 0; i < shown && self->ov_top + i < (gint)rows->len; i++)
		lattice_tui_draw_text(y + 4 + i, x + 2, w - 4, g_ptr_array_index(rows, (guint)(self->ov_top + i)), A_NORMAL,
		                      PAIR_POPUP);
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_BOLD, PAIR_POPUP);
	keys = g_string_new(NULL);
	if (self->ai_running)
		g_string_append(keys, "s stop \xc2\xb7 ");
	else if (self->ai_result != NULL)
	{
		g_string_append(keys, "y copy \xc2\xb7 ");
		g_string_append(keys, self->ai_feature == LATTICE_AI_FEATURE_REPHRASE ? "i replace the draft \xc2\xb7 "
		                                                                       : "i insert \xc2\xb7 ");
		if ((self->ai_feature == LATTICE_AI_FEATURE_ACTION_ITEMS || self->ai_feature == LATTICE_AI_FEATURE_CALL_NOTES)
		    && can_capture(self))
			g_string_append(keys, "c capture \xc2\xb7 ");
	}
	if ((gint)rows->len > shown)
		g_string_append(keys, "j/k scroll \xc2\xb7 ");
	g_string_append(keys, "Esc close");
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, keys->str, A_NORMAL, PAIR_POPUP_DIM);
	g_string_free(keys, TRUE);
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
}

gboolean
lattice_tui_ai_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	gint page = MAX(self->rows - 9, 1);
	const gchar *text = self->ai_result != NULL ? lattice_ai_result_get_text(self->ai_result) : NULL;

	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if (!function_key && ch == 's' && self->ai_running && self->commands != NULL)
		lattice_commands_ai_stop(self->commands);
	else if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_top++;
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_top = MAX(self->ov_top - 1, 0);
	else if ((function_key && ch == KEY_NPAGE) || (!function_key && ch == ' '))
		self->ov_top += page;
	else if (function_key && ch == KEY_PPAGE)
		self->ov_top = MAX(self->ov_top - page, 0);
	else if (!function_key && ch == 'y' && text != NULL)
		set_status(self, lattice_tui_copy_text(self, text) ? "Copied" : "Too long to copy");
	else if (!function_key && ch == 'i' && text != NULL)
	{
		/* only into the room the request was for: a room switch keeps the draft */
		if (self->room_id == NULL || g_strcmp0(self->room_id, self->ai_room_id) != 0)
			set_status(self, "That was for another room");
		else
		{
			lattice_tui_composer_set_text(self, text);
			lattice_tui_overlay_close(self);
			return TRUE;
		}
	}
	else if (!function_key && ch == 'c' && text != NULL && can_capture(self))
	{
		g_autofree gchar *line = g_strconcat("/capture ", text, NULL);
		g_autofree gchar *output = NULL;
		g_autoptr(GError) error = NULL;

		if (!lattice_plugin_manager_run_command(lattice_app_get_plugins(self->app), self->ai_room_id, line,
		                                        &output, &error))
			set_status(self, error->message);
		else
			set_status(self, output != NULL ? output : "Captured");
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/**
 * lattice_tui_ai_connect:
 * @self: the backend
 *
 * Shows AI answers in the AI overlay.  Called once the commands exist.
 */
void
lattice_tui_ai_connect(
	LatticeTuiBackend *self
){
	g_signal_connect(self->commands, "ai-started", G_CALLBACK(on_ai_started), self);
	g_signal_connect(self->commands, "ai-delta", G_CALLBACK(on_ai_delta), self);
	g_signal_connect(self->commands, "ai-failed", G_CALLBACK(on_ai_failed), self);
	g_signal_connect(self->commands, "ai-result", G_CALLBACK(on_ai_result), self);
}

/**
 * lattice_tui_ai_free:
 * @self: the backend
 */
void
lattice_tui_ai_free(
	LatticeTuiBackend *self
){
	ai_clear(self);
	if (self->ai_text != NULL)
		g_string_free(self->ai_text, TRUE);
	self->ai_text = NULL;
	g_clear_pointer(&self->pick_choices, g_strfreev);
	g_clear_pointer(&self->pick_key, g_free);
}

/* ── the list picker ─────────────────────────────────────────────────── */

/* the choices that match the filter, as indexes into pick_choices */
static GArray *
pick_matches(
	LatticeTuiBackend *self
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autofree gchar *needle = g_utf8_strdown(self->ov_edit->str, -1);
	guint i;

	for (i = 0; self->pick_choices != NULL && self->pick_choices[i] != NULL; i++)
	{
		g_autofree gchar *hay = g_utf8_strdown(self->pick_choices[i], -1);

		if (*needle == '\0' || strstr(hay, needle) != NULL)
			g_array_append_val(out, i);
	}
	return out;
}

/* what a value looks like in the list */
static gchar *
pick_label(
	LatticeTuiBackend *self,
	const gchar       *value
){
	if (*value == '\0')
		return g_strdup("Default (the provider's)");
	if (g_strcmp0(value, "default") == 0 && g_str_has_suffix(self->pick_key, ".effort"))
		return g_strdup("Default (send none)");
	if (g_str_has_suffix(self->pick_key, ".model") && lattice_ai_model_is_cloud(value))
		return g_strdup_printf("%s (remote)", value);
	return g_strdup(value);
}

/**
 * lattice_tui_pick_open:
 * @self: the backend
 * @key: the option
 * @choices: (transfer full): its choices
 * @current: (nullable): its value now
 *
 * Opens the picker over the settings; Enter writes the chosen value
 * through the settings' confirmation rules.
 */
void
lattice_tui_pick_open(
	LatticeTuiBackend *self,
	const gchar       *key,
	GStrv              choices,
	const gchar       *current
){
	guint i;
	gint settings_sel = self->ov_sel;

	g_clear_pointer(&self->pick_choices, g_strfreev);
	g_free(self->pick_key);
	self->pick_key = g_strdup(key);
	self->pick_choices = choices;
	self->pick_return_sel = settings_sel;
	lattice_tui_overlay_open(self, TUI_OVERLAY_PICK);
	for (i = 0; choices != NULL && choices[i] != NULL; i++)
		if (g_strcmp0(choices[i], current != NULL ? current : "") == 0)
			self->ov_sel = (gint)i;
}

static void
pick_close(
	LatticeTuiBackend *self
){
	gint back = self->pick_return_sel;

	lattice_tui_overlay_open(self, TUI_OVERLAY_SETTINGS);
	self->ov_sel = back;
}

void
lattice_tui_pick_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GArray) matches = pick_matches(self);
	g_autofree gchar *title = g_strdup_printf("Choose %s", self->pick_key != NULL ? self->pick_key : "");
	g_autofree gchar *filter = NULL;
	gint y;
	gint x;
	gint h;
	gint w;
	gint shown;
	gint i;

	w = MIN(self->cols - 2, 70);
	h = MIN(self->rows - 2, (gint)matches->len + 8);
	h = MAX(h, 8);
	lattice_tui_draw_box(self, &y, &x, &h, &w, title);
	filter = g_strdup_printf("Filter: %s", self->ov_edit->str);
	lattice_tui_draw_text(y + 2, x + 2, w - 4, filter, A_NORMAL, PAIR_POPUP_DIM);
	shown = MAX(h - 6, 1);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX((gint)matches->len - 1, 0));
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	if (self->ov_sel >= self->ov_top + shown)
		self->ov_top = self->ov_sel - shown + 1;
	for (i = 0; i < shown && self->ov_top + i < (gint)matches->len; i++)
	{
		guint idx = g_array_index(matches, guint, (guint)(self->ov_top + i));
		g_autofree gchar *label = pick_label(self, self->pick_choices[idx]);
		g_autofree gchar *row = g_strdup_printf("%s %s", self->ov_top + i == self->ov_sel ? "\xe2\x96\xb8" : " ", label);

		lattice_tui_draw_text(y + 3 + i, x + 2, w - 4, row, self->ov_top + i == self->ov_sel ? A_REVERSE : A_NORMAL,
		                      PAIR_POPUP);
	}
	if (matches->len == 0)
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "(nothing matches)", A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "type to filter \xc2\xb7 j/k move \xc2\xb7 Enter choose \xc2\xb7 Esc back",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

gboolean
lattice_tui_pick_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GArray) matches = pick_matches(self);

	if (!function_key && ch == 27)
	{
		pick_close(self);
		return TRUE;
	}
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 14))
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)matches->len - 1, 0));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 16))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
	{
		g_autofree gchar *key = g_strdup(self->pick_key);
		g_autofree gchar *value = NULL;

		if (matches->len == 0)
			return TRUE;
		value = g_strdup(self->pick_choices[g_array_index(matches, guint, (guint)self->ov_sel)]);
		pick_close(self);
		lattice_tui_settings_request(self, key, value);
		return TRUE;
	}
	else if ((function_key && ch == KEY_BACKSPACE) || (!function_key && (ch == 127 || ch == 8)))
	{
		if (self->ov_edit->len > 0)
		{
			const gchar *end = self->ov_edit->str + self->ov_edit->len;
			const gchar *prev = g_utf8_find_prev_char(self->ov_edit->str, end);

			g_string_truncate(self->ov_edit, (gsize)(prev - self->ov_edit->str));
			self->ov_sel = 0;
		}
	}
	else if (!function_key && ch == 'j' && self->ov_edit->len == 0)
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)matches->len - 1, 0));
	else if (!function_key && ch == 'k' && self->ov_edit->len == 0)
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch >= 32)
	{
		gchar one[8] = { 0 };

		g_unichar_to_utf8((gunichar)ch, one);
		g_string_append(self->ov_edit, one);
		self->ov_sel = 0;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
