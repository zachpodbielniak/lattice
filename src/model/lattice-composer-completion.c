/* lattice-composer-completion.c - completion in the message composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Both frontends complete the same four things the same way: given the
 * composer text and the cursor (in characters, as GtkTextIter counts
 * them), find the trigger the cursor is in, list candidates, and say
 * what the text and cursor become when one is chosen.
 *
 *   /command   only as the first word of the message
 *   @user      from the room's member list; after /invite and /dm, from
 *              the people the user knows (lattice_app_get_people())
 *   #room      from the room list (rooms with an alias)
 *   :emoji     after LATTICE_COMPLETION_EMOJI_MIN characters
 *
 * A trigger counts only at the start of a word (after whitespace, the
 * start of the text, or an opening bracket or quote), so "a@b", "12:30"
 * and "http://x" never open a popup.
 */

#include "lattice.h"
#include "model/lattice-people-private.h"

#include <string.h>

/* ── LatticeCompletionKind ───────────────────────────────────────────── */

static const GEnumValue kind_values[] = {
	{ LATTICE_COMPLETION_KIND_NONE, "LATTICE_COMPLETION_KIND_NONE", "none" },
	{ LATTICE_COMPLETION_KIND_COMMAND, "LATTICE_COMPLETION_KIND_COMMAND", "command" },
	{ LATTICE_COMPLETION_KIND_MENTION, "LATTICE_COMPLETION_KIND_MENTION", "mention" },
	{ LATTICE_COMPLETION_KIND_EMOJI, "LATTICE_COMPLETION_KIND_EMOJI", "emoji" },
	{ LATTICE_COMPLETION_KIND_ROOM, "LATTICE_COMPLETION_KIND_ROOM", "room" },
	{ LATTICE_COMPLETION_KIND_CUSTOM_EMOJI, "LATTICE_COMPLETION_KIND_CUSTOM_EMOJI", "custom-emoji" },
	{ 0, NULL, NULL }
};

/**
 * lattice_completion_kind_get_type:
 *
 * Returns: the #GType of #LatticeCompletionKind
 */
GType
lattice_completion_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCompletionKind"),
		                                              kind_values));
	return (GType)id;
}

/* ── LatticeCompletionItem ───────────────────────────────────────────── */

/**
 * LatticeCompletionItem:
 *
 * One candidate: what to show (@label, @detail) and what replaces the
 * trigger when it is chosen (@replacement).
 */
struct _LatticeCompletionItem
{
	GObject                parent_instance;

