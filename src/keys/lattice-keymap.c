/* lattice-keymap.c - key sequences, profiles, which-key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Key sequences as Emacs has them ("C-x C-f", "SPC b b", "M-x"), in
 * profiles (`ui.keymap`), the way gsurf binds them:
 *
 *   - doom (the default): Emacs's chords (C-x, C-c, C-h, M-x) work
 *     everywhere, also while typing; out of the composer (the normal
 *     state) SPC is a leader (SPC b b, SPC f f, ...), and M-SPC is the
 *     same leader while typing (Doom's doom-leader-alt-key);
 *   - emacs: the chords, no leader;
 *   - vim: neither: navigation only.
 *
 * The keymap only knows sequences and command names.  The library's
 * commands (lattice-commands.c) and the frontends' run them; frontends
 * add their own normal-state keys (j, k, g g, ...) with
 * lattice_keymap_bind(), and the user's `keys.bindings` go over
 * everything.
 *
 * A frontend gives each key, by its canonical name (lattice-key.c), to
 * lattice_keymap_feed() with whether the user is typing.  A key that
 * starts or continues a sequence is the keymap's (PENDING): the frontend
 * shows the keys so far and lattice_keymap_get_continuations() (the
 * which-key list).  A completed sequence gives its command (COMMAND).  A
 * key that continues nothing ends the sequence (UNDEFINED, "C-x C-z is
 * undefined"); C-g cancels it (QUIT).  Any other key is the frontend's
 * (PASS).  There is no timeout, as in Emacs.
 *
 * While typing, a key without Ctrl, Alt or Super never starts a
 * sequence: it is text.
 */

#include "lattice.h"

#include <string.h>

struct _LatticeKeyHint
{
	gchar    *key;
	gchar    *description;
	gboolean  is_prefix;
};

G_DEFINE_BOXED_TYPE(LatticeKeyHint, lattice_key_hint, lattice_key_hint_copy, lattice_key_hint_free)

typedef struct
{
	LatticeKeymapState  state;
	gchar              *sequence;
	gchar              *command;    /* "" unbinds (an override) */
} Binding;

struct _LatticeKeymap
{
	GObject               parent_instance;

	LatticeKeymapProfile  profile;
	GPtrArray            *profile_bindings;  /* Binding*: the profile's own */
	GPtrArray            *bindings;          /* Binding*: frontends' and the user's, over them */
	GHashTable           *labels;            /* prefix -> "+file" */
	gchar                *pending;           /* the half-typed sequence, or NULL */
	gboolean              picker_g;          /* a picker's g, waiting for the second one */
};

G_DEFINE_FINAL_TYPE(LatticeKeymap, lattice_keymap, G_TYPE_OBJECT)

/* ── enums and the hint ──────────────────────────────────────────────── */

GType
lattice_keymap_profile_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_KEYMAP_PROFILE_DOOM, "LATTICE_KEYMAP_PROFILE_DOOM", "doom" },
		{ LATTICE_KEYMAP_PROFILE_EMACS, "LATTICE_KEYMAP_PROFILE_EMACS", "emacs" },
		{ LATTICE_KEYMAP_PROFILE_VIM, "LATTICE_KEYMAP_PROFILE_VIM", "vim" },
		{ LATTICE_KEYMAP_PROFILE_NONE, "LATTICE_KEYMAP_PROFILE_NONE", "none" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeKeymapProfile"), values));
	return type_id;
}

GType
lattice_keymap_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_KEYMAP_STATE_GLOBAL, "LATTICE_KEYMAP_STATE_GLOBAL", "global" },
		{ LATTICE_KEYMAP_STATE_NORMAL, "LATTICE_KEYMAP_STATE_NORMAL", "normal" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeKeymapState"), values));
	return type_id;
}

GType
lattice_key_result_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_KEY_RESULT_PASS, "LATTICE_KEY_RESULT_PASS", "pass" },
		{ LATTICE_KEY_RESULT_PENDING, "LATTICE_KEY_RESULT_PENDING", "pending" },
		{ LATTICE_KEY_RESULT_COMMAND, "LATTICE_KEY_RESULT_COMMAND", "command" },
		{ LATTICE_KEY_RESULT_UNDEFINED, "LATTICE_KEY_RESULT_UNDEFINED", "undefined" },
		{ LATTICE_KEY_RESULT_QUIT, "LATTICE_KEY_RESULT_QUIT", "quit" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeKeyResult"), values));
	return type_id;
}

GType
lattice_picker_action_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_PICKER_PASS, "LATTICE_PICKER_PASS", "pass" },
		{ LATTICE_PICKER_PENDING, "LATTICE_PICKER_PENDING", "pending" },
		{ LATTICE_PICKER_LEFT, "LATTICE_PICKER_LEFT", "left" },
		{ LATTICE_PICKER_RIGHT, "LATTICE_PICKER_RIGHT", "right" },
		{ LATTICE_PICKER_UP, "LATTICE_PICKER_UP", "up" },
		{ LATTICE_PICKER_DOWN, "LATTICE_PICKER_DOWN", "down" },
		{ LATTICE_PICKER_HALF_PAGE_UP, "LATTICE_PICKER_HALF_PAGE_UP", "half-page-up" },
		{ LATTICE_PICKER_HALF_PAGE_DOWN, "LATTICE_PICKER_HALF_PAGE_DOWN", "half-page-down" },
		{ LATTICE_PICKER_PAGE_UP, "LATTICE_PICKER_PAGE_UP", "page-up" },
		{ LATTICE_PICKER_PAGE_DOWN, "LATTICE_PICKER_PAGE_DOWN", "page-down" },
		{ LATTICE_PICKER_FIRST, "LATTICE_PICKER_FIRST", "first" },
		{ LATTICE_PICKER_LAST, "LATTICE_PICKER_LAST", "last" },
		{ LATTICE_PICKER_CHOOSE, "LATTICE_PICKER_CHOOSE", "choose" },
		{ LATTICE_PICKER_SEARCH, "LATTICE_PICKER_SEARCH", "search" },
		{ LATTICE_PICKER_BROWSE, "LATTICE_PICKER_BROWSE", "browse" },
		{ LATTICE_PICKER_CLOSE, "LATTICE_PICKER_CLOSE", "close" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticePickerAction"), values));
	return type_id;
}

