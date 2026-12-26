/* lattice-lrg-models.h - what the libregnum frontend decides without drawing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Page logic over liblattice and nothing else: no libregnum header, so
 * tests/test-lrg-models-*.c check it in every build, with or without
 * LRG_BACKEND.  `make layering-check` keeps it that way.
 */

#ifndef LATTICE_LRG_MODELS_H
#define LATTICE_LRG_MODELS_H

#include <lattice.h>

G_BEGIN_DECLS

/* ── colours (lattice-lrg-look-model.c) ──────────────────────────────── */

typedef struct
{
	guint8 r;
	guint8 g;
	guint8 b;
} LatticeLrgRgb;

gdouble
lattice_lrg_contrast(
	LatticeLrgRgb a,
	LatticeLrgRgb b
);

LatticeLrgRgb
lattice_lrg_mix(
	LatticeLrgRgb a,
	LatticeLrgRgb b,
	gdouble       t
);

LatticeLrgRgb
lattice_lrg_readable(
	LatticeLrgRgb text,
	LatticeLrgRgb ground,
	gdouble       ratio
);

gdouble
lattice_lrg_panel_opacity(
	LatticeLrgRgb text,
	LatticeLrgRgb panel,
	LatticeLrgRgb worst,
	gdouble       wanted,
	gdouble       ratio
);

LatticeLrgRgb
lattice_lrg_theme_rgb(
	LatticeTheme  *theme,
	const gchar   *name,
	LatticeLrgRgb  fallback
);

/* One theme seen through one scene, as RGB. */
typedef struct
{
	LatticeLrgRgb window;
	LatticeLrgRgb panel;
	LatticeLrgRgb text;
	LatticeLrgRgb dim;
	LatticeLrgRgb accent;        /* fills: selection, buttons, own bubbles */
	LatticeLrgRgb on_accent;
	LatticeLrgRgb highlight;     /* accent-coloured text and lines */
	LatticeLrgRgb link;
	LatticeLrgRgb bubble;        /* other people's messages */
	LatticeLrgRgb bubble_text;
	LatticeLrgRgb success;
	LatticeLrgRgb warning;
	LatticeLrgRgb error;
	LatticeLrgRgb background[3];
	gdouble       panel_opacity;
	gboolean      dark;
} LatticeLrgPalette;

void
lattice_lrg_palette_init(
	LatticeLrgPalette *self,
	LatticeTheme      *theme,
	LatticeScene      *scene
);

LatticeLrgRgb
lattice_lrg_sender_color(
	const LatticeLrgPalette *palette,
	const gchar             *user_id
);

/* How much of a scene the settings allow. */
typedef struct
{
	gboolean glass;
	gboolean bloom;
	gboolean moving;          /* the background */
	gboolean animations;      /* rows, panels, transitions */
	gdouble  particles;       /* share of a scene's counts, 0 for none */
	gdouble  fps;             /* while only the background moves; 0: full rate */
} LatticeLrgEffects;

void
lattice_lrg_effects_init(
	LatticeLrgEffects *self,
	LatticeConfig     *config
);

/* ── the sidebar (lattice-lrg-sidebar-model.c) ───────────────────────── */

#define LATTICE_TYPE_LRG_SIDEBAR_ENTRY (lattice_lrg_sidebar_entry_get_type ())
G_DECLARE_FINAL_TYPE(LatticeLrgSidebarEntry, lattice_lrg_sidebar_entry, LATTICE, LRG_SIDEBAR_ENTRY, GObject)

LatticeRoomListItem *
lattice_lrg_sidebar_entry_get_room(
	LatticeLrgSidebarEntry *self
);

const gchar *
lattice_lrg_sidebar_entry_get_group(
	LatticeLrgSidebarEntry *self
);

const gchar *
lattice_lrg_sidebar_entry_get_label(
	LatticeLrgSidebarEntry *self
);

gboolean
lattice_lrg_sidebar_entry_get_folded(
	LatticeLrgSidebarEntry *self
);

guint
lattice_lrg_sidebar_entry_get_unread(
	LatticeLrgSidebarEntry *self,
	guint                  *highlights
);