	LatticeCompletionKind  kind;
	gchar                 *label;
	gchar                 *detail;
	gchar                 *replacement;
	gchar                 *image;  /* a custom emoji's mxc:// image, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeCompletionItem, lattice_completion_item, G_TYPE_OBJECT)

enum
{
	I_PROP_0,
	I_PROP_KIND,
	I_PROP_LABEL,
	I_PROP_DETAIL,
	I_PROP_REPLACEMENT,
	I_N_PROPS
};

static GParamSpec *i_props[I_N_PROPS];

static void
lattice_completion_item_finalize(
	GObject *object
){
	LatticeCompletionItem *self;

	self = LATTICE_COMPLETION_ITEM(object);
	g_free(self->label);
	g_free(self->detail);
	g_free(self->replacement);
	g_free(self->image);
	G_OBJECT_CLASS(lattice_completion_item_parent_class)->finalize(object);
}

static void
lattice_completion_item_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeCompletionItem *self;

	self = LATTICE_COMPLETION_ITEM(object);
	switch (prop_id)
	{
	case I_PROP_KIND:
		g_value_set_enum(value, self->kind);
		break;
	case I_PROP_LABEL:
		g_value_set_string(value, self->label);
		break;
	case I_PROP_DETAIL:
		g_value_set_string(value, self->detail);
		break;
	case I_PROP_REPLACEMENT:
		g_value_set_string(value, self->replacement);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_completion_item_class_init(
	LatticeCompletionItemClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_completion_item_finalize;
	object_class->get_property = lattice_completion_item_get_property;

	/**
	 * LatticeCompletionItem:kind:
	 *
	 * What kind of trigger the candidate completes.
	 */
	i_props[I_PROP_KIND] = g_param_spec_enum("kind", NULL, NULL, LATTICE_TYPE_COMPLETION_KIND,
	                                         LATTICE_COMPLETION_KIND_NONE,
	                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeCompletionItem:label:
	 *
	 * What the popup shows first (a name, a glyph, a command); plain text.
	 */
	i_props[I_PROP_LABEL] = g_param_spec_string("label", NULL, NULL, NULL,
	                                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeCompletionItem:detail:
	 *
	 * Secondary text (a user id, an emoji's name, a description).
	 */
	i_props[I_PROP_DETAIL] = g_param_spec_string("detail", NULL, NULL, NULL,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeCompletionItem:replacement:
	 *
	 * The text that replaces the trigger and query.
	 */
	i_props[I_PROP_REPLACEMENT] = g_param_spec_string("replacement", NULL, NULL, NULL,
	                                                  G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, I_N_PROPS, i_props);
}

static void
lattice_completion_item_init(
	LatticeCompletionItem *self
){
}

/**
 * lattice_completion_item_new:
 * @kind: what it completes
 * @label: what the popup shows
 * @detail: (nullable): secondary text
 * @replacement: the text inserted
 *
 * Returns: (transfer full): a new candidate
 */
LatticeCompletionItem *
lattice_completion_item_new(
	LatticeCompletionKind  kind,
	const gchar           *label,
	const gchar           *detail,
	const gchar           *replacement
){
	LatticeCompletionItem *self;

	self = g_object_new(LATTICE_TYPE_COMPLETION_ITEM, NULL);
	self->kind = kind;
	self->label = g_strdup(label);
	self->detail = g_strdup(detail);
	self->replacement = g_strdup(replacement);
	return self;
}

/**
 * lattice_completion_item_get_kind:
 * @self: a #LatticeCompletionItem
 *
 * Returns: what it completes
 */
LatticeCompletionKind
lattice_completion_item_get_kind(
	LatticeCompletionItem *self
){
	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(self), LATTICE_COMPLETION_KIND_NONE);
	return self->kind;
}

/**
 * lattice_completion_item_get_label:
 * @self: a #LatticeCompletionItem
 *
 * Returns: (transfer none): the label
 */
const gchar *
lattice_completion_item_get_label(
	LatticeCompletionItem *self
){
	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(self), NULL);
	return self->label;
}

/**
 * lattice_completion_item_get_detail:
 * @self: a #LatticeCompletionItem
 *
 * Returns: (transfer none) (nullable): the secondary text
 */
const gchar *
lattice_completion_item_get_detail(
	LatticeCompletionItem *self
){
	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(self), NULL);
	return self->detail;
}

/**
 * lattice_completion_item_get_replacement:
 * @self: a #LatticeCompletionItem
 *
 * Returns: (transfer none): the text inserted
 */
const gchar *
lattice_completion_item_get_replacement(
	LatticeCompletionItem *self
){
	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(self), NULL);
	return self->replacement;
}

/* ── LatticeComposerCompletion ───────────────────────────────────────── */

/**
 * LatticeComposerCompletion:
 *
 * The composer's completion providers: commands, the room's members, the
 * room list and the emoji table.
 */
struct _LatticeComposerCompletion
{
	GObject     parent_instance;