static LatticeKeyHint *
hint_new(
	const gchar *key,
	const gchar *description,
	gboolean     is_prefix
){
	LatticeKeyHint *hint = g_new0(LatticeKeyHint, 1);

	hint->key = g_strdup(key);
	hint->description = g_strdup(description);
	hint->is_prefix = is_prefix;
	return hint;
}

/**
 * lattice_key_hint_new:
 * @key: the key ("C-f", "RET")
 * @description: what it does ("find-file", "accept")
 * @is_prefix: whether it starts a longer sequence
 *
 * Returns: (transfer full): a hint
 */
LatticeKeyHint *
lattice_key_hint_new(
	const gchar *key,
	const gchar *description,
	gboolean     is_prefix
){
	g_return_val_if_fail(key != NULL, NULL);
	return hint_new(key, description, is_prefix);
}

/**
 * lattice_key_hint_copy:
 * @self: a #LatticeKeyHint
 *
 * Returns: (transfer full): a copy
 */
LatticeKeyHint *
lattice_key_hint_copy(
	const LatticeKeyHint *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return hint_new(self->key, self->description, self->is_prefix);
}

/**
 * lattice_key_hint_free:
 * @self: (nullable): a #LatticeKeyHint
 */
void
lattice_key_hint_free(
	LatticeKeyHint *self
){
	if (self == NULL)
		return;
	g_free(self->key);
	g_free(self->description);
	g_free(self);
}

/**
 * lattice_key_hint_get_key:
 * @self: a #LatticeKeyHint
 *
 * Returns: the key that may follow ("C-f"), or a binding's whole sequence
 */
const gchar *
lattice_key_hint_get_key(
	const LatticeKeyHint *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->key;
}

/**
 * lattice_key_hint_get_description:
 * @self: a #LatticeKeyHint
 *
 * Returns: the command it runs ("find-file"), or a prefix's label ("+file")
 */
const gchar *
lattice_key_hint_get_description(
	const LatticeKeyHint *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->description;
}

/**
 * lattice_key_hint_get_is_prefix:
 * @self: a #LatticeKeyHint
 *
 * Returns: whether the key starts a longer sequence
 */
gboolean
lattice_key_hint_get_is_prefix(
	const LatticeKeyHint *self
){
	g_return_val_if_fail(self != NULL, FALSE);
	return self->is_prefix;
}

/* ── bindings ────────────────────────────────────────────────────────── */

static void
binding_free(
	gpointer data
){
	Binding *b = data;

	g_free(b->sequence);
	g_free(b->command);
	g_free(b);
}

/* Sets (or replaces) a binding in @array. */
static void
put(
	GPtrArray          *array,
	LatticeKeymapState  state,
	const gchar        *sequence,
	const gchar        *command
){
	Binding *b;
	guint i;

	for (i = 0; i < array->len; i++)
	{
		b = g_ptr_array_index(array, i);
		if (b->state == state && strcmp(b->sequence, sequence) == 0)
		{
			g_free(b->command);
			b->command = g_strdup(command);
			return;
		}
	}
	b = g_new0(Binding, 1);
	b->state = state;
	b->sequence = g_strdup(sequence);
	b->command = g_strdup(command);
	g_ptr_array_add(array, b);
}

/* The leader's bindings, under SPC (normal) and M-SPC (always). */
static const struct
{
	const gchar *keys;
	const gchar *command;
} doom_leader[] = {
	{ ".", "find-file" },          { ",", "switch-room" },       { ":", "execute-command" },
	{ "SPC", "switch-room" },      { "b b", "switch-room" },     { "b k", "close-pane" },
	{ "b n", "next-room" },        { "b p", "previous-room" },   { "b s", "save" },
	{ "f f", "find-file" },        { "f a", "attach-file" },     { "f s", "save" },
	{ "w v", "split-right" },      { "w s", "split-below" },     { "w d", "close-pane" },
	{ "w w", "other-pane" },       { "w o", "close-other-panes" },
	{ "t t", "next-theme" },       { "t z", "zoom-reset" },
	{ "r i", "room-info" },        { "r s", "room-settings" },   { "r r", "mark-all-read" },
	{ "r t", "threads" },          { "o p", "preferences" },     { "h b", "describe-bindings" },
	{ "s s", "search-room" },      { "s S", "search-all" },      { "s q", "query" },
	{ "s f", "find-attachments" }, { "s h", "saved-queries" },   { "s p", "query-history" },
	{ "s o", "smart-folder" },     { "s n", "smart-folder-new" }, { "s e", "smart-folder-edit" },
	{ "s d", "smart-folder-delete" }, { "s w", "smart-folder-watch" },
	{ "o v", "open-video" },       { "r p", "pinned-messages" }, { "r m", "message-actions" },
	{ "r w", "widget-add" },       { "d d", "dashboard" },       { "d a", "widget-add" },
	{ "d e", "dashboard-edit" },   { "d n", "dashboard-next" },  { "d r", "widget-refresh" },
	{ "a s", "ai-summarize" },     { "a r", "ai-summarize-range" }, { "a m", "ai-catch-up" },
	{ "a p", "ai-rephrase" },      { "a a", "ai-ask" },          { "a t", "ai-action-items" },
	{ "a v", "ai-media-summary" }, { "a i", "ai-describe-image" }, { "a n", "ai-call-notes" },
	{ "a c", "ai-record-call" },     { "i s", "sticker-picker" },
	{ "q q", "quit" },
};

static const struct
{
	const gchar *prefix;
	const gchar *label;
} doom_leader_labels[] = {
	{ "b", "+room" }, { "f", "+file" }, { "w", "+window" }, { "t", "+toggle" }, { "r", "+room-info" },
	{ "o", "+open" }, { "h", "+help" }, { "q", "+quit" }, { "s", "+search" }, { "d", "+dashboard" },
	{ "a", "+ai" }, { "i", "+insert" },
};

