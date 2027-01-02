/* lattice-media-picker.c - a plugin's wall of pictures to choose one from and send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A plugin holding the `media` capability opens a picker from one of its
 * /commands (lattice.media_picker_open()), names groups in it (a GIF
 * provider each: lattice.media_picker_group()), adds pictures to them
 * (lattice.media_picker_add(): a title, a preview URL, the picture's URL,
 * its size) and says when a group is done (lattice.media_picker_done(),
 * with a status line and a token for the next page).  Frontends draw it
 * (LatticeApp::plugin-media-picker) and the user picks one picture,
 * which lattice sends to the room the command was typed in.
 *
 * The plugin only ever handles text: URLs and titles.  Every byte of a
 * picture is fetched and checked here, never by the plugin:
 *
 *   - URLs were checked when they were added: https (http only to this
 *     computer), no credentials, an origin in the plugin's approved
 *     network scope (lattice_plugin_manager_picker_add_internal());
 *   - fetches go through the plugin manager's session: matrix.proxy (a
 *     proxy that cannot be used means no fetch), no redirects, a size
 *     cap read before the body (LATTICE_MEDIA_PICKER_MAX_PREVIEW_BYTES,
 *     LATTICE_MEDIA_PICKER_MAX_PICK_BYTES);
 *   - the bytes must be a PNG, JPEG, GIF or WebP by their magic bytes,
 *     with a header size of at most 4096 a side, before a
 *     frontend decodes them or the app sends them;
 *   - the room is the command's, recorded when the picker was opened:
 *     the plugin cannot name another;
 *   - titles, group names and status lines are cleaned to one line of
 *     plain text, bidi overrides and isolates removed (picker_clean()
 *     in the manager).
 *
 * A plugin holding `choices` fills its groups with cards instead
 * (lattice.choice_add(): a title, a note such as "2021, available", a
 * description, a poster and up to LATTICE_MEDIA_PICKER_MAX_ACTIONS named
 * actions).  Nothing of a card is ever sent to the room: the action the
 * user picks goes back to the plugin (lattice_media_picker_act(), its
 * `choice` hook), which says how it went (lattice.choice_update()).
 *
 * A picker is one /command's: a second one from the same plugin closes
 * the first, and choosing a picture closes it.  Closing cancels its
 * fetches.  lattice_media_picker_new_demo() is a picker with generated
 * GIFs and no network, for the demo and screenshots.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"
#include "plugin/lattice-media-picker-private.h"

#include <string.h>

/* the widest or tallest picture a picker takes (the header says) */
#define PICK_MAX_SIDE (4096)

/* ── items ───────────────────────────────────────────────────────────── */

/**
 * LatticeMediaPickerItem:
 *
 * One picture in a picker: its group, its title (one line of plain
 * text) and its size as the plugin said (0 when it did not).  The URLs
 * stay inside lattice.
 */
struct _LatticeMediaPickerItem
{
	GObject  parent_instance;

	gchar   *group;
	gchar   *title;
	gchar   *preview_url;
	gchar   *url;
	guint    width;
	guint    height;
	guint    seed;        /* the demo's: which generated GIF */

	/* a card's (lattice.choice_add()) */
	gboolean card;
	gboolean busy;        /* an action went to the plugin, no answer yet */
	gchar   *token;       /* the plugin's name for it */
	gchar   *note;        /* (nullable) one line */
	gchar   *detail;      /* (nullable) a description */
	gchar  **actions;     /* (nullable) what can be done with it */
};

enum
{
	ITEM_SIGNAL_CHANGED,
	N_ITEM_SIGNALS
};

static guint item_signals[N_ITEM_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeMediaPickerItem, lattice_media_picker_item, G_TYPE_OBJECT)

static void
lattice_media_picker_item_finalize(
	GObject *object
){
	LatticeMediaPickerItem *self = LATTICE_MEDIA_PICKER_ITEM(object);

	g_free(self->group);
	g_free(self->title);
	g_free(self->preview_url);
	g_free(self->url);
	g_free(self->token);
	g_free(self->note);
	g_free(self->detail);
	g_strfreev(self->actions);
	G_OBJECT_CLASS(lattice_media_picker_item_parent_class)->finalize(object);
}

static void
lattice_media_picker_item_class_init(
	LatticeMediaPickerItemClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_media_picker_item_finalize;

	/**
	 * LatticeMediaPickerItem::changed:
	 * @self: a card
	 *
	 * Its note, its actions or whether it is busy changed.
	 *
	 * Since: 0.76.0
	 */
	item_signals[ITEM_SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                                 NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_media_picker_item_init(
	LatticeMediaPickerItem *self
){
	(void)self;
}

/**
 * lattice_media_picker_item_get_group:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: (transfer none): the group (tab) it is in
 */
const gchar *
lattice_media_picker_item_get_group(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), NULL);
	return self->group;
}

/**
 * lattice_media_picker_item_get_title:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: (transfer none): one line of plain text ("" when it has none)
 */
const gchar *
lattice_media_picker_item_get_title(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), NULL);
	return self->title;
}

/**
 * lattice_media_picker_item_get_width:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: the width the plugin gave (0: unknown); a frontend sizes its
 *   cell from it before the preview arrives
 */
guint
lattice_media_picker_item_get_width(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), 0);
	return self->width;
}

/**
 * lattice_media_picker_item_get_height:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: the height the plugin gave (0: unknown)
 */
guint
lattice_media_picker_item_get_height(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), 0);
	return self->height;
}

/**
 * lattice_media_picker_item_get_is_card:
 * @self: a #LatticeMediaPickerItem
 *
 * A card is something to act on, not a picture to send: a frontend shows
 * its title, note and description, and its actions
 * (lattice_media_picker_act()).
 *
 * Returns: whether it is a card
 *
 * Since: 0.76.0
 */