	GStrv       commands;
	GStrv       descriptions;
	GListModel *members;
	GListModel *people;        /* LatticeMember, for /invite and /dm, or NULL */
	GListModel *rooms;
	gboolean    emoji_enabled;
	GListModel *custom_emoji;  /* LatticeStickerPack, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeComposerCompletion, lattice_composer_completion, G_TYPE_OBJECT)

/* The built-in slash commands, in the order they are offered. */
static const gchar * const default_commands[] = {
	"me", "shrug", "tableflip", "unflip", "lenny", "plain", "spoiler", "join", "leave",
	"invite", "kick", "ban", "unban", "topic", "roomname", "nick", "myroomnick", "msg",
	"ignore", "unignore", NULL
};

static const gchar * const default_descriptions[] = {
	"Send an action (emote)", "Prepend \xc2\xaf\\_(\xe3\x83\x84)_/\xc2\xaf", "Prepend (\xe2\x95\xaf\xc2\xb0\xe2\x96\xa1\xc2\xb0)\xe2\x95\xaf\xef\xb8\xb5 \xe2\x94\xbb\xe2\x94\x81\xe2\x94\xbb",
	"Prepend \xe2\x94\xac\xe2\x94\x80\xe2\x94\xac\xe3\x83\x8e( \xc2\xba _ \xc2\xba\xe3\x83\x8e)", "Prepend ( \xcd\xa1\xc2\xb0 \xcd\x9c\xca\x96 \xcd\xa1\xc2\xb0)",
	"Send without formatting", "Send as a spoiler", "Join a room", "Leave this room",
	"Invite a user", "Remove a user", "Ban a user", "Unban a user", "Set the topic",
	"Set the room name", "Set your display name", "Set your name in this room",
	"Message a user directly", "Ignore a user", "Stop ignoring a user", NULL
};

static void
lattice_composer_completion_dispose(
	GObject *object
){
	LatticeComposerCompletion *self;

	self = LATTICE_COMPOSER_COMPLETION(object);
	g_clear_object(&self->members);
	g_clear_object(&self->people);
	g_clear_object(&self->rooms);
	g_clear_object(&self->custom_emoji);
	G_OBJECT_CLASS(lattice_composer_completion_parent_class)->dispose(object);
}

static void
lattice_composer_completion_finalize(
	GObject *object
){
	LatticeComposerCompletion *self;

	self = LATTICE_COMPOSER_COMPLETION(object);
	g_strfreev(self->commands);
	g_strfreev(self->descriptions);
	G_OBJECT_CLASS(lattice_composer_completion_parent_class)->finalize(object);
}

static void
lattice_composer_completion_class_init(
	LatticeComposerCompletionClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_composer_completion_dispose;
	object_class->finalize = lattice_composer_completion_finalize;
}

static void
lattice_composer_completion_init(
	LatticeComposerCompletion *self
){
	self->commands = g_strdupv((gchar **)default_commands);
	self->descriptions = g_strdupv((gchar **)default_descriptions);
	self->emoji_enabled = TRUE;
}

/* ── detection and insertion (pure) ──────────────────────────────────── */

static gboolean
is_shortcode_char(
	gunichar c
){
	return (c < 128 && g_ascii_isalnum((gchar)c)) || c == '_' || c == '+' || c == '-';
}

/*
 * locate:
 *
 * The trigger around @cursor: its kind, a pointer to the trigger
 * character, and the query between it and the cursor.
 */
static LatticeCompletionKind
locate(
	const gchar  *text,
	gint          cursor,
	const gchar **trigger,
	const gchar **cursor_ptr
){
	const gchar *cur;
	const gchar *p;
	const gchar *q;
	glong n;

	if (text == NULL || !g_utf8_validate(text, -1, NULL))
		return LATTICE_COMPLETION_KIND_NONE;
	n = g_utf8_strlen(text, -1);
	if (cursor < 0 || cursor > n)
		cursor = (gint)n;
	cur = g_utf8_offset_to_pointer(text, cursor);

	/* back over the word the cursor is in */
	p = cur;
	while (p > text)
	{
		const gchar *prev;

		prev = g_utf8_prev_char(p);
		if (g_unichar_isspace(g_utf8_get_char(prev)))
			break;
		p = prev;
	}
	if (p == cur)
		return LATTICE_COMPLETION_KIND_NONE;
	/* one opening bracket or quote may precede the trigger */
	if ((*p == '(' || *p == '[' || *p == '{' || *p == '"' || *p == '\'') && p + 1 < cur)
		p++;

	*trigger = p;
	*cursor_ptr = cur;
	q = p + 1;
	switch (*p)
	{
	case '/':
		if (p != text || memchr(q, '/', cur - q) != NULL)
			return LATTICE_COMPLETION_KIND_NONE;
		return LATTICE_COMPLETION_KIND_COMMAND;
	case '@':
		if (memchr(q, '@', cur - q) != NULL)
			return LATTICE_COMPLETION_KIND_NONE;
		return LATTICE_COMPLETION_KIND_MENTION;
	case '#':
		if (memchr(q, '#', cur - q) != NULL)
			return LATTICE_COMPLETION_KIND_NONE;
		return LATTICE_COMPLETION_KIND_ROOM;
	case ':':
	{
		const gchar *s;
		glong chars;

		chars = 0;
		for (s = q; s < cur; s = g_utf8_next_char(s))
		{
			if (!is_shortcode_char(g_utf8_get_char(s)))
				return LATTICE_COMPLETION_KIND_NONE;
			chars++;
		}
		if (chars < LATTICE_COMPLETION_EMOJI_MIN)
			return LATTICE_COMPLETION_KIND_NONE;
		return LATTICE_COMPLETION_KIND_EMOJI;
	}
	default:
		return LATTICE_COMPLETION_KIND_NONE;
	}
}

/**
 * lattice_composer_completion_detect:
 * @text: the composer text
 * @cursor: the cursor, in characters; -1 for the end
 * @start: (out) (optional): where the trigger character is, in characters
 * @query: (out) (optional) (transfer full) (nullable): the text between
 *   the trigger and the cursor
 *
 * Finds the completion trigger the cursor is in.
 *
 * Returns: the trigger kind, %LATTICE_COMPLETION_KIND_NONE if none
 */
LatticeCompletionKind
lattice_composer_completion_detect(
	const gchar  *text,
	gint          cursor,
	gint         *start,
	gchar       **query
){
	LatticeCompletionKind kind;
	const gchar *trigger;
	const gchar *cur;

	if (start != NULL)
		*start = -1;
	if (query != NULL)
		*query = NULL;
	trigger = NULL;
	cur = NULL;
	kind = locate(text, cursor, &trigger, &cur);
	if (kind == LATTICE_COMPLETION_KIND_NONE)
		return kind;
	if (start != NULL)
		*start = (gint)g_utf8_pointer_to_offset(text, trigger);
	if (query != NULL)
		*query = g_strndup(trigger + 1, cur - (trigger + 1));
	return kind;
}

/**
 * lattice_composer_completion_apply:
 * @text: the composer text
 * @cursor: the cursor, in characters; -1 for the end
 * @item: the chosen candidate
 * @new_cursor: (out) (optional): the cursor afterwards, in characters
 *
 * Replaces the trigger and query with the candidate's replacement and a
 * space (unless a space already follows), leaving the cursor after it.
 * Text after the cursor is kept.
 *
 * Returns: (transfer full): the new text (a copy of @text when there is no
 *   trigger at @cursor)
 */
gchar *
lattice_composer_completion_apply(
	const gchar           *text,
	gint                   cursor,
	LatticeCompletionItem *item,
	gint                  *new_cursor
){
	LatticeCompletionKind kind;
	const gchar *trigger;
	const gchar *cur;
	GString *out;
	gboolean space_follows;
	glong start_chars;

	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(item), g_strdup(text));
	trigger = NULL;
	cur = NULL;
	kind = locate(text, cursor, &trigger, &cur);
	if (kind == LATTICE_COMPLETION_KIND_NONE)
	{
		if (new_cursor != NULL)
			*new_cursor = cursor;
		return g_strdup((text != NULL) ? text : "");
	}
	start_chars = g_utf8_pointer_to_offset(text, trigger);
	space_follows = (*cur == ' ');
	out = g_string_new(NULL);
	g_string_append_len(out, text, trigger - text);
	g_string_append(out, item->replacement);
	if (!space_follows)
		g_string_append_c(out, ' ');
	g_string_append(out, cur);
	if (new_cursor != NULL)
		*new_cursor = (gint)(start_chars + g_utf8_strlen(item->replacement, -1) + 1);
	return g_string_free(out, FALSE);
}

