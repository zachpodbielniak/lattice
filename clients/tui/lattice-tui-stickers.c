/* lattice-tui-stickers.c - /sticker in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The terminal's sticker picker is the `/sticker` command: with a name it
 * sends the best match of the room's packs (local ones and the account's
 * from the server, searched by the library); without one it lists what
 * there is in the status line.  Custom emoji need nothing here: the
 * library completes `:shortcode:` and sends the image, and inbound emoji
 * are drawn as their shortcode (lattice-tui-timeline.c).
 */

#include "lattice-tui-private.h"

#include <string.h>

/* The most shortcodes the status line lists. */
#define STICKER_LIST_MAX (12)

typedef struct
{
	LatticeTuiBackend *self;  /* ref */
	gchar             *text;
} LaterStatus;

static gboolean
status_later(
	gpointer data
){
	LaterStatus *later;

	later = data;
	lattice_tui_set_status(later->self, later->text);
	g_object_unref(later->self);
	g_free(later->text);
	g_free(later);
	return G_SOURCE_REMOVE;
}

/*
 * say:
 *
 * The status line after the composer has finished with the command (it
 * sets the command's own feedback, none, once the controller returns).
 */
static void
say(
	LatticeTuiBackend *self,
	const gchar       *text
){
	LaterStatus *later;

	later = g_new0(LaterStatus, 1);
	later->self = g_object_ref(self);
	later->text = g_strdup(text);
	g_idle_add(status_later, later);
}

void
lattice_tui_sticker_command(
	LatticeTuiBackend *self,
	const gchar       *argument
){
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(GListModel) found = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	guint n;
	guint i;

	name = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	packs = lattice_app_get_sticker_packs(self->app, self->room_id, LATTICE_STICKER_USAGE_STICKER);
	found = lattice_sticker_packs_search(packs, name, LATTICE_STICKER_USAGE_STICKER,
	                                     (*name == '\0') ? STICKER_LIST_MAX + 1 : 1);
	n = g_list_model_get_n_items(found);
	if (n == 0)
	{
		g_autofree gchar *text = (*name == '\0')
		                         ? g_strdup("/sticker: no sticker packs (import one, or enable a room's)")
		                         : g_strdup_printf("/sticker: nothing called %s", name);

		say(self, text);
		return;
	}
	if (*name == '\0')
	{
		GString *line = g_string_new("/sticker NAME:");

		for (i = 0; i < n && i < STICKER_LIST_MAX; i++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, i);

			g_string_append_printf(line, " :%s:", lattice_sticker_get_shortcode(sticker));
		}
		if (n > STICKER_LIST_MAX)
			g_string_append(line, " \xe2\x80\xa6");
		say(self, line->str);
		g_string_free(line, TRUE);
		return;
	}
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, 0);

		if (self->controller == NULL)
			return;
		if (!lattice_chat_controller_send_sticker(self->controller, sticker, &error))
		{
			g_autofree gchar *text = g_strdup_printf("/sticker: %s", error->message);

			say(self, text);
		}
	}
}