#define LATTICE_TYPE_LRG_SIDEBAR_MODEL (lattice_lrg_sidebar_model_get_type ())
G_DECLARE_FINAL_TYPE(LatticeLrgSidebarModel, lattice_lrg_sidebar_model, LATTICE, LRG_SIDEBAR_MODEL, GObject)

LatticeLrgSidebarModel *
lattice_lrg_sidebar_model_new(
	LatticeRoomListModel *rooms
);

void
lattice_lrg_sidebar_model_refresh(
	LatticeLrgSidebarModel *self
);

gint
lattice_lrg_sidebar_model_find_room(
	LatticeLrgSidebarModel *self,
	const gchar            *room_id
);

const gchar *
lattice_lrg_sidebar_model_step(
	LatticeLrgSidebarModel *self,
	const gchar            *room_id,
	gint                    delta
);

/* ── keys (lattice-lrg-keys-model.c) ─────────────────────────────────── */

gchar *
lattice_lrg_key_name(
	gint         code,
	const gchar *layout_name,
	gboolean     ctrl,
	gboolean     alt,
	gboolean     shift,
	gboolean     super
);

gchar *
lattice_lrg_char_name(
	gunichar c,
	gboolean alt
);

gboolean
lattice_lrg_count_feed(
	guint       *count,
	const gchar *key
);

/* ── timeline rows (lattice-lrg-timeline-model.c) ────────────────────── */

typedef enum
{
	LATTICE_LRG_ROW_MESSAGE,      /* a bubble */
	LATTICE_LRG_ROW_NOTE,         /* a centred, dim line */
	LATTICE_LRG_ROW_DIVIDER,      /* a day, or "new messages" */
	LATTICE_LRG_ROW_WARNING       /* a security warning */
} LatticeLrgRowKind;

LatticeLrgRowKind
lattice_lrg_row_kind(
	LatticeTimelineItem *item
);

const gchar *
lattice_lrg_row_shield(
	LatticeTimelineItem *item,
	gboolean            *bad
);

const gchar *
lattice_lrg_row_doubt(
	LatticeTimelineItem *item
);

const gchar *
lattice_lrg_row_unsent(
	LatticeTimelineItem *item
);

/* How many different custom emoji of one message are shown as pictures */
#define LATTICE_LRG_MESSAGE_EMOTES (100)

gboolean
lattice_lrg_emote_allowed(
	GHashTable  *seen,
	const gchar *mxc
);

/* How many of those who read a message are shown with a picture */
#define LATTICE_LRG_READERS (5)

gchar *
lattice_lrg_seen_by(
	const gchar * const *names,
	guint                total
);

gfloat
lattice_lrg_chat_column(
	gfloat width,
	gint64 wanted
);

gchar *
lattice_lrg_row_card(
	LatticeTimelineItem  *item,
	const gchar         **icon,
	gchar               **detail
);

void
lattice_lrg_fit_size(
	guint    width,
	guint    height,
	gdouble  max_width,
	gdouble  max_height,
	gdouble *out_width,
	gdouble *out_height
);

gchar *
lattice_lrg_initials(
	const gchar *name
);

gboolean
lattice_lrg_auto_load(
	LatticeConfig *config,
	guint64        size
);

gchar *
lattice_lrg_copied_text(
	LatticeRichText *rich,
	const gchar     *text,
	gsize            from,
	gsize            to,
	gboolean         reveal
);

guint
lattice_lrg_span_run(
	GListModel  *spans,
	const gchar *text,
	guint       *index
);

/* ── pictures (lattice-lrg-picture-model.c) ──────────────────────────── */

guint
lattice_lrg_animation_step(
	LatticeAnimation *animation,
	guint             frame,
	guint64           elapsed,
	guint64          *left
);

gboolean
lattice_lrg_animation_wanted(
	LatticeGifAutoplay mode,
	gboolean           hovered,
	gboolean           clicked
);