/* ── providers ───────────────────────────────────────────────────────── */

/**
 * lattice_composer_completion_new:
 *
 * Returns: (transfer full): a completer with the built-in commands and
 *   emoji enabled
 */
LatticeComposerCompletion *
lattice_composer_completion_new(void)
{
	return g_object_new(LATTICE_TYPE_COMPOSER_COMPLETION, NULL);
}

/**
 * lattice_composer_completion_set_commands:
 * @self: a #LatticeComposerCompletion
 * @names: (array zero-terminated=1) (nullable): command names without
 *   '/'; %NULL restores the built-in list
 * @descriptions: (array zero-terminated=1) (nullable): one description per
 *   name
 *
 * Replaces the command list (plugins add commands this way).
 */
void
lattice_composer_completion_set_commands(
	LatticeComposerCompletion *self,
	const gchar * const       *names,
	const gchar * const       *descriptions
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	g_strfreev(self->commands);
	g_strfreev(self->descriptions);
	if (names == NULL)
	{
		self->commands = g_strdupv((gchar **)default_commands);
		self->descriptions = g_strdupv((gchar **)default_descriptions);
		return;
	}
	self->commands = g_strdupv((gchar **)names);
	self->descriptions = (descriptions != NULL) ? g_strdupv((gchar **)descriptions) : g_new0(gchar *, 1);
}