gboolean
lattice_media_picker_item_get_is_card(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), FALSE);
	return self->card;
}

/**
 * lattice_media_picker_item_get_has_preview:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: whether there is a picture to load; a card may have none
 *
 * Since: 0.76.0
 */
gboolean
lattice_media_picker_item_get_has_preview(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), FALSE);
	return self->preview_url != NULL && *self->preview_url != '\0';
}

/**
 * lattice_media_picker_item_get_note:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: (transfer none) (nullable): a card's line under the title
 *   ("2021, available"), plain text, or %NULL
 *
 * Since: 0.76.0
 */
const gchar *
lattice_media_picker_item_get_note(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), NULL);
	return self->note;
}

/**
 * lattice_media_picker_item_get_detail:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: (transfer none) (nullable): a card's description, plain text,
 *   or %NULL
 *
 * Since: 0.76.0
 */
const gchar *
lattice_media_picker_item_get_detail(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), NULL);
	return self->detail;
}

/**
 * lattice_media_picker_item_get_actions:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the names
 *   of what can be done with a card now, at most
 *   %LATTICE_MEDIA_PICKER_MAX_ACTIONS; %NULL when there is nothing
 *
 * Since: 0.76.0
 */
const gchar * const *
lattice_media_picker_item_get_actions(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), NULL);
	return (const gchar * const *)self->actions;
}

/**
 * lattice_media_picker_item_get_busy:
 * @self: a #LatticeMediaPickerItem
 *
 * Returns: whether an action went to the plugin that it has not answered
 *
 * Since: 0.76.0
 */
gboolean
lattice_media_picker_item_get_busy(
	LatticeMediaPickerItem *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(self), FALSE);
	return self->busy;
}

/* ── the picker ──────────────────────────────────────────────────────── */

typedef struct
{
	gchar      *name;
	GListStore *items;     /* LatticeMediaPickerItem */
	gboolean    loading;
	gchar      *status;    /* (nullable) a line from the plugin */
	gchar      *next;      /* (nullable) the next page's token */
} Group;

static void
group_free(
	gpointer data
){
	Group *g = data;

	g_free(g->name);
	g_object_unref(g->items);
	g_free(g->status);
	g_free(g->next);
	g_free(g);
}

/**
 * LatticeMediaPicker:
 *
 * A plugin's pictures to choose from, in groups (a provider each, say),
 * for one room.  See the file's comment for what lattice checks.
 */
struct _LatticeMediaPicker
{
	GObject                     parent_instance;

	GWeakRef                    manager;
	gchar                      *id;
	gchar                      *plugin_id;
	gchar                      *room_id;
	gchar                      *title;
	GPtrArray                  *groups;      /* Group, in the order they came */
	guint                       count;       /* items over all groups */
	gboolean                    closed;
	gboolean                    demo;
	GCancellable               *cancellable; /* every fetch's; cancelled on close */

	LatticeMediaPickerSendFunc  send;
	gpointer                    send_data;
	GDestroyNotify              send_destroy;
};

G_DEFINE_FINAL_TYPE(LatticeMediaPicker, lattice_media_picker, G_TYPE_OBJECT)

