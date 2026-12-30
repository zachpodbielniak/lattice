/* lattice-composer-completion.h - completion in the message composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_COMPOSER_COMPLETION_H
#define LATTICE_COMPOSER_COMPLETION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_COMPLETION_EMOJI_MIN:
 *
 * Characters after ':' before emoji completion opens (so "12:30" and
 * ":)" never open it).
 */
#define LATTICE_COMPLETION_EMOJI_MIN (2)

/**
 * LATTICE_COMPLETION_MAX_RESULTS:
 *
 * Default and upper bound of candidates returned.
 */
#define LATTICE_COMPLETION_MAX_RESULTS (50)

/**
 * LatticeCompletionKind:
 * @LATTICE_COMPLETION_KIND_NONE: no trigger at the cursor
 * @LATTICE_COMPLETION_KIND_COMMAND: `/command` at the start of the text
 * @LATTICE_COMPLETION_KIND_MENTION: `@user`
 * @LATTICE_COMPLETION_KIND_EMOJI: `:shortcode`
 * @LATTICE_COMPLETION_KIND_ROOM: `#room`
 * @LATTICE_COMPLETION_KIND_CUSTOM_EMOJI: `:shortcode` matched a custom emoji
 *   of an emote pack (lattice_completion_item_get_image() is its image)
 *
 * What is being completed.  Values are append-only.
 */
typedef enum
{
	LATTICE_COMPLETION_KIND_NONE,
	LATTICE_COMPLETION_KIND_COMMAND,
	LATTICE_COMPLETION_KIND_MENTION,
	LATTICE_COMPLETION_KIND_EMOJI,
	LATTICE_COMPLETION_KIND_ROOM,
	LATTICE_COMPLETION_KIND_CUSTOM_EMOJI
} LatticeCompletionKind;

GType
lattice_completion_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_COMPLETION_KIND (lattice_completion_kind_get_type ())

/* ── LatticeCompletionItem ───────────────────────────────────────────── */

#define LATTICE_TYPE_COMPLETION_ITEM (lattice_completion_item_get_type ())

G_DECLARE_FINAL_TYPE(LatticeCompletionItem, lattice_completion_item, LATTICE, COMPLETION_ITEM, GObject)

LatticeCompletionItem *
lattice_completion_item_new(
	LatticeCompletionKind  kind,
	const gchar           *label,
	const gchar           *detail,
	const gchar           *replacement
);

LatticeCompletionKind
lattice_completion_item_get_kind(
	LatticeCompletionItem *self
);

const gchar *
lattice_completion_item_get_label(
	LatticeCompletionItem *self
);

const gchar *
lattice_completion_item_get_detail(
	LatticeCompletionItem *self
);

const gchar *
lattice_completion_item_get_replacement(
	LatticeCompletionItem *self
);

const gchar *
lattice_completion_item_get_image(
	LatticeCompletionItem *self
);

/* ── LatticeComposerCompletion ───────────────────────────────────────── */

#define LATTICE_TYPE_COMPOSER_COMPLETION (lattice_composer_completion_get_type ())

G_DECLARE_FINAL_TYPE(LatticeComposerCompletion, lattice_composer_completion, LATTICE, COMPOSER_COMPLETION, GObject)

LatticeCompletionKind
lattice_composer_completion_detect(
	const gchar  *text,
	gint          cursor,
	gint         *start,
	gchar       **query
);

gchar *
lattice_composer_completion_apply(
	const gchar           *text,
	gint                   cursor,
	LatticeCompletionItem *item,
	gint                  *new_cursor
);

LatticeComposerCompletion *
lattice_composer_completion_new(void);

void
lattice_composer_completion_set_commands(
	LatticeComposerCompletion *self,
	const gchar * const       *names,
	const gchar * const       *descriptions
);

void
lattice_composer_completion_set_members(
	LatticeComposerCompletion *self,
	GListModel                *members
);

void
lattice_composer_completion_set_people(
	LatticeComposerCompletion *self,
	GListModel                *people
);

void
lattice_composer_completion_set_rooms(
	LatticeComposerCompletion *self,
	GListModel                *rooms
);

void
lattice_composer_completion_set_emoji_enabled(
	LatticeComposerCompletion *self,
	gboolean                   enabled
);

void
lattice_composer_completion_set_custom_emoji(
	LatticeComposerCompletion *self,
	GListModel                *packs
);

GListModel *
lattice_composer_completion_complete(
	LatticeComposerCompletion *self,
	const gchar               *text,
	gint                       cursor,
	guint                      max_results
);

G_END_DECLS

#endif /* LATTICE_COMPOSER_COMPLETION_H */