/* A picture in a window: x and y move its middle from the window's. */
typedef struct
{
	gdouble picture_width;
	gdouble picture_height;
	gdouble width;
	gdouble height;
	gdouble fit;            /* the zoom that shows all of it */
	gdouble zoom;
	gdouble x;
	gdouble y;
} LatticeLrgViewport;

void
lattice_lrg_viewport_fit(
	LatticeLrgViewport *self,
	gdouble             picture_width,
	gdouble             picture_height,
	gdouble             width,
	gdouble             height
);

void
lattice_lrg_viewport_resize(
	LatticeLrgViewport *self,
	gdouble             width,
	gdouble             height
);

void
lattice_lrg_viewport_zoom(
	LatticeLrgViewport *self,
	gdouble             factor,
	gdouble             at_x,
	gdouble             at_y
);

void
lattice_lrg_viewport_pan(
	LatticeLrgViewport *self,
	gdouble             dx,
	gdouble             dy
);

gboolean
lattice_lrg_is_picture(
	LatticeTimelineItem *item
);

gint
lattice_lrg_next_picture(
	GListModel  *timeline,
	const gchar *key,
	gint         step
);

/* ── the picker (lattice-lrg-picker-model.c) ─────────────────────────── */

typedef enum
{
	LATTICE_LRG_PICK_EMOJI,
	LATTICE_LRG_PICK_STICKER,
	LATTICE_LRG_PICK_REACTION
} LatticeLrgPickKind;

typedef struct
{
	gchar          *text;      /* the emoji, or :shortcode: */
	gchar          *name;
	LatticeSticker *sticker;   /* a picture from a pack, else NULL */
} LatticeLrgPick;

GPtrArray *
lattice_lrg_picks(
	LatticeApp        *app,
	const gchar       *room_id,
	LatticeLrgPickKind kind,
	const gchar       *query
);

gint
lattice_lrg_grid_move(
	LatticePickerAction action,
	gint                selected,
	gint                n,
	gint                columns,
	gint                rows
);

/* ── forms (lattice-lrg-form-model.c) ────────────────────────────────── */

typedef enum
{
	LATTICE_LRG_FORM_HEADING,
	LATTICE_LRG_FORM_TEXT,      /* a paragraph */
	LATTICE_LRG_FORM_SWITCH,
	LATTICE_LRG_FORM_CHOICE,    /* one of choices, and with typed anything */
	LATTICE_LRG_FORM_NUMBER,
	LATTICE_LRG_FORM_ENTRY,
	LATTICE_LRG_FORM_SECRET,    /* typed masked, never shown, never kept */
	LATTICE_LRG_FORM_LIST,      /* a line for each entry */
	LATTICE_LRG_FORM_ASK,       /* its choices are looked up when opened */
	LATTICE_LRG_FORM_BUTTON,
	LATTICE_LRG_FORM_ITEM,      /* a thing that opens: a device, a member */
	LATTICE_LRG_FORM_DRAWN      /* the form draws it itself, height tall */
} LatticeLrgFormRowKind;

typedef struct
{
	LatticeLrgFormRowKind  kind;
	gchar                 *section;
	gchar                 *id;
	gchar                 *title;
	gchar                 *detail;    /* NULL for none */
	gchar                 *value;
	gchar                 *mxc;       /* a picture for an item */
	GStrv                  choices;
	GStrv                  labels;    /* beside choices, or NULL */
	gdouble                min;
	gdouble                max;
	gdouble                step;
	gdouble                height;    /* of a drawn row */
	gboolean               typed;     /* a choice that may be typed, too */
	guint                  lines;     /* an entry of several lines, across the whole width */
	GStrv                  cells;     /* an item that is a row of a table: form->weights has the columns */
	gboolean               strong;    /* a paragraph that is what the page is about, not a word beside it */
	gboolean               mono;      /* its columns mean something: an error with a caret under the place */
	gboolean               draft;     /* an entry a button reads: what is typed is kept when it is left, not only on Return */
	gboolean               picks;     /* always chosen from the list: no step to the next one takes effect */
	gboolean               enabled;
	gboolean               protects;  /* loosening it is asked about */
	gboolean               danger;    /* a button that takes something away */
} LatticeLrgFormRow;