enum
{
	SIGNAL_GROUP_CHANGED,
	SIGNAL_CLOSED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_media_picker_dispose(
	GObject *object
){
	LatticeMediaPicker *self = LATTICE_MEDIA_PICKER(object);

	g_cancellable_cancel(self->cancellable);
	if (self->send_destroy != NULL && self->send_data != NULL)
		self->send_destroy(self->send_data);
	self->send_data = NULL;
	self->send_destroy = NULL;
	self->send = NULL;
	G_OBJECT_CLASS(lattice_media_picker_parent_class)->dispose(object);
}

static void
lattice_media_picker_finalize(
	GObject *object
){
	LatticeMediaPicker *self = LATTICE_MEDIA_PICKER(object);

	g_weak_ref_clear(&self->manager);
	g_free(self->id);
	g_free(self->plugin_id);
	g_free(self->room_id);
	g_free(self->title);
	g_ptr_array_unref(self->groups);
	g_object_unref(self->cancellable);
	G_OBJECT_CLASS(lattice_media_picker_parent_class)->finalize(object);
}

static void
lattice_media_picker_class_init(
	LatticeMediaPickerClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_media_picker_dispose;
	object_class->finalize = lattice_media_picker_finalize;

	/**
	 * LatticeMediaPicker::group-changed:
	 * @self: the picker
	 * @group: the group
	 *
	 * A group appeared, or its state changed: loading, done, its status
	 * line, whether there is more.  Its pictures are a #GListModel of
	 * their own (lattice_media_picker_get_items()).
	 */
	signals[SIGNAL_GROUP_CHANGED] = g_signal_new("group-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeMediaPicker::closed:
	 * @self: the picker
	 *
	 * The picker is closed: a picture was sent from it, the user closed
	 * it, the plugin opened another or went away.  Frontends close what
	 * shows it.
	 */
	signals[SIGNAL_CLOSED] = g_signal_new("closed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                      G_TYPE_NONE, 0);
}

static void
lattice_media_picker_init(
	LatticeMediaPicker *self
){
	g_weak_ref_init(&self->manager, NULL);
	self->groups = g_ptr_array_new_with_free_func(group_free);
	self->cancellable = g_cancellable_new();
}

/*
 * lattice_media_picker_new_internal:
 *
 * A picker the plugin manager made for @plugin_id's command in @room_id.
 * @title is already clean.
 */
LatticeMediaPicker *
lattice_media_picker_new_internal(
	LatticePluginManager *manager,
	const gchar          *id,
	const gchar          *plugin_id,
	const gchar          *room_id,
	const gchar          *title
){
	LatticeMediaPicker *self;

	self = g_object_new(LATTICE_TYPE_MEDIA_PICKER, NULL);
	g_weak_ref_set(&self->manager, manager);
	self->id = g_strdup(id);
	self->plugin_id = g_strdup(plugin_id);
	self->room_id = g_strdup(room_id);
	self->title = g_strdup(title);
	return self;
}

/*
 * lattice_media_picker_set_sender_internal:
 *
 * Who sends a chosen picture (the app); @destroy frees @data with the
 * picker.
 */
void
lattice_media_picker_set_sender_internal(
	LatticeMediaPicker         *self,
	LatticeMediaPickerSendFunc  send,
	gpointer                    data,
	GDestroyNotify              destroy
){
	g_return_if_fail(LATTICE_IS_MEDIA_PICKER(self));
	if (self->send_destroy != NULL && self->send_data != NULL)
		self->send_destroy(self->send_data);
	self->send = send;
	self->send_data = data;
	self->send_destroy = destroy;
}

static Group *
find_group(
	LatticeMediaPicker *self,
	const gchar        *name
){
	guint i;

	for (i = 0; name != NULL && i < self->groups->len; i++)
	{
		Group *g = g_ptr_array_index(self->groups, i);

		if (strcmp(g->name, name) == 0)
			return g;
	}
	return NULL;
}

/* The group @name, made (loading) if it is new and there is room. */
static Group *
ensure_group(
	LatticeMediaPicker  *self,
	const gchar         *name,
	GError             **error
){
	Group *g;

	g = find_group(self, name);
	if (g != NULL)
		return g;
	if (self->groups->len >= LATTICE_MEDIA_PICKER_MAX_GROUPS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "a picker holds at most %d groups",
		            LATTICE_MEDIA_PICKER_MAX_GROUPS);
		return NULL;
	}
	g = g_new0(Group, 1);
	g->name = g_strdup(name);
	g->items = g_list_store_new(LATTICE_TYPE_MEDIA_PICKER_ITEM);
	g->loading = TRUE;
	g_ptr_array_add(self->groups, g);
	return g;
}

/*
 * lattice_media_picker_open_group_internal:
 *
 * lattice.media_picker_group(): a group shown at once, loading, before
 * any of its pictures arrive (a provider asked).  @group is clean.
 */
gboolean
lattice_media_picker_open_group_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	GError             **error
){
	Group *g;

	if (self->closed)
		return TRUE;
	g = ensure_group(self, group, error);
	if (g == NULL)
		return FALSE;
	g->loading = TRUE;
	g_signal_emit(self, signals[SIGNAL_GROUP_CHANGED], 0, g->name);
	return TRUE;
}

/*
 * lattice_media_picker_add_internal:
 *
 * lattice.media_picker_add(), the URLs and texts already checked and
 * cleaned by the manager.  A picker that is full
 * (LATTICE_MEDIA_PICKER_MAX_ITEMS) takes nothing more, and a closed one
 * nothing at all, both without an error: that would end the plugin's call
 * in the middle, with the group still loading.
 */
gboolean
lattice_media_picker_add_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	const gchar         *title,
	const gchar         *preview_url,
	const gchar         *url,
	guint                width,
	guint                height,
	GError             **error
){
	g_autoptr(LatticeMediaPickerItem) item = NULL;
	Group *g;

	if (self->closed)
		return TRUE;
	if (self->count >= LATTICE_MEDIA_PICKER_MAX_ITEMS)
		return TRUE;
	g = ensure_group(self, group, error);
	if (g == NULL)
		return FALSE;
	item = g_object_new(LATTICE_TYPE_MEDIA_PICKER_ITEM, NULL);
	item->group = g_strdup(g->name);
	item->title = g_strdup(title != NULL ? title : "");
	item->preview_url = g_strdup(preview_url);
	item->url = g_strdup(url);
	item->width = MIN(width, (guint)LATTICE_MEDIA_MAX_DIMENSION);
	item->height = MIN(height, (guint)LATTICE_MEDIA_MAX_DIMENSION);
	item->seed = self->count;
	self->count++;
	g_list_store_append(g->items, item);
	return TRUE;
}

/* @actions as a card keeps them: NULL for none */
static gchar **
actions_dup(
	const gchar * const *actions
){
	return (actions != NULL && actions[0] != NULL) ? g_strdupv((gchar **)actions) : NULL;
}

/*
 * lattice_media_picker_add_card_internal:
 *
 * lattice.choice_add(), everything already checked and cleaned by the
 * manager.  @preview_url "" or NULL: no poster.  Limits and a closed
 * picker as lattice_media_picker_add_internal().
 */
gboolean
lattice_media_picker_add_card_internal(
	LatticeMediaPicker   *self,
	const gchar          *group,
	const gchar          *token,
	const gchar          *title,
	const gchar          *note,
	const gchar          *detail,
	const gchar          *preview_url,
	const gchar * const  *actions,
	GError              **error
){
	g_autoptr(LatticeMediaPickerItem) item = NULL;
	Group *g;

	if (self->closed)
		return TRUE;
	if (self->count >= LATTICE_MEDIA_PICKER_MAX_ITEMS)
		return TRUE;
	g = ensure_group(self, group, error);
	if (g == NULL)
		return FALSE;
	item = g_object_new(LATTICE_TYPE_MEDIA_PICKER_ITEM, NULL);
	item->card = TRUE;
	item->group = g_strdup(g->name);
	item->token = g_strdup(token);
	item->title = g_strdup(title != NULL ? title : "");
	item->note = (note != NULL && *note != '\0') ? g_strdup(note) : NULL;
	item->detail = (detail != NULL && *detail != '\0') ? g_strdup(detail) : NULL;
	item->preview_url = (preview_url != NULL && *preview_url != '\0') ? g_strdup(preview_url) : NULL;
	item->actions = actions_dup(actions);
	item->seed = self->count;
	self->count++;
	g_list_store_append(g->items, item);
	return TRUE;
}