/**
 * lattice_composer_completion_set_members:
 * @self: a #LatticeComposerCompletion
 * @members: (nullable): a #GListModel of objects with string properties
 *   `user-id` and `display-name`
 *
 * Sets the member list @-mentions complete from.
 */
void
lattice_composer_completion_set_members(
	LatticeComposerCompletion *self,
	GListModel                *members
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	g_set_object(&self->members, members);
}

/**
 * lattice_composer_completion_set_people:
 * @self: a #LatticeComposerCompletion
 * @people: (nullable): a #GListModel of #LatticeMember
 *   (lattice_app_get_people())
 *
 * Sets whom `/invite @` and `/dm @` complete from: somebody to invite is
 * not in the room yet.
 */
void
lattice_composer_completion_set_people(
	LatticeComposerCompletion *self,
	GListModel                *people
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	g_return_if_fail(people == NULL || G_IS_LIST_MODEL(people));
	g_set_object(&self->people, people);
}

/**
 * lattice_composer_completion_set_rooms:
 * @self: a #LatticeComposerCompletion
 * @rooms: (nullable): a #GListModel of objects with string properties
 *   `room-id`, `name` and `canonical-alias` (a #LatticeRoomListModel)
 *
 * Sets the room list #-references complete from.
 */
void
lattice_composer_completion_set_rooms(
	LatticeComposerCompletion *self,
	GListModel                *rooms
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	g_set_object(&self->rooms, rooms);
}

/**
 * lattice_composer_completion_set_emoji_enabled:
 * @self: a #LatticeComposerCompletion
 * @enabled: whether `:shortcode` completes (`composer.emoji_completion`)
 *
 * Turns emoji completion on or off.
 */
void
lattice_composer_completion_set_emoji_enabled(
	LatticeComposerCompletion *self,
	gboolean                   enabled
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	self->emoji_enabled = enabled;
}

/* A string property, or NULL when the object has no such property. */
static gchar *
get_string_prop(
	GObject     *object,
	const gchar *name
){
	gchar *value;

	if (g_object_class_find_property(G_OBJECT_GET_CLASS(object), name) == NULL)
		return NULL;
	value = NULL;
	g_object_get(object, name, &value, NULL);
	return value;
}

/* a command that matched what was typed fuzzily, and how well */
typedef struct
{
	guint index;
	gint  score;
} CommandMatch;

/* best first; equal scores keep the commands' order */
static gint
compare_command_match(
	gconstpointer a,
	gconstpointer b
){
	const CommandMatch *x = a;
	const CommandMatch *y = b;

	if (x->score != y->score)
		return x->score > y->score ? -1 : 1;
	return x->index < y->index ? -1 : (x->index > y->index ? 1 : 0);
}

static void
add_ranked(
	GPtrArray             *buckets[3],
	gint                   r,
	LatticeCompletionItem *item
){
	if (r < 0 || r > 2)
	{
		g_object_unref(item);
		return;
	}
	g_ptr_array_add(buckets[r], item);
}

/*
 * emoji_candidates:
 *
 * `:query`: the custom emoji of the account's packs first (those with an
 * mxc:// image and emoticon usage, the pack order kept), then the Unicode
 * emoji table, @max_results in all.
 */