GPtrArray *
lattice_lrg_form_rows_new(void);

LatticeLrgFormRow *
lattice_lrg_form_add(
	GPtrArray             *rows,
	LatticeLrgFormRowKind  kind,
	const gchar           *section,
	const gchar           *id,
	const gchar           *title,
	const gchar           *detail
);

LatticeLrgFormRow *
lattice_lrg_form_row(
	GPtrArray             *rows,
	LatticeLrgFormRowKind  kind,
	const gchar           *section,
	const gchar           *id,
	const gchar           *title,
	const gchar           *detail,
	const gchar           *value
);

LatticeLrgFormRow *
lattice_lrg_form_find(
	GPtrArray   *rows,
	const gchar *id
);

gboolean
lattice_lrg_form_accepts(
	const LatticeLrgFormRow *row
);

GArray *
lattice_lrg_form_visible(
	GPtrArray   *rows,
	const gchar *section,
	const gchar *query
);

gint
lattice_lrg_form_step(
	GPtrArray *rows,
	GArray    *visible,
	gint       from,
	gint       count
);

gchar *
lattice_lrg_format_number(
	gdouble value,
	gdouble step
);

gchar *
lattice_lrg_form_nudge(
	const LatticeLrgFormRow *row,
	gint                     dir
);

gchar *
lattice_lrg_form_slide(
	const LatticeLrgFormRow *row,
	gdouble                  fraction
);

const gchar *
lattice_lrg_form_label(
	const LatticeLrgFormRow *row
);

gchar *
lattice_lrg_option_text(
	LatticeConfig             *config,
	const LatticeConfigOption *option
);

gboolean
lattice_lrg_option_write(
	LatticeConfig  *config,
	const gchar    *key,
	const gchar    *value,
	GError        **error
);

void
lattice_lrg_prefs_rows(
	GPtrArray     *rows,
	LatticeConfig *config,
	GListModel    *themes
);

void
lattice_lrg_scene_rows(
	GPtrArray    *rows,
	LatticeScene *scene,
	GHashTable   *changed
);

gchar *
lattice_lrg_scene_yaml(
	const gchar *name,
	const gchar *parent,
	GHashTable  *changed
);

gchar *
lattice_lrg_scene_nick(
	const gchar *name
);

/* ── the title bar (lattice-lrg-frame-model.c) ────────────────────────── */

typedef enum
{
	LATTICE_LRG_FRAME_MINIMIZE,
	LATTICE_LRG_FRAME_MAXIMIZE,
	LATTICE_LRG_FRAME_CLOSE
} LatticeLrgFrameButton;

typedef struct
{
	LatticeLrgFrameButton left[3];
	LatticeLrgFrameButton right[3];
	guint                 n_left;
	guint                 n_right;
} LatticeLrgFrameLayout;

void
lattice_lrg_frame_layout(
	const gchar           *layout,
	LatticeLrgFrameLayout *out
);

guint
lattice_lrg_frame_edge(
	gdouble x,
	gdouble y,
	gdouble width,
	gdouble height
);

G_END_DECLS

/* ── panes (lattice-lrg-pane-model.c) ────────────────────────────────── */

#define LATTICE_LRG_MAX_PANES       (6)
#define LATTICE_LRG_PANE_MIN_WIDTH  (300.0)
#define LATTICE_LRG_PANE_MIN_HEIGHT (260.0)

typedef struct
{
	gdouble x;
	gdouble y;
	gdouble width;
	gdouble height;
} LatticeLrgTile;

const gchar *
lattice_lrg_tiles_next(
	const gchar *layout
);

/* How the space is shared: what one column or row has of the sum. */
typedef struct
{
	gdouble columns[LATTICE_LRG_MAX_PANES];
	gdouble rows[LATTICE_LRG_MAX_PANES];
} LatticeLrgTileShares;

/* A divider: after column or row index of count. */
typedef struct
{
	gboolean column;
	guint    index;
	guint    count;
} LatticeLrgTileEdge;