/*
 * lattice_media_picker_update_card_internal:
 *
 * lattice.choice_update(): every card named @token gets @note and
 * @actions, and is no longer busy.  One that is not there is no error.
 */
void
lattice_media_picker_update_card_internal(
	LatticeMediaPicker  *self,
	const gchar         *token,
	const gchar         *note,
	const gchar * const *actions
){
	guint i;
	guint j;

	if (self->closed)
		return;
	for (i = 0; i < self->groups->len; i++)
	{
		Group *g = g_ptr_array_index(self->groups, i);
		gboolean found = FALSE;

		for (j = 0; j < g_list_model_get_n_items(G_LIST_MODEL(g->items)); j++)
		{
			g_autoptr(LatticeMediaPickerItem) item = g_list_model_get_item(G_LIST_MODEL(g->items), j);

			if (!item->card || g_strcmp0(item->token, token) != 0)
				continue;
			g_free(item->note);
			item->note = (note != NULL && *note != '\0') ? g_strdup(note) : NULL;
			g_strfreev(item->actions);
			item->actions = actions_dup(actions);
			item->busy = FALSE;
			found = TRUE;
			g_signal_emit(item, item_signals[ITEM_SIGNAL_CHANGED], 0);
		}
		if (found)
			g_signal_emit(self, signals[SIGNAL_GROUP_CHANGED], 0, g->name);
	}
}

/*
 * lattice_media_picker_done_internal:
 *
 * lattice.media_picker_done(): @group is no longer loading; @status (one
 * clean line, "" or NULL none) says how it went; @next (NULL or "": no
 * more) is the token lattice.media_picker_more's hook gets back.
 */
gboolean
lattice_media_picker_done_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	const gchar         *status,
	const gchar         *next,
	GError             **error
){
	Group *g;

	if (self->closed)
		return TRUE;
	g = ensure_group(self, group, error);
	if (g == NULL)
		return FALSE;
	g->loading = FALSE;
	g_free(g->status);
	g->status = (status != NULL && *status != '\0') ? g_strdup(status) : NULL;
	g_free(g->next);
	g->next = (next != NULL && *next != '\0') ? g_strdup(next) : NULL;
	g_signal_emit(self, signals[SIGNAL_GROUP_CHANGED], 0, g->name);
	return TRUE;
}

/*
 * lattice_media_picker_end_loading_internal:
 *
 * The plugin failed: every group still loading ends with @status, and may
 * be filled all the same by an answer that comes later.
 */
void
lattice_media_picker_end_loading_internal(
	LatticeMediaPicker *self,
	const gchar        *status
){
	guint i;

	for (i = 0; !self->closed && i < self->groups->len; i++)
	{
		Group *g = g_ptr_array_index(self->groups, i);

		if (g->loading)
			(void)lattice_media_picker_done_internal(self, g->name, status, NULL, NULL);
	}
}

/* the number of pictures over every group */
guint
lattice_media_picker_count_internal(
	LatticeMediaPicker *self
){
	return self->count;
}

/* whether the plugin named @group already */
gboolean
lattice_media_picker_has_group_internal(
	LatticeMediaPicker *self,
	const gchar        *group
){
	return find_group(self, group) != NULL;
}

/* ── the public getters ──────────────────────────────────────────────── */

/**
 * lattice_media_picker_get_id:
 * @self: a #LatticeMediaPicker
 *
 * Returns: (transfer none): its id ("pick-3"), unique in this process
 */
const gchar *
lattice_media_picker_get_id(
	LatticeMediaPicker *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	return self->id;
}

/**
 * lattice_media_picker_get_plugin_id:
 * @self: a #LatticeMediaPicker
 *
 * Returns: (transfer none): the plugin that opened it ("demo" for the demo)
 */
const gchar *
lattice_media_picker_get_plugin_id(
	LatticeMediaPicker *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	return self->plugin_id;
}

/**
 * lattice_media_picker_get_room_id:
 * @self: a #LatticeMediaPicker
 *
 * Returns: (transfer none): the room a chosen picture is sent to: the one
 *   the command was typed in
 */
const gchar *
lattice_media_picker_get_room_id(
	LatticeMediaPicker *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	return self->room_id;
}

/**
 * lattice_media_picker_get_title:
 * @self: a #LatticeMediaPicker
 *
 * Returns: (transfer none): one line of plain text ("GIFs: penguins")
 */
const gchar *
lattice_media_picker_get_title(
	LatticeMediaPicker *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	return self->title;
}

/**
 * lattice_media_picker_dup_groups:
 * @self: a #LatticeMediaPicker
 *
 * Returns: (transfer full) (array zero-terminated=1): the groups, in the
 *   order they came (a frontend's tabs)
 */
gchar **
lattice_media_picker_dup_groups(
	LatticeMediaPicker *self
){
	GStrvBuilder *builder;
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; i < self->groups->len; i++)
		g_strv_builder_add(builder, ((Group *)g_ptr_array_index(self->groups, i))->name);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_media_picker_get_items:
 * @self: a #LatticeMediaPicker
 * @group: a group from lattice_media_picker_dup_groups()
 *
 * Returns: (transfer none) (nullable): the group's pictures, a
 *   #GListModel of #LatticeMediaPickerItem that grows as the plugin adds
 *   them; %NULL for a group the picker does not have
 */