/* Emacs's chords: doom and emacs. */
static const struct
{
	const gchar *sequence;
	const gchar *command;
} emacs_chords[] = {
	{ "M-x", "execute-command" },     { "C-x C-f", "find-file" },     { "C-x b", "switch-room" },
	{ "C-x C-b", "switch-room" },     { "C-x C-s", "save" },          { "C-x C-w", "save" },
	{ "C-x k", "close-pane" },        { "C-x 0", "close-pane" },      { "C-x 1", "close-other-panes" },
	{ "C-x 2", "split-below" },       { "C-x 3", "split-right" },     { "C-x o", "other-pane" },
	{ "C-x C-c", "quit" },            { "C-x <", "previous-room" },   { "C-x >", "next-room" },
	{ "C-c C-c", "send-message" },    { "C-c C-k", "clear-message" }, { "C-c C-a", "attach-file" },
	{ "C-c C-r", "reply-last" },      { "C-c C-e", "edit-last" },     { "C-c C-t", "threads" },
	{ "C-c C-m", "mark-all-read" },   { "C-c C-i", "room-info" },     { "C-c '", "edit-in-editor" },
	{ "C-h b", "describe-bindings" }, { "C-g", "keyboard-quit" },   { "M-w", "copy-selection" },
	{ "C-c s", "search-room" },       { "C-c S", "search-all" },      { "C-c q", "query" },
	{ "C-c f", "find-attachments" },  { "C-c v", "open-video" },    { "C-c p", "pinned-messages" },
	{ "C-c m", "message-actions" },   { "C-c d", "dashboard" },     { "C-c w", "widget-add" },
	{ "C-c a s", "ai-summarize" },    { "C-c a r", "ai-summarize-range" }, { "C-c a m", "ai-catch-up" },
	{ "C-c a p", "ai-rephrase" },     { "C-c a a", "ai-ask" },      { "C-c a t", "ai-action-items" },
	{ "C-c a v", "ai-media-summary" }, { "C-c a i", "ai-describe-image" }, { "C-c a n", "ai-call-notes" },
	{ "C-c a c", "ai-record-call" },
	{ "C-c F", "smart-folder" },      { "C-c C-f", "smart-folder-new" },
	{ "C-c i s", "sticker-picker" },
};

static const struct
{
	const gchar *prefix;
	const gchar *label;
} emacs_labels[] = {
	{ "C-x", "+ctl-x" }, { "C-c", "+room" }, { "C-h", "+help" }, { "C-c a", "+ai" },
	{ "C-c i", "+insert" },
};

/*
 * none: no modes and no prefixes, so every key types unless it is one of
 * these, the shortcuts desktop applications use.  Ctrl+Shift chords are
 * GTK's (a terminal cannot tell them from Ctrl alone): the terminal gets
 * Ctrl+F, Ctrl+P and F1.  Ctrl+Shift+U is left alone: it is GTK's
 * Unicode input in text fields.
 */
static const struct
{
	const gchar *sequence;
	const gchar *command;
} desktop_keys[] = {
	{ "C-f", "search-room" },        { "C-F", "search-all" },
	{ "C-P", "execute-command" },    { "C-p", "execute-command" },
	{ "C-,", "preferences" },        { "C-A", "attach-file" },
	{ "C-I", "room-info" },          { "C-T", "threads" },
	{ "C-L", "query" },              { "F1", "describe-bindings" },
};

/* The profile's own bindings and prefix labels. */
static void
load_profile(
	LatticeKeymap *self
){
	gsize i;

	g_ptr_array_set_size(self->profile_bindings, 0);
	g_hash_table_remove_all(self->labels);
	if (self->profile == LATTICE_KEYMAP_PROFILE_NONE)
	{
		for (i = 0; i < G_N_ELEMENTS(desktop_keys); i++)
			put(self->profile_bindings, LATTICE_KEYMAP_STATE_GLOBAL, desktop_keys[i].sequence,
			    desktop_keys[i].command);
		return;
	}
	if (self->profile == LATTICE_KEYMAP_PROFILE_VIM)
	{
		/* vim has no chords: search is ? (every room) and g / (this
		 * room); / filters the room list as before */
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "?", "search-all");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g /", "search-room");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g q", "query");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g v", "open-video");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g p", "pinned-messages");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g m", "message-actions");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g d", "dashboard");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g i", "room-info");
		/* smart folders: g F opens one, g N makes one from a query */
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g F", "smart-folder");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g N", "smart-folder-new");
		/* AI under g a, the same second keys as C-c a and SPC a */
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a s", "ai-summarize");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a r", "ai-summarize-range");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a m", "ai-catch-up");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a p", "ai-rephrase");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a a", "ai-ask");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a t", "ai-action-items");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a v", "ai-media-summary");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a i", "ai-describe-image");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a n", "ai-call-notes");
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, "g a c", "ai-record-call");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(emacs_chords); i++)
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_GLOBAL, emacs_chords[i].sequence, emacs_chords[i].command);
	for (i = 0; i < G_N_ELEMENTS(emacs_labels); i++)
		g_hash_table_replace(self->labels, g_strdup(emacs_labels[i].prefix), g_strdup(emacs_labels[i].label));
	if (self->profile != LATTICE_KEYMAP_PROFILE_DOOM)
		return;
	for (i = 0; i < G_N_ELEMENTS(doom_leader); i++)
	{
		g_autofree gchar *spc = g_strconcat("SPC ", doom_leader[i].keys, NULL);
		g_autofree gchar *alt = g_strconcat("M-SPC ", doom_leader[i].keys, NULL);

		put(self->profile_bindings, LATTICE_KEYMAP_STATE_NORMAL, spc, doom_leader[i].command);
		put(self->profile_bindings, LATTICE_KEYMAP_STATE_GLOBAL, alt, doom_leader[i].command);
	}
	g_hash_table_replace(self->labels, g_strdup("SPC"), g_strdup("+leader"));
	g_hash_table_replace(self->labels, g_strdup("M-SPC"), g_strdup("+leader"));
	for (i = 0; i < G_N_ELEMENTS(doom_leader_labels); i++)
	{
		g_hash_table_replace(self->labels, g_strconcat("SPC ", doom_leader_labels[i].prefix, NULL),
		                     g_strdup(doom_leader_labels[i].label));
		g_hash_table_replace(self->labels, g_strconcat("M-SPC ", doom_leader_labels[i].prefix, NULL),
		                     g_strdup(doom_leader_labels[i].label));
	}
}

/* The command bound to @sequence in @state, overrides first; "" when
 * unbound by an override, NULL when not bound at all. */