static GListModel *
emoji_candidates(
	LatticeComposerCompletion *self,
	const gchar               *query,
	guint                      max_results
){
	g_autoptr(GListModel) custom = NULL;
	g_autoptr(GListModel) unicode = NULL;
	GListStore *store;
	guint n;
	guint i;

	if (self->custom_emoji == NULL)
		return lattice_emoji_search(query, max_results);
	store = g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM);
	custom = lattice_sticker_packs_search(self->custom_emoji, query, LATTICE_STICKER_USAGE_EMOTICON, max_results);
	n = g_list_model_get_n_items(custom);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(custom, i);
		g_autoptr(LatticeCompletionItem) item = NULL;
		g_autofree gchar *code = NULL;
		const gchar *body;

		if (lattice_sticker_get_url(sticker) == NULL)
			continue; /* a local image cannot be sent inline */
		code = g_strconcat(":", lattice_sticker_get_shortcode(sticker), ":", NULL);
		body = lattice_sticker_get_body(sticker);
		item = lattice_completion_item_new(LATTICE_COMPLETION_KIND_CUSTOM_EMOJI, code,
		                                   (body != NULL && *body != '\0') ? body : "Custom emoji", code);
		item->image = g_strdup(lattice_sticker_get_url(sticker));
		g_list_store_append(store, item);
	}
	n = g_list_model_get_n_items(G_LIST_MODEL(store));
	if (n < max_results)
	{
		unicode = lattice_emoji_search(query, max_results - n);
		for (i = 0; i < g_list_model_get_n_items(unicode); i++)
		{
			g_autoptr(GObject) item = g_list_model_get_item(unicode, i);

			g_list_store_append(store, item);
		}
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_composer_completion_set_custom_emoji:
 * @self: a #LatticeComposerCompletion
 * @packs: (nullable): a #GListModel of #LatticeStickerPack (the room's
 *   and the account's emote packs), or %NULL for none
 *
 * Custom emoji offered on `:shortcode` before the Unicode table (kind
 * %LATTICE_COMPLETION_KIND_CUSTOM_EMOJI; the replacement is
 * `:shortcode:`, sent as an inline image by #LatticeChatController).
 */
void
lattice_composer_completion_set_custom_emoji(
	LatticeComposerCompletion *self,
	GListModel                *packs
){
	g_return_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self));
	g_return_if_fail(packs == NULL || G_IS_LIST_MODEL(packs));
	g_set_object(&self->custom_emoji, packs);
}

/**
 * lattice_completion_item_get_image:
 * @self: a #LatticeCompletionItem
 *
 * Returns: (transfer none) (nullable): the `mxc://` image of a custom
 *   emoji candidate, or %NULL
 */
const gchar *
lattice_completion_item_get_image(
	LatticeCompletionItem *self
){
	g_return_val_if_fail(LATTICE_IS_COMPLETION_ITEM(self), NULL);
	return self->image;
}

/**
 * lattice_composer_completion_complete:
 * @self: a #LatticeComposerCompletion
 * @text: the composer text
 * @cursor: the cursor, in characters; -1 for the end
 * @max_results: most candidates to return; 0 for
 *   %LATTICE_COMPLETION_MAX_RESULTS
 *
 * Candidates for the trigger at the cursor, best first: commands by
 * prefix; members whose display name has a word starting with the query,
 * then whose user id does, then any containing it (after `/invite` and
 * `/dm`, the people of lattice_composer_completion_set_people(), without
 * those in the room for `/invite`); rooms by alias and
 * name likewise; emoji by shortcode prefix, then by name.
 *
 * Returns: (transfer full): a #GListModel of #LatticeCompletionItem,
 *   empty when there is no trigger
 */