GListModel *
lattice_media_picker_get_items(
	LatticeMediaPicker *self,
	const gchar        *group
){
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	g = find_group(self, group);
	return g != NULL ? G_LIST_MODEL(g->items) : NULL;
}

/**
 * lattice_media_picker_lookup:
 * @self: a #LatticeMediaPicker
 * @group: a group
 * @position: a picture's position in it
 *
 * Returns: (transfer none) (nullable): the picture, or %NULL
 */
LatticeMediaPickerItem *
lattice_media_picker_lookup(
	LatticeMediaPicker *self,
	const gchar        *group,
	guint               position
){
	g_autoptr(LatticeMediaPickerItem) item = NULL;
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	g = find_group(self, group);
	if (g == NULL || position >= g_list_model_get_n_items(G_LIST_MODEL(g->items)))
		return NULL;
	item = g_list_model_get_item(G_LIST_MODEL(g->items), position);
	return item;   /* the store keeps it alive */
}

/**
 * lattice_media_picker_get_group_loading:
 * @self: a #LatticeMediaPicker
 * @group: a group
 *
 * Returns: whether the plugin is still filling @group
 */
gboolean
lattice_media_picker_get_group_loading(
	LatticeMediaPicker *self,
	const gchar        *group
){
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), FALSE);
	g = find_group(self, group);
	return g != NULL && g->loading;
}

/**
 * lattice_media_picker_get_group_status:
 * @self: a #LatticeMediaPicker
 * @group: a group
 *
 * Returns: (transfer none) (nullable): the plugin's line about @group (an
 *   error, "no results"), or %NULL
 */
const gchar *
lattice_media_picker_get_group_status(
	LatticeMediaPicker *self,
	const gchar        *group
){
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), NULL);
	g = find_group(self, group);
	return g != NULL ? g->status : NULL;
}

/**
 * lattice_media_picker_get_group_has_more:
 * @self: a #LatticeMediaPicker
 * @group: a group
 *
 * Returns: whether lattice_media_picker_load_more() can ask for more
 */
gboolean
lattice_media_picker_get_group_has_more(
	LatticeMediaPicker *self,
	const gchar        *group
){
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), FALSE);
	g = find_group(self, group);
	return g != NULL && !g->loading && g->next != NULL && !self->closed &&
	       self->count < LATTICE_MEDIA_PICKER_MAX_ITEMS;
}

/**
 * lattice_media_picker_get_closed:
 * @self: a #LatticeMediaPicker
 *
 * Returns: whether it is closed
 */
gboolean
lattice_media_picker_get_closed(
	LatticeMediaPicker *self
){
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), TRUE);
	return self->closed;
}

/**
 * lattice_media_picker_close:
 * @self: a #LatticeMediaPicker
 *
 * Closes it: fetches are cancelled, nothing more is added, and
 * #LatticeMediaPicker::closed is emitted (once).
 */
void
lattice_media_picker_close(
	LatticeMediaPicker *self
){
	g_return_if_fail(LATTICE_IS_MEDIA_PICKER(self));
	if (self->closed)
		return;
	self->closed = TRUE;
	g_cancellable_cancel(self->cancellable);
	g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
}

/**
 * lattice_media_picker_load_more:
 * @self: a #LatticeMediaPicker
 * @group: a group whose lattice_media_picker_get_group_has_more() is %TRUE
 * @error: return location for a #GError
 *
 * Asks the plugin for @group's next page (its `media_more` hook, from
 * the main loop, never inside another plugin call).  The group is
 * loading until the plugin says it is done.
 *
 * Returns: %TRUE when asked; %LATTICE_ERROR_INVALID for a group with no
 *   more, %LATTICE_ERROR_NOT_FOUND when the plugin is gone
 */
gboolean
lattice_media_picker_load_more(
	LatticeMediaPicker  *self,
	const gchar         *group,
	GError             **error
){
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autofree gchar *token = NULL;
	Group *g;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), FALSE);
	g = find_group(self, group);
	if (g == NULL || !lattice_media_picker_get_group_has_more(self, group))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "there is no more in this group");
		return FALSE;
	}
	manager = g_weak_ref_get(&self->manager);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the plugin is gone");
		return FALSE;
	}
	token = g_steal_pointer(&g->next);
	g->loading = TRUE;
	g_signal_emit(self, signals[SIGNAL_GROUP_CHANGED], 0, g->name);
	lattice_plugin_manager_picker_more_internal(manager, self, g->name, token);
	return TRUE;
}

/**
 * lattice_media_picker_act:
 * @self: a #LatticeMediaPicker
 * @item: one of its cards
 * @action: which of lattice_media_picker_item_get_actions()
 * @error: return location for a #GError
 *
 * Tells the plugin that the user picked @action on @item (its `choice`
 * hook, from the main loop, never inside another plugin call).  The card
 * is busy until the plugin says how it went; the picker stays open.
 * Nothing is sent to the room.
 *
 * Returns: %TRUE when the plugin is told; %LATTICE_ERROR_INVALID for a
 *   picture, an action the card does not have or a busy card,
 *   %LATTICE_ERROR_NOT_FOUND when the picker or the plugin is gone
 *
 * Since: 0.76.0
 */