static const gchar *
effective(
	LatticeKeymap      *self,
	LatticeKeymapState  state,
	const gchar        *sequence
){
	guint i;

	for (i = 0; i < self->bindings->len; i++)
	{
		Binding *b = g_ptr_array_index(self->bindings, i);

		if (b->state == state && strcmp(b->sequence, sequence) == 0)
			return b->command;
	}
	for (i = 0; i < self->profile_bindings->len; i++)
	{
		Binding *b = g_ptr_array_index(self->profile_bindings, i);

		if (b->state == state && strcmp(b->sequence, sequence) == 0)
			return b->command;
	}
	return NULL;
}

/* Calls @func for every binding in force (overrides hide the profile's;
 * unbound ones are skipped), in @states (typing: global only). */
static void
foreach_binding(
	LatticeKeymap *self,
	gboolean       typing,
	void         (*func)(const Binding *b, gpointer data),
	gpointer       data
){
	GPtrArray *layers[2];
	guint l;
	guint i;

	layers[0] = self->bindings;
	layers[1] = self->profile_bindings;
	for (l = 0; l < 2; l++)
		for (i = 0; i < layers[l]->len; i++)
		{
			Binding *b = g_ptr_array_index(layers[l], i);

			if (typing && b->state != LATTICE_KEYMAP_STATE_GLOBAL)
				continue;
			/* a profile binding an override replaced is not in force */
			if (l == 1)
			{
				guint j;
				gboolean overridden = FALSE;

				for (j = 0; j < self->bindings->len && !overridden; j++)
				{
					Binding *o = g_ptr_array_index(self->bindings, j);

					overridden = o->state == b->state && strcmp(o->sequence, b->sequence) == 0;
				}
				if (overridden)
					continue;
			}
			if (b->command == NULL || *b->command == '\0')
				continue;
			func(b, data);
		}
}

/* ── object ──────────────────────────────────────────────────────────── */

static void
lattice_keymap_finalize(
	GObject *object
){
	LatticeKeymap *self = LATTICE_KEYMAP(object);

	g_ptr_array_unref(self->profile_bindings);
	g_ptr_array_unref(self->bindings);
	g_hash_table_unref(self->labels);
	g_free(self->pending);
	G_OBJECT_CLASS(lattice_keymap_parent_class)->finalize(object);
}

static void
lattice_keymap_class_init(
	LatticeKeymapClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_keymap_finalize;
}

static void
lattice_keymap_init(
	LatticeKeymap *self
){
	self->profile_bindings = g_ptr_array_new_with_free_func(binding_free);
	self->bindings = g_ptr_array_new_with_free_func(binding_free);
	self->labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * lattice_keymap_new:
 * @profile: the style of keys
 *
 * Returns: (transfer full): a keymap with @profile's bindings
 */
LatticeKeymap *
lattice_keymap_new(
	LatticeKeymapProfile profile
){
	LatticeKeymap *self = g_object_new(LATTICE_TYPE_KEYMAP, NULL);

	self->profile = profile;
	load_profile(self);
	return self;
}

/**
 * lattice_keymap_profile_from_string:
 * @value: (nullable): "none", "doom", "emacs" or "vim" (`ui.keymap`)
 *
 * Returns: the profile; none (the default) for anything else
 */
LatticeKeymapProfile
lattice_keymap_profile_from_string(
	const gchar *value
){
	if (g_strcmp0(value, "doom") == 0)
		return LATTICE_KEYMAP_PROFILE_DOOM;
	if (g_strcmp0(value, "emacs") == 0)
		return LATTICE_KEYMAP_PROFILE_EMACS;
	if (g_strcmp0(value, "vim") == 0)
		return LATTICE_KEYMAP_PROFILE_VIM;
	return LATTICE_KEYMAP_PROFILE_NONE;
}

/**
 * lattice_keymap_profile_is_modal:
 * @profile: a #LatticeKeymapProfile
 *
 * Whether the profile has a normal state out of the composer, where
 * letters are commands (j, k, r, SPC ...): doom and vim.  Frontends ask
 * this rather than naming profiles.
 *
 * Returns: %TRUE for doom and vim
 */
gboolean
lattice_keymap_profile_is_modal(
	LatticeKeymapProfile profile
){
	return profile == LATTICE_KEYMAP_PROFILE_DOOM || profile == LATTICE_KEYMAP_PROFILE_VIM;
}

/**
 * lattice_keymap_is_modal:
 * @self: a #LatticeKeymap
 *
 * Returns: whether its profile is modal (lattice_keymap_profile_is_modal())
 */
gboolean
lattice_keymap_is_modal(
	LatticeKeymap *self
){
	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), FALSE);
	return lattice_keymap_profile_is_modal(self->profile);
}

/**
 * lattice_keymap_get_profile:
 * @self: a #LatticeKeymap
 *
 * Returns: the profile in use
 */
LatticeKeymapProfile
lattice_keymap_get_profile(
	LatticeKeymap *self
){
	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), LATTICE_KEYMAP_PROFILE_DOOM);
	return self->profile;
}

/**
 * lattice_keymap_set_profile:
 * @self: a #LatticeKeymap
 * @profile: the style of keys
 *
 * Swaps the profile's own bindings; the frontends' and the user's stay.
 */
void
lattice_keymap_set_profile(
	LatticeKeymap        *self,
	LatticeKeymapProfile  profile
){
	g_return_if_fail(LATTICE_IS_KEYMAP(self));
	self->profile = profile;
	lattice_keymap_reset(self);
	load_profile(self);
}

/**
 * lattice_keymap_bind:
 * @self: a #LatticeKeymap
 * @state: when the keys work
 * @sequence: the keys ("C-c t", "g g")
 * @command: (nullable): the command's name; %NULL or "" unbinds the
 *   sequence (also the profile's)
 * @error: return location for a #GError
 *
 * Binds over the profile (a frontend's keys, the user's).
 *
 * Returns: %FALSE for a malformed sequence or command name
 */
gboolean
lattice_keymap_bind(
	LatticeKeymap       *self,
	LatticeKeymapState   state,
	const gchar         *sequence,
	const gchar         *command,
	GError             **error
){
	const gchar *p;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), FALSE);
	if (!lattice_key_sequence_is_valid(sequence))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a key sequence: %s",
		            sequence != NULL ? sequence : "(none)");
		return FALSE;
	}
	for (p = command; p != NULL && *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_' && *p != ' ' && *p != '.')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a command name: %s", command);
			return FALSE;
		}
	put(self->bindings, state, sequence, command != NULL ? command : "");
	return TRUE;
}