GListModel *
lattice_composer_completion_complete(
	LatticeComposerCompletion *self,
	const gchar               *text,
	gint                       cursor,
	guint                      max_results
){
	GListStore *store;
	g_autofree gchar *query = NULL;
	g_autofree gchar *folded = NULL;
	LatticeCompletionKind kind;
	GPtrArray *buckets[3];
	guint i;
	guint b;

	g_return_val_if_fail(LATTICE_IS_COMPOSER_COMPLETION(self), NULL);
	store = g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM);
	if (max_results == 0 || max_results > LATTICE_COMPLETION_MAX_RESULTS)
		max_results = LATTICE_COMPLETION_MAX_RESULTS;
	kind = lattice_composer_completion_detect(text, cursor, NULL, &query);
	if (kind == LATTICE_COMPLETION_KIND_NONE)
		return G_LIST_MODEL(store);
	folded = g_utf8_casefold(query, -1);

	if (kind == LATTICE_COMPLETION_KIND_EMOJI)
	{
		g_object_unref(store);
		if (!self->emoji_enabled)
			return G_LIST_MODEL(g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM));
		return emoji_candidates(self, query, max_results);
	}

	for (b = 0; b < 3; b++)
		buckets[b] = g_ptr_array_new_with_free_func(g_object_unref);

	if (kind == LATTICE_COMPLETION_KIND_COMMAND)
	{
		g_autoptr(GArray) fuzzy = g_array_new(FALSE, FALSE, sizeof(CommandMatch));
		guint n_desc = g_strv_length(self->descriptions);

		/* the names that start with what was typed first, in their order;
		 * then the fuzzy ones, best first: /tick finds /venture-tickets */
		for (i = 0; self->commands[i] != NULL; i++)
		{
			const gchar *desc = (i < n_desc) ? self->descriptions[i] : NULL;
			gint score = 0;

			if (g_str_has_prefix(self->commands[i], query))
			{
				g_autofree gchar *rep = g_strconcat("/", self->commands[i], NULL);

				g_ptr_array_add(buckets[0], lattice_completion_item_new(kind, rep, desc, rep));
			}
			else if (*query != '\0' && lattice_fuzzy_match(query, self->commands[i], &score, NULL))
			{
				CommandMatch m = { i, score };

				g_array_append_val(fuzzy, m);
			}
		}
		g_array_sort(fuzzy, compare_command_match);
		for (i = 0; i < fuzzy->len; i++)
		{
			const CommandMatch *m = &g_array_index(fuzzy, CommandMatch, i);
			g_autofree gchar *rep = g_strconcat("/", self->commands[m->index], NULL);

			g_ptr_array_add(buckets[1], lattice_completion_item_new(kind, rep, m->index < n_desc
			                                                                    ? self->descriptions[m->index] : NULL,
			                                                        rep));
		}
	}
	else if (kind == LATTICE_COMPLETION_KIND_MENTION && self->people != NULL &&
	         (g_str_has_prefix(text, "/invite ") || g_str_has_prefix(text, "/dm ")))
	{
		/* "/dm" may be to somebody in this room, "/invite" may not */
		gboolean invite = g_str_has_prefix(text, "/invite ");
		g_autoptr(GListModel) found = lattice_people_match(self->people, query, -1, invite ? self->members : NULL,
		                                                   max_results);

		for (i = 0; i < g_list_model_get_n_items(found); i++)
		{
			g_autoptr(LatticeMember) member = g_list_model_get_item(found, i);
			const gchar *uid = lattice_member_get_user_id(member);
			const gchar *name = lattice_member_get_display_name(member);

			g_ptr_array_add(buckets[0], lattice_completion_item_new(kind, (name != NULL && *name != '\0') ? name : uid,
			                                                        uid, uid));
		}
	}
	else if (kind == LATTICE_COMPLETION_KIND_MENTION && self->members != NULL)
	{
		guint n;

		n = g_list_model_get_n_items(self->members);
		for (i = 0; i < n; i++)
		{
			g_autoptr(GObject) member = g_list_model_get_item(self->members, i);
			g_autofree gchar *uid = NULL;
			g_autofree gchar *name = NULL;

			uid = get_string_prop(member, "user-id");
			if (uid == NULL)
				continue;
			name = get_string_prop(member, "display-name");
			add_ranked(buckets, lattice_people_rank_internal(folded, name, uid),
			           lattice_completion_item_new(kind, (name != NULL && *name != '\0') ? name : uid, uid, uid));
		}
	}
	else if (kind == LATTICE_COMPLETION_KIND_ROOM && self->rooms != NULL)
	{
		guint n;

		n = g_list_model_get_n_items(self->rooms);
		for (i = 0; i < n; i++)
		{
			g_autoptr(GObject) room = g_list_model_get_item(self->rooms, i);
			g_autofree gchar *alias = NULL;
			g_autofree gchar *name = NULL;

			alias = get_string_prop(room, "canonical-alias");
			if (alias == NULL || *alias == '\0')
				continue;
			name = get_string_prop(room, "name");
			add_ranked(buckets, lattice_people_rank_internal(folded, name, alias),
			           lattice_completion_item_new(kind, (name != NULL && *name != '\0') ? name : alias, alias,
			                                       alias));
		}
	}

	for (b = 0; b < 3; b++)
	{
		for (i = 0; i < buckets[b]->len && g_list_model_get_n_items(G_LIST_MODEL(store)) < max_results; i++)
			g_list_store_append(store, buckets[b]->pdata[i]);
		g_ptr_array_unref(buckets[b]);
	}
	return G_LIST_MODEL(store);
}