gboolean
lattice_media_picker_act(
	LatticeMediaPicker      *self,
	LatticeMediaPickerItem  *item,
	guint                    action,
	GError                 **error
){
	g_autoptr(LatticePluginManager) manager = NULL;

	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(item), FALSE);
	if (self->closed)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the picker is closed");
		return FALSE;
	}
	if (!item->card || item->actions == NULL || action >= g_strv_length(item->actions))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this cannot be done with it");
		return FALSE;
	}
	if (item->busy)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "it is being asked for already");
		return FALSE;
	}
	if (self->demo)
	{
		/* the demo's: as if the plugin had answered at once */
		lattice_media_picker_update_card_internal(self, item->token, "Requested", NULL);
		return TRUE;
	}
	manager = g_weak_ref_get(&self->manager);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the plugin is gone");
		return FALSE;
	}
	item->busy = TRUE;
	lattice_plugin_manager_picker_act_internal(manager, self, item->group, item->token, item->actions[action]);
	g_signal_emit(item, item_signals[ITEM_SIGNAL_CHANGED], 0);
	g_signal_emit(self, signals[SIGNAL_GROUP_CHANGED], 0, item->group);
	return TRUE;
}

/* ── checks on the bytes ─────────────────────────────────────────────── */

/*
 * lattice_media_picker_check_image_internal:
 *
 * The bytes must be an image lattice draws (PNG, JPEG, GIF, WebP by their
 * magic bytes) whose header gives a size lattice_media_probe_image()
 * accepts, at most PICK_MAX_SIDE a side and LATTICE_MEDIA_MAX_DECODE_PIXELS
 * in all.  @mimetype (optional) gets the sniffed type.
 */
gboolean
lattice_media_picker_check_image_internal(
	GBytes  *bytes,
	gchar  **mimetype,
	GError **error
){
	g_autofree gchar *type = NULL;
	guint w = 0;
	guint h = 0;

	if (bytes == NULL || g_bytes_get_size(bytes) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the picture is empty");
		return FALSE;
	}
	type = lattice_media_sniff_mimetype(bytes, NULL);
	if (type == NULL || (strcmp(type, "image/png") != 0 && strcmp(type, "image/jpeg") != 0 &&
	                     strcmp(type, "image/gif") != 0 && strcmp(type, "image/webp") != 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a picture lattice shows");
		return FALSE;
	}
	/* a picker's picture is small: at most 4096 a side and the decode budget */
	if (!lattice_media_probe_image(bytes, NULL, &w, &h, NULL) || w == 0 || h == 0 || w > PICK_MAX_SIDE ||
	    h > PICK_MAX_SIDE || (gint64)w * (gint64)h > LATTICE_MEDIA_MAX_DECODE_PIXELS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the picture could not be read");
		return FALSE;
	}
	if (mimetype != NULL)
		*mimetype = g_steal_pointer(&type);
	return TRUE;
}

/*
 * lattice_media_picker_filename_internal:
 *
 * A file name lattice chooses for a picture: its title in lower case,
 * letters and digits kept, everything else a dash (runs of them one, none
 * at either end), at most 48 characters, "picture" when nothing is left,
 * and the extension of the sniffed @mimetype.
 */
gchar *
lattice_media_picker_filename_internal(
	const gchar *title,
	const gchar *mimetype
){
	GString *out;
	const gchar *ext;
	const gchar *p;

	out = g_string_new(NULL);
	for (p = title; p != NULL && *p != '\0' && out->len < 48; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (out->len > 0 && out->str[out->len - 1] != '-')
			g_string_append_c(out, '-');
	}
	while (out->len > 0 && out->str[out->len - 1] == '-')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0)
		g_string_append(out, "picture");
	ext = g_strcmp0(mimetype, "image/png") == 0 ? ".png" : g_strcmp0(mimetype, "image/jpeg") == 0 ? ".jpg"
	      : g_strcmp0(mimetype, "image/webp") == 0 ? ".webp" : ".gif";
	g_string_append(out, ext);
	return g_string_free(out, FALSE);
}

/* ── fetching ────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeMediaPickerItem *item;   /* ref */
	gboolean                pick;   /* choose: send it after */
	gchar                  *mimetype;
} FetchJob;

static void
fetch_job_free(
	gpointer data
){
	FetchJob *job = data;

	g_object_unref(job->item);
	g_free(job->mimetype);
	g_free(job);
}

static void on_fetched(GObject *source, GAsyncResult *result, gpointer user_data);

/* the demo's "fetch": a generated GIF, from an idle (never in the call) */
static gboolean
demo_fetch(
	gpointer user_data
){
	GTask *task = user_data;
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) bytes = lattice_demo_gif_internal(job->item->seed);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *type = NULL;

	if (g_task_return_error_if_cancelled(task))
	{
		g_object_unref(task);
		return G_SOURCE_REMOVE;
	}
	if (!lattice_media_picker_check_image_internal(bytes, &type, &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
	{
		job->mimetype = g_steal_pointer(&type);
		g_task_return_pointer(task, g_bytes_ref(bytes), (GDestroyNotify)g_bytes_unref);
	}
	g_object_unref(task);
	return G_SOURCE_REMOVE;
}

/* Starts @task's fetch: the preview, or (job->pick) the picture itself. */
static void
fetch_start(
	LatticeMediaPicker *self,
	GTask              *task
){
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(LatticePluginManager) manager = NULL;
	const gchar *url;

	if (self->demo)
	{
		g_idle_add(demo_fetch, g_object_ref(task));
		return;
	}
	manager = g_weak_ref_get(&self->manager);
	if (manager == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "the plugin is gone");
		return;
	}
	url = job->pick ? job->item->url : job->item->preview_url;
	lattice_plugin_manager_fetch_media_async_internal(manager, self->plugin_id, url,
	                                                  job->pick ? LATTICE_MEDIA_PICKER_MAX_PICK_BYTES
	                                                            : LATTICE_MEDIA_PICKER_MAX_PREVIEW_BYTES,
	                                                  g_task_get_cancellable(task), on_fetched, g_object_ref(task));
}