/**
 * lattice_keymap_bind_messages:
 * @self: a #LatticeKeymap
 *
 * Binds the keys of a window's normal mode in a modal profile (doom, vim):
 * moving over messages, acting on the selected one, and between rooms.
 * The commands are the frontend's to register.  Does nothing in a profile
 * without modes.  Call it before the user's own `keys.bindings`, which then
 * win.
 */
void
lattice_keymap_bind_messages(
	LatticeKeymap *self
){
	static const struct
	{
		const gchar *keys;
		const gchar *command;
	} normal[] = {
		/* moving: the message cursor; counts allowed (5k) */
		{ "j", "select-next" },        { "k", "select-previous" },       { "g g", "select-first" },
		{ "G", "select-last" },        { "ESC", "select-none" },      { "l", "thread-enter" },
		{ "h", "thread-leave" },
		{ "C-d", "scroll-half-down" }, { "C-u", "scroll-half-up" },
		{ "C-e", "scroll-line-down" }, { "C-y", "scroll-line-up" },
		/* on the selected message */
		{ "r", "message-reply" },      { "t", "message-thread" },        { "e", "message-edit" },
		{ "+", "message-react" },      { "p", "message-pin" },           { "f", "message-forward" },
		{ "s", "message-share" },      { "y", "message-copy" },          { "Y", "message-copy-link" },
		{ "v", "message-source" },     { "d d", "message-remove" },      { "RET", "message-menu" },
		/* elsewhere */
		{ "i", "focus-composer" },     { "a", "focus-composer" },        { "o", "focus-composer" },
		{ "J", "next-room" },          { "K", "previous-room" },         { "/", "search-rooms" },
	};
	gsize i;

	g_return_if_fail(LATTICE_IS_KEYMAP(self));
	if (!lattice_keymap_is_modal(self))
		return;
	for (i = 0; i < G_N_ELEMENTS(normal); i++)
		lattice_keymap_bind(self, LATTICE_KEYMAP_STATE_NORMAL, normal[i].keys, normal[i].command, NULL);
}

/**
 * lattice_keymap_bind_from_string:
 * @self: a #LatticeKeymap
 * @line: "SEQUENCE = COMMAND", with an optional "normal:" or "global:"
 *   before it (one `keys.bindings` entry): "C-c t = next-theme",
 *   "normal: g r = mark-all-read", "C-x C-c = none" (unbinds)
 * @error: return location for a #GError
 *
 * Returns: %FALSE for a malformed line
 */
gboolean
lattice_keymap_bind_from_string(
	LatticeKeymap  *self,
	const gchar    *line,
	GError        **error
){
	LatticeKeymapState state = LATTICE_KEYMAP_STATE_GLOBAL;
	g_autofree gchar *copy = NULL;
	gchar *sequence;
	gchar *command;
	gchar *eq;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), FALSE);
	copy = g_strstrip(g_strdup(line != NULL ? line : ""));
	sequence = copy;
	if (g_str_has_prefix(sequence, "normal:"))
	{
		state = LATTICE_KEYMAP_STATE_NORMAL;
		sequence += strlen("normal:");
	}
	else if (g_str_has_prefix(sequence, "global:"))
		sequence += strlen("global:");
	eq = strrchr(sequence, '=');
	if (eq == NULL || eq == sequence)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "expected SEQUENCE = COMMAND: %s", line);
		return FALSE;
	}
	*eq = '\0';
	command = g_strstrip(eq + 1);
	sequence = g_strstrip(sequence);
	if (*command == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no command in: %s", line);
		return FALSE;
	}
	return lattice_keymap_bind(self, state, sequence, strcmp(command, "none") == 0 ? NULL : command, error);
}

/**
 * lattice_keymap_set_prefix_label:
 * @self: a #LatticeKeymap
 * @prefix: a sequence that starts longer ones ("C-c", "SPC g")
 * @label: (nullable): what the which-key list says for it ("+git")
 */
void
lattice_keymap_set_prefix_label(
	LatticeKeymap *self,
	const gchar   *prefix,
	const gchar   *label
){
	g_return_if_fail(LATTICE_IS_KEYMAP(self));
	g_return_if_fail(prefix != NULL);
	if (label == NULL)
		g_hash_table_remove(self->labels, prefix);
	else
		g_hash_table_replace(self->labels, g_strdup(prefix), g_strdup(label));
}

/**
 * lattice_keymap_lookup:
 * @self: a #LatticeKeymap
 * @state: the state
 * @sequence: the keys
 *
 * Returns: (nullable): the command bound to @sequence in @state, or %NULL
 */
const gchar *
lattice_keymap_lookup(
	LatticeKeymap      *self,
	LatticeKeymapState  state,
	const gchar        *sequence
){
	const gchar *command;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	command = sequence != NULL ? effective(self, state, sequence) : NULL;
	return (command != NULL && *command != '\0') ? command : NULL;
}

/* ── feeding keys ────────────────────────────────────────────────────── */

typedef struct
{
	const gchar *sequence;
	gsize        len;
	const gchar *exact;
	gboolean     longer;
} Scan;

static void
scan_one(
	const Binding *b,
	gpointer       data
){
	Scan *s = data;

	if (strcmp(b->sequence, s->sequence) == 0)
	{
		if (s->exact == NULL)
			s->exact = b->command;
	}
	else if (strncmp(b->sequence, s->sequence, s->len) == 0 && b->sequence[s->len] == ' ')
		s->longer = TRUE;
}

/* Whether @key carries Ctrl, Alt or Super, or is a key that types
 * nothing (F5, Left): only those start a sequence while typing. */
static gboolean
key_is_chord(
	const gchar *key
){
	const gchar *p = key;

	if (g_str_has_prefix(p, "C-") || g_str_has_prefix(p, "M-") || strstr(p, "s-") == p)
		return TRUE;
	while (p[0] == 'S' && p[1] == '-')
		p += 2;
	return g_utf8_strlen(p, -1) > 1 && strcmp(p, "SPC") != 0 && strcmp(p, "RET") != 0 && strcmp(p, "TAB") != 0 &&
	       strcmp(p, "DEL") != 0 && strcmp(p, "ESC") != 0 && strcmp(p, "Left") != 0 && strcmp(p, "Right") != 0 &&
	       strcmp(p, "Up") != 0 && strcmp(p, "Down") != 0 && strcmp(p, "Home") != 0 && strcmp(p, "End") != 0 &&
	       strcmp(p, "Delete") != 0;
}