/* The least a divider is wide for the pointer */
#define LATTICE_LRG_EDGE_MIN (8.0)

void
lattice_lrg_tile_shares_init(
	LatticeLrgTileShares *shares,
	const gchar          *layout
);

LatticeLrgTile
lattice_lrg_tiles_place(
	const gchar                *layout,
	const LatticeLrgTileShares *shares,
	guint                       n,
	guint                       i,
	gdouble                     width,
	gdouble                     height,
	gdouble                     gap
);

gboolean
lattice_lrg_tiles_edge_at(
	const gchar                *layout,
	const LatticeLrgTileShares *shares,
	guint                       n,
	gdouble                     width,
	gdouble                     height,
	gdouble                     gap,
	gdouble                     x,
	gdouble                     y,
	LatticeLrgTileEdge         *edge
);

void
lattice_lrg_tiles_move_edge(
	LatticeLrgTileShares     *shares,
	const LatticeLrgTileEdge *edge,
	gdouble                   length,
	gdouble                   gap,
	gdouble                   at,
	gdouble                   least
);

/* The room's panel beside the panes: its width, and what it leaves them */
#define LATTICE_LRG_INFO_MIN   (280.0f)
#define LATTICE_LRG_INFO_MAX   (360.0f)
#define LATTICE_LRG_INFO_LEAVE (420.0f)

gfloat
lattice_lrg_info_width(
	const gchar *layout,
	guint        panes,
	gfloat       width,
	gfloat       gap
);

/* A window narrower than this shows the room list or a room, not both */
#define LATTICE_LRG_NARROW (820)

/* What messages are written in without a size of the user's */
#define LATTICE_LRG_TEXT_SIZE (14.5f)

gfloat
lattice_lrg_font_size(
	const gchar *font
);

void
lattice_lrg_poll_answers_settle(
	GPtrArray *answers
);

/* ── rooms (lattice-lrg-room-model.c) ────────────────────────────────── */

/* The most members a page lists. */
#define LATTICE_LRG_MEMBERS_MAX (500)

/* What was typed into a room's moderation page and not applied yet. */
typedef struct
{
	gchar    *allow;      /* server names, with commas between */
	gchar    *deny;
	gchar    *spaces;     /* room ids */
	gchar    *version;
	gchar    *reason;
	gboolean  ip;
	gboolean  knock;
} LatticeLrgRoomDraft;

const gchar *
lattice_lrg_role_label(
	gint64 level
);

gboolean
lattice_lrg_join_rule_from_id(
	const gchar     *id,
	LatticeJoinRule *rule
);

gboolean
lattice_lrg_history_from_id(
	const gchar              *id,
	LatticeHistoryVisibility *value
);

void
lattice_lrg_room_settings_rows(
	GPtrArray                   *rows,
	LatticeRoom                 *room,
	LatticeNotificationSettings *notifications
);

void
lattice_lrg_room_people_rows(
	GPtrArray   *rows,
	LatticeRoom *room
);

void
lattice_lrg_member_rows(
	GPtrArray     *rows,
	LatticeRoom   *room,
	LatticeMember *member,
	const gchar   *own,
	gboolean       ignored,
	const gchar   *reason
);

void
lattice_lrg_room_moderation_rows(
	GPtrArray                 *rows,
	LatticeRoom               *room,
	const LatticeLrgRoomDraft *draft
);

LatticeLrgTile
lattice_lrg_call_place(
	guint    n,
	guint    index,
	gboolean strip,
	gdouble  width,
	gdouble  height,
	gdouble  gap
);

gboolean
lattice_lrg_frame_is_sound(
	gsize size,
	guint width,
	guint height,
	guint stride,
	guint most
);

guint
lattice_lrg_chess_square(
	gboolean flip,
	guint    row,
	guint    col
);

void
lattice_lrg_chess_place(
	gboolean  flip,
	guint     square,
	guint    *row,
	guint    *col
);

LatticeLrgTile
lattice_lrg_picture_cover(
	gdouble width,
	gdouble height,
	gdouble to_width,
	gdouble to_height
);

#endif /* LATTICE_LRG_MODELS_H */