/* the bytes are in: checked before anyone decodes or sends them */
static void
on_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *type = NULL;

	bytes = lattice_plugin_manager_fetch_media_finish_internal(LATTICE_PLUGIN_MANAGER(source), result, &error);
	if (bytes == NULL || !lattice_media_picker_check_image_internal(bytes, &type, &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else
	{
		job->mimetype = g_steal_pointer(&type);
		g_task_return_pointer(task, g_steal_pointer(&bytes), (GDestroyNotify)g_bytes_unref);
	}
	g_object_unref(task);
}

/* a cancellable that also stops when the picker closes */
static GCancellable *
joined_cancellable(
	LatticeMediaPicker *self,
	GCancellable       *caller
){
	GCancellable *joined = g_cancellable_new();

	if (caller != NULL)
		g_signal_connect_object(caller, "cancelled", G_CALLBACK(g_cancellable_cancel), joined, G_CONNECT_SWAPPED);
	g_signal_connect_object(self->cancellable, "cancelled", G_CALLBACK(g_cancellable_cancel), joined,
	                        G_CONNECT_SWAPPED);
	if ((caller != NULL && g_cancellable_is_cancelled(caller)) || g_cancellable_is_cancelled(self->cancellable))
		g_cancellable_cancel(joined);
	return joined;
}

/**
 * lattice_media_picker_load_preview_async:
 * @self: a #LatticeMediaPicker
 * @item: one of its pictures
 * @cancellable: (nullable): a #GCancellable (closing the picker cancels too)
 * @callback: (scope async): called with the bytes
 * @user_data: data for @callback
 *
 * Fetches @item's preview from the plugin's approved sites (matrix.proxy,
 * no redirects, at most %LATTICE_MEDIA_PICKER_MAX_PREVIEW_BYTES) and
 * checks it is an image lattice draws.  The frontend decodes it
 * (lattice_media_decode_animation_async() or
 * lattice_media_decode_image_async()) or, the web page, serves it.
 */
void
lattice_media_picker_load_preview_async(
	LatticeMediaPicker     *self,
	LatticeMediaPickerItem *item,
	GCancellable           *cancellable,
	GAsyncReadyCallback     callback,
	gpointer                user_data
){
	g_autoptr(GCancellable) joined = NULL;
	g_autoptr(GTask) task = NULL;
	FetchJob *job;

	g_return_if_fail(LATTICE_IS_MEDIA_PICKER(self));
	g_return_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(item));
	joined = joined_cancellable(self, cancellable);
	task = g_task_new(self, joined, callback, user_data);
	g_task_set_source_tag(task, lattice_media_picker_load_preview_async);
	job = g_new0(FetchJob, 1);
	job->item = g_object_ref(item);
	g_task_set_task_data(task, job, fetch_job_free);
	if (self->closed)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "the picker is closed");
		return;
	}
	if (!lattice_media_picker_item_get_has_preview(item))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "it has no picture");
		return;
	}
	fetch_start(self, task);
}

/**
 * lattice_media_picker_load_preview_finish:
 * @self: a #LatticeMediaPicker
 * @result: the #GAsyncResult
 * @mimetype: (out) (optional) (transfer full): the sniffed type
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the preview's bytes, or %NULL with @error set
 */
GBytes *
lattice_media_picker_load_preview_finish(
	LatticeMediaPicker  *self,
	GAsyncResult        *result,
	gchar              **mimetype,
	GError             **error
){
	GBytes *bytes;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	bytes = g_task_propagate_pointer(G_TASK(result), error);
	if (bytes != NULL && mimetype != NULL)
		*mimetype = g_strdup(((FetchJob *)g_task_get_task_data(G_TASK(result)))->mimetype);
	return bytes;
}

/* the picture is in and checked: the app sends it, then the picker closes */
static void
on_pick_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	LatticeMediaPicker *self = LATTICE_MEDIA_PICKER(source);
	FetchJob *job = g_task_get_task_data(task);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *filename = NULL;

	bytes = g_task_propagate_pointer(G_TASK(result), &error);
	if (bytes == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	if (self->send == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "nothing can send from this picker");
		g_object_unref(task);
		return;
	}
	filename = lattice_media_picker_filename_internal(job->item->title, job->mimetype);
	self->send(self->send_data, self, bytes, filename, task);
	g_object_unref(task);
}

/* the outer task: the app's answer closes the picker on success */
static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *outer = user_data;
	LatticeMediaPicker *self = LATTICE_MEDIA_PICKER(source);
	g_autoptr(GError) error = NULL;

	if (!g_task_propagate_boolean(G_TASK(result), &error))
		g_task_return_error(outer, g_steal_pointer(&error));
	else
	{
		/* the answer first: closing cancels the picker's cancellable,
		 * which a GTask would otherwise report instead */
		g_task_set_check_cancellable(outer, FALSE);
		g_task_return_boolean(outer, TRUE);
		lattice_media_picker_close(self);
	}
	g_object_unref(outer);
}

/**
 * lattice_media_picker_choose_async:
 * @self: a #LatticeMediaPicker
 * @item: one of its pictures
 * @cancellable: (nullable): a #GCancellable (closing the picker cancels too)
 * @callback: (scope async): called once it is queued to send (or refused)
 * @user_data: data for @callback
 *
 * Sends @item to the picker's room as the user: the picture is fetched
 * from the plugin's approved sites (at most
 * %LATTICE_MEDIA_PICKER_MAX_PICK_BYTES), checked to be an image, written
 * to a private file under a name lattice chooses, and handed to the
 * room's chat controller as an attachment (so `m.upload.size` and the
 * rest of an upload's rules apply).  On success the picker closes.
 */