/**
 * lattice_keymap_feed:
 * @self: a #LatticeKeymap
 * @key: (nullable): the key's canonical name (lattice_key_name())
 * @typing: whether the user is typing (the composer has the keyboard):
 *   only global bindings then, and only chords start them
 * @command: (out) (optional) (transfer full) (nullable): for COMMAND the
 *   command to run; for UNDEFINED the keys that were typed
 *
 * What @key means to the keymap (see the top of this file).
 *
 * Returns: the outcome
 */
LatticeKeyResult
lattice_keymap_feed(
	LatticeKeymap  *self,
	const gchar    *key,
	gboolean        typing,
	gchar         **command
){
	g_autofree gchar *sequence = NULL;
	Scan scan = { 0 };

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), LATTICE_KEY_RESULT_PASS);
	if (command != NULL)
		*command = NULL;
	if (key == NULL || *key == '\0')
		return LATTICE_KEY_RESULT_PASS;
	if (self->pending != NULL && strcmp(key, "C-g") == 0)
	{
		lattice_keymap_reset(self);
		return LATTICE_KEY_RESULT_QUIT;
	}
	if (self->pending == NULL && typing && !key_is_chord(key))
		return LATTICE_KEY_RESULT_PASS;
	sequence = self->pending != NULL ? g_strconcat(self->pending, " ", key, NULL) : g_strdup(key);
	scan.sequence = sequence;
	scan.len = strlen(sequence);
	foreach_binding(self, typing, scan_one, &scan);
	if (scan.longer)
	{
		g_free(self->pending);
		self->pending = g_steal_pointer(&sequence);
		return LATTICE_KEY_RESULT_PENDING;
	}
	if (scan.exact != NULL)
	{
		lattice_keymap_reset(self);
		if (command != NULL)
			*command = g_strdup(scan.exact);
		return LATTICE_KEY_RESULT_COMMAND;
	}
	if (self->pending != NULL)
	{
		lattice_keymap_reset(self);
		if (command != NULL)
			*command = g_steal_pointer(&sequence);
		return LATTICE_KEY_RESULT_UNDEFINED;
	}
	return LATTICE_KEY_RESULT_PASS;
}

/**
 * lattice_keymap_get_pending:
 * @self: a #LatticeKeymap
 *
 * Returns: (nullable): the half-typed sequence ("C-x"), or %NULL
 */
const gchar *
lattice_keymap_get_pending(
	LatticeKeymap *self
){
	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	return self->pending;
}

/**
 * lattice_keymap_reset:
 * @self: a #LatticeKeymap
 *
 * Forgets a half-typed sequence (focus moved, a click, a picker opened).
 */
void
lattice_keymap_reset(
	LatticeKeymap *self
){
	g_return_if_fail(LATTICE_IS_KEYMAP(self));
	g_clear_pointer(&self->pending, g_free);
	self->picker_g = FALSE;
}

typedef struct
{
	LatticeKeymap *self;
	const gchar   *prefix;
	gsize          len;
	GPtrArray     *out;
} Continue;

static void
continue_one(
	const Binding *b,
	gpointer       data
){
	Continue *c = data;
	const gchar *rest;
	const gchar *space;
	g_autofree gchar *next = NULL;
	gboolean is_prefix;
	guint i;

	if (strncmp(b->sequence, c->prefix, c->len) != 0 || b->sequence[c->len] != ' ')
		return;
	rest = b->sequence + c->len + 1;
	space = strchr(rest, ' ');
	next = space != NULL ? g_strndup(rest, (gsize)(space - rest)) : g_strdup(rest);
	is_prefix = space != NULL;
	for (i = 0; i < c->out->len; i++)
	{
		LatticeKeyHint *seen = g_ptr_array_index(c->out, i);

		if (strcmp(seen->key, next) == 0)
		{
			/* a key that is both: the longer sequences win, as feed() */
			if (is_prefix && !seen->is_prefix)
			{
				g_autofree gchar *full = g_strconcat(c->prefix, " ", next, NULL);
				const gchar *label = g_hash_table_lookup(c->self->labels, full);

				g_free(seen->description);
				seen->description = g_strdup(label != NULL ? label : "+prefix");
				seen->is_prefix = TRUE;
			}
			return;
		}
	}
	if (is_prefix)
	{
		g_autofree gchar *full = g_strconcat(c->prefix, " ", next, NULL);
		const gchar *label = g_hash_table_lookup(c->self->labels, full);

		g_ptr_array_add(c->out, hint_new(next, label != NULL ? label : "+prefix", TRUE));
	}
	else
		g_ptr_array_add(c->out, hint_new(next, b->command, FALSE));
}

/**
 * lattice_keymap_get_continuations:
 * @self: a #LatticeKeymap
 * @typing: as for lattice_keymap_feed()
 *
 * The which-key list: every key that may follow the half-typed sequence,
 * with the command it runs or, for a key that starts a longer sequence,
 * its label ("+file").
 *
 * Returns: (transfer full) (element-type LatticeKeyHint): the keys, in
 *   binding order; empty when nothing is pending
 */
GPtrArray *
lattice_keymap_get_continuations(
	LatticeKeymap *self,
	gboolean       typing
){
	Continue c = { 0 };

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	c.self = self;
	c.out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_key_hint_free);
	if (self->pending == NULL)
		return c.out;
	c.prefix = self->pending;
	c.len = strlen(self->pending);
	foreach_binding(self, typing, continue_one, &c);
	return c.out;
}

/* ── pickers ─────────────────────────────────────────────────────────── */

/* the profiles a picker key belongs to, and when */
#define IN_DOOM   (1 << LATTICE_KEYMAP_PROFILE_DOOM)
#define IN_EMACS  (1 << LATTICE_KEYMAP_PROFILE_EMACS)
#define IN_VIM    (1 << LATTICE_KEYMAP_PROFILE_VIM)
#define IN_NONE   (1 << LATTICE_KEYMAP_PROFILE_NONE)
#define IN_MODAL  (IN_DOOM | IN_VIM)
#define IN_PLAIN  (IN_EMACS | IN_NONE)
#define IN_ALL    (IN_MODAL | IN_PLAIN)
#define BROWSING  (1)
#define TYPING    (2)
#define ALWAYS    (BROWSING | TYPING)

static const struct
{
	guint                profiles;
	guint                when;
	const gchar         *key;
	LatticePickerAction  action;
} picker_keys[] = {
	/* every profile: the keys any grid has */
	{ IN_ALL, ALWAYS, "Up", LATTICE_PICKER_UP },
	{ IN_ALL, ALWAYS, "Down", LATTICE_PICKER_DOWN },
	{ IN_ALL, ALWAYS, "Page_Up", LATTICE_PICKER_PAGE_UP },
	{ IN_ALL, ALWAYS, "Page_Down", LATTICE_PICKER_PAGE_DOWN },
	{ IN_ALL, ALWAYS, "Home", LATTICE_PICKER_FIRST },
	{ IN_ALL, ALWAYS, "End", LATTICE_PICKER_LAST },
	{ IN_ALL, ALWAYS, "RET", LATTICE_PICKER_CHOOSE },
	/* doom and vim edit the search with Left / Right */
	{ IN_PLAIN, ALWAYS, "Left", LATTICE_PICKER_LEFT },
	{ IN_PLAIN, ALWAYS, "Right", LATTICE_PICKER_RIGHT },
	{ IN_MODAL, BROWSING, "Left", LATTICE_PICKER_LEFT },
	{ IN_MODAL, BROWSING, "Right", LATTICE_PICKER_RIGHT },
	/* Escape leaves the search first, where there is a state to go to */
	{ IN_MODAL, TYPING, "ESC", LATTICE_PICKER_BROWSE },
	{ IN_MODAL, BROWSING, "ESC", LATTICE_PICKER_CLOSE },
	{ IN_PLAIN, ALWAYS, "ESC", LATTICE_PICKER_CLOSE },
	/* Emacs's motions */
	{ IN_DOOM | IN_EMACS, ALWAYS, "C-g", LATTICE_PICKER_CLOSE },
	{ IN_DOOM | IN_EMACS | IN_VIM, ALWAYS, "C-n", LATTICE_PICKER_DOWN },
	{ IN_DOOM | IN_EMACS | IN_VIM, ALWAYS, "C-p", LATTICE_PICKER_UP },
	{ IN_EMACS, ALWAYS, "C-f", LATTICE_PICKER_RIGHT },
	{ IN_EMACS, ALWAYS, "C-b", LATTICE_PICKER_LEFT },
	{ IN_DOOM | IN_EMACS, ALWAYS, "C-v", LATTICE_PICKER_PAGE_DOWN },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M-v", LATTICE_PICKER_PAGE_UP },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M-<", LATTICE_PICKER_FIRST },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M->", LATTICE_PICKER_LAST },
	/* vim's; C-j / C-k also from the search, as Doom's vertico */
	{ IN_MODAL, ALWAYS, "C-j", LATTICE_PICKER_DOWN },
	{ IN_MODAL, ALWAYS, "C-k", LATTICE_PICKER_UP },
	{ IN_MODAL, BROWSING, "h", LATTICE_PICKER_LEFT },
	{ IN_MODAL, BROWSING, "j", LATTICE_PICKER_DOWN },
	{ IN_MODAL, BROWSING, "k", LATTICE_PICKER_UP },
	{ IN_MODAL, BROWSING, "l", LATTICE_PICKER_RIGHT },
	{ IN_MODAL, BROWSING, "G", LATTICE_PICKER_LAST },
	{ IN_MODAL, BROWSING, "C-d", LATTICE_PICKER_HALF_PAGE_DOWN },
	{ IN_MODAL, BROWSING, "C-u", LATTICE_PICKER_HALF_PAGE_UP },
	{ IN_MODAL, BROWSING, "C-f", LATTICE_PICKER_PAGE_DOWN },
	{ IN_MODAL, BROWSING, "C-b", LATTICE_PICKER_PAGE_UP },
	{ IN_MODAL, BROWSING, "/", LATTICE_PICKER_SEARCH },
	{ IN_MODAL, BROWSING, "i", LATTICE_PICKER_SEARCH },
	{ IN_MODAL, BROWSING, "SPC", LATTICE_PICKER_CHOOSE },
	{ IN_MODAL, BROWSING, "q", LATTICE_PICKER_CLOSE },
};

/**
 * lattice_keymap_feed_picker:
 * @self: a #LatticeKeymap
 * @key: (nullable): the key's canonical name (lattice_key_name())
 * @typing: whether the picker's search has the keyboard
 *
 * What @key does in a picker (the sticker grid), in the profile's style:
 *
 *   - none: the arrows, Page Up / Down, Home / End, Enter, Escape;
 *   - emacs: those, and C-n C-p C-f C-b, C-v M-v, M-< M->, C-g;
 *   - doom and vim: h j k l, g g / G, C-d / C-u, / or i to search, q to
 *     close; from the search C-j / C-k move and Escape goes back to the
 *     items (doom has Emacs's chords as well).
 *
 * In none and emacs the search always has the keyboard, so typing
 * filters; in doom and vim (lattice_keymap_is_modal()) the picker opens on
 * its items.  Since 0.51.6.
 *
 * Returns: what to do; %LATTICE_PICKER_PASS for a key that is not the
 *   picker's
 */
LatticePickerAction
lattice_keymap_feed_picker(
	LatticeKeymap *self,
	const gchar   *key,
	gboolean       typing
){
	gboolean after_g;
	guint i;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), LATTICE_PICKER_PASS);
	if (key == NULL)
		return LATTICE_PICKER_PASS;
	after_g = self->picker_g;
	self->picker_g = FALSE;
	if (!typing && lattice_keymap_is_modal(self) && strcmp(key, "g") == 0)
	{
		if (after_g)
			return LATTICE_PICKER_FIRST;
		self->picker_g = TRUE;
		return LATTICE_PICKER_PENDING;
	}
	for (i = 0; i < G_N_ELEMENTS(picker_keys); i++)
		if ((picker_keys[i].profiles & (1u << self->profile)) != 0 &&
		    (picker_keys[i].when & (typing ? TYPING : BROWSING)) != 0 && strcmp(picker_keys[i].key, key) == 0)
			return picker_keys[i].action;
	return LATTICE_PICKER_PASS;
}