void
lattice_media_picker_choose_async(
	LatticeMediaPicker     *self,
	LatticeMediaPickerItem *item,
	GCancellable           *cancellable,
	GAsyncReadyCallback     callback,
	gpointer                user_data
){
	g_autoptr(GCancellable) joined = NULL;
	GTask *outer;
	GTask *fetch;
	GTask *send;
	FetchJob *job;

	g_return_if_fail(LATTICE_IS_MEDIA_PICKER(self));
	g_return_if_fail(LATTICE_IS_MEDIA_PICKER_ITEM(item));
	joined = joined_cancellable(self, cancellable);
	outer = g_task_new(self, joined, callback, user_data);
	g_task_set_source_tag(outer, lattice_media_picker_choose_async);
	if (self->closed)
	{
		g_task_return_new_error(outer, G_IO_ERROR, G_IO_ERROR_CANCELLED, "the picker is closed");
		g_object_unref(outer);
		return;
	}
	if (item->card)
	{
		g_task_return_new_error(outer, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this is not a picture to send");
		g_object_unref(outer);
		return;
	}

	/* the sender completes `send`; `send` completes `outer` (on_sent) */
	send = g_task_new(self, joined, on_sent, outer);
	job = g_new0(FetchJob, 1);
	job->item = g_object_ref(item);
	job->pick = TRUE;
	g_task_set_task_data(send, job, fetch_job_free);

	/* the fetch shares the job (its mimetype is the sender's to read) */
	fetch = g_task_new(self, joined, on_pick_fetched, send);
	g_task_set_task_data(fetch, g_task_get_task_data(send), NULL);
	fetch_start(self, fetch);
	g_object_unref(fetch);
}

/**
 * lattice_media_picker_choose_finish:
 * @self: a #LatticeMediaPicker
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the picture is on its way (a local echo shows in
 *   the room); else %FALSE with @error set (%LATTICE_ERROR_TOO_LARGE,
 *   %LATTICE_ERROR_INVALID for bytes that are not a picture,
 *   %LATTICE_ERROR_DENIED, %G_IO_ERROR_CANCELLED, ...)
 */
gboolean
lattice_media_picker_choose_finish(
	LatticeMediaPicker  *self,
	GAsyncResult        *result,
	GError             **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── the demo ────────────────────────────────────────────────────────── */

/**
 * lattice_media_picker_new_demo:
 *
 * A picker with generated GIFs in two groups and no network, as the demo
 * and the screenshots show it.  It sends nothing until an app adopts it
 * (lattice_app_open_demo_media_picker()).
 *
 * Returns: (transfer full): the picker
 */
LatticeMediaPicker *
lattice_media_picker_new_demo(void)
{
	return lattice_media_picker_new_demo_internal(LATTICE_DEMO_ROOM_ID);
}

/* the demo picker, its pictures sent to @room_id */
LatticeMediaPicker *
lattice_media_picker_new_demo_internal(
	const gchar *room_id
){
	static const gchar *const titles[] = {
		"Lattice drift", "Teal diamonds", "Dusk weave", "Night grid", "Slow tide", "Glass tiles",
		"Little waves", "Paper lanterns", "Moss and rain", "Kite season",
	};
	LatticeMediaPicker *self;
	guint i;

	self = lattice_media_picker_new_internal(NULL, "pick-demo", "demo", room_id, "GIFs: lattice");
	self->demo = TRUE;
	for (i = 0; i < G_N_ELEMENTS(titles); i++)
		(void)lattice_media_picker_add_internal(self, i < 7 ? "GifSnap" : "GifJif", titles[i], "demo:preview",
		                                        "demo:picture", 240, 150, NULL);
	(void)lattice_media_picker_done_internal(self, "GifSnap", NULL, NULL, NULL);
	(void)lattice_media_picker_done_internal(self, "GifJif", NULL, NULL, NULL);
	return self;
}

/* the demo's cards: invented films and shows, generated pictures; an
 * action is "done" at once and goes nowhere */
LatticeMediaPicker *
lattice_media_picker_new_demo_cards_internal(
	const gchar *room_id
){
	static const struct
	{
		const gchar *group;
		const gchar *title;
		const gchar *note;
		const gchar *detail;
	} cards[] = {
		{ "Movies", "The Lattice", "2024", "A cartographer finds a door in a map that nobody drew." },
		{ "Movies", "Paper Lanterns", "2021 \xc2\xb7 Available", "One evening, one river, and everybody who ever left." },
		{ "Movies", "Night Grid", "2019", "The power fails in a city that has forgotten the dark." },
		{ "Movies", "A Long Title About a Very Small Lighthouse", "1987 \xc2\xb7 Requested", "" },
		{ "Shows", "Moss and Rain", "2022", "Two gardeners, one wall, eleven episodes." },
		{ "Shows", "Kite Season", "2020 \xc2\xb7 Partly available", "A village that only flies kites." },
	};
	static const gchar *const movie[] = { "Request", NULL };
	static const gchar *const show[] = { "All seasons", "First season", "Latest season", NULL };
	LatticeMediaPicker *self;
	guint i;

	self = lattice_media_picker_new_internal(NULL, "pick-cards", "demo", room_id, "Jellyseerr: lattice");
	self->demo = TRUE;
	for (i = 0; i < G_N_ELEMENTS(cards); i++)
	{
		g_autofree gchar *token = g_strdup_printf("demo:%u", i);
		gboolean open = i != 1 && i != 3;

		(void)lattice_media_picker_add_card_internal(self, cards[i].group, token, cards[i].title, cards[i].note,
		                                             cards[i].detail, "demo:preview",
		                                             !open ? NULL : i < 4 ? movie : show, NULL);
	}
	(void)lattice_media_picker_done_internal(self, "Movies", NULL, NULL, NULL);
	(void)lattice_media_picker_done_internal(self, "Shows", NULL, NULL, NULL);
	return self;
}