/**
 * lattice_keymap_get_picker_hints:
 * @self: a #LatticeKeymap
 * @typing: whether the picker's search has the keyboard
 *
 * The keys worth showing under a picker, in the profile's style.  Since
 * 0.51.6.
 *
 * Returns: (transfer full) (element-type LatticeKeyHint): the hints
 */
GPtrArray *
lattice_keymap_get_picker_hints(
	LatticeKeymap *self,
	gboolean       typing
){
	GPtrArray *out;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_key_hint_free);
	if (lattice_keymap_is_modal(self) && !typing)
	{
		g_ptr_array_add(out, hint_new("h j k l", "move", FALSE));
		g_ptr_array_add(out, hint_new("g g / G", "first / last", FALSE));
		g_ptr_array_add(out, hint_new("/", "search", FALSE));
		g_ptr_array_add(out, hint_new("RET", "send", FALSE));
		g_ptr_array_add(out, hint_new("q", "close", FALSE));
	}
	else if (lattice_keymap_is_modal(self))
	{
		g_ptr_array_add(out, hint_new("C-j / C-k", "move", FALSE));
		g_ptr_array_add(out, hint_new("RET", "send", FALSE));
		g_ptr_array_add(out, hint_new("ESC", "back to the stickers", FALSE));
	}
	else if (self->profile == LATTICE_KEYMAP_PROFILE_EMACS)
	{
		g_ptr_array_add(out, hint_new("C-n C-p C-f C-b", "move", FALSE));
		g_ptr_array_add(out, hint_new("RET", "send", FALSE));
		g_ptr_array_add(out, hint_new("C-g", "close", FALSE));
	}
	else
	{
		g_ptr_array_add(out, hint_new("Arrows", "move", FALSE));
		g_ptr_array_add(out, hint_new("Enter", "send", FALSE));
		g_ptr_array_add(out, hint_new("Esc", "close", FALSE));
	}
	return out;
}

static void
list_one(
	const Binding *b,
	gpointer       data
){
	g_ptr_array_add(data, hint_new(b->sequence, b->command, FALSE));
}

/**
 * lattice_keymap_list_bindings:
 * @self: a #LatticeKeymap
 *
 * Every binding in force, overrides first (describe-bindings).
 *
 * Returns: (transfer full) (element-type LatticeKeyHint): the bindings:
 *   key the whole sequence, description the command
 */
GPtrArray *
lattice_keymap_list_bindings(
	LatticeKeymap *self
){
	GPtrArray *out;

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_key_hint_free);
	foreach_binding(self, FALSE, list_one, out);
	return out;
}

/**
 * lattice_key_sequence_describe:
 * @sequence: keys as Emacs prints them ("C-F", "C-x C-f")
 *
 * The same keys as a desktop application's menus write them, for people who
 * do not know that "C-F" has a Shift that "C-f" has not: "Ctrl+Shift+F",
 * "Ctrl+X Ctrl+F".
 *
 * Returns: (transfer full): the keys, written out
 */
gchar *
lattice_key_sequence_describe(
	const gchar *sequence
){
	static const struct { const gchar *name; const gchar *shown; } names[] = {
		{ "SPC", "Space" }, { "RET", "Enter" }, { "ESC", "Escape" }, { "TAB", "Tab" }, { "DEL", "Backspace" },
	};
	GString *out = g_string_new(NULL);
	g_auto(GStrv) keys = g_strsplit(sequence != NULL ? sequence : "", " ", -1);
	guint i;
	guint j;

	for (i = 0; keys[i] != NULL; i++)
	{
		const gchar *key = keys[i];
		const gchar *shown;
		gboolean chord = FALSE;
		gboolean shift = FALSE;

		if (*key == '\0')
			continue;
		if (out->len > 0)
			g_string_append_c(out, ' ');
		/* "C--" is Ctrl and the minus */
		for (; key[0] != '\0' && key[1] == '-' && key[2] != '\0'; key += 2)
		{
			if (key[0] == 'S')
				shift = TRUE;
			else if (key[0] == 'C' || key[0] == 'M')
			{
				g_string_append(out, key[0] == 'C' ? "Ctrl+" : "Alt+");
				chord = TRUE;
			}
			else
				break;
		}
		if (key[1] == '\0' && g_ascii_isupper(key[0]))
			shift = TRUE;
		if (shift)
			g_string_append(out, "Shift+");
		shown = key;
		for (j = 0; j < G_N_ELEMENTS(names); j++)
			if (strcmp(names[j].name, key) == 0)
				shown = names[j].shown;
		if ((chord || shift) && shown[1] == '\0')
			g_string_append_c(out, g_ascii_toupper(shown[0]));
		else
			g_string_append(out, shown);
	}
	return g_string_free(out, FALSE);
}

typedef struct
{
	const gchar *command;
	gchar       *global;
	gchar       *normal;
} WhereIs;

static void
where_one(
	const Binding *b,
	gpointer       data
){
	WhereIs *w = data;

	if (strcmp(b->command, w->command) != 0)
		return;
	if (b->state == LATTICE_KEYMAP_STATE_GLOBAL && w->global == NULL)
		w->global = g_strdup(b->sequence);
	else if (b->state == LATTICE_KEYMAP_STATE_NORMAL && w->normal == NULL)
		w->normal = g_strdup(b->sequence);
}

/**
 * lattice_keymap_where_is:
 * @self: a #LatticeKeymap
 * @command: a command name
 *
 * Returns: (transfer full) (nullable): a sequence that runs @command
 *   (global ones first), or %NULL; M-x shows it beside the command
 */
gchar *
lattice_keymap_where_is(
	LatticeKeymap *self,
	const gchar   *command
){
	WhereIs w = { 0 };

	g_return_val_if_fail(LATTICE_IS_KEYMAP(self), NULL);
	if (command == NULL)
		return NULL;
	w.command = command;
	foreach_binding(self, FALSE, where_one, &w);
	if (w.global != NULL)
	{
		g_free(w.normal);
		return w.global;
	}
	return w.normal;
}
