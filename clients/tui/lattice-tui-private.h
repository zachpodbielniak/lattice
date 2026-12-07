/* lattice-tui-private.h - state shared by the terminal frontend's files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The terminal frontend, split by what it draws:
 *
 *   lattice-tui-backend.c   the LatticeBackend, colours, the main loop,
 *                           keys and the mouse, status line, help
 *   lattice-tui-text.c      wide-character drawing and word wrapping of
 *                           styled text (wcwidth, cchar_t, waddnwstr)
 *   lattice-tui-rooms.c     the room list pane
 *   lattice-tui-timeline.c  the timeline pane: LatticeTimelineItem rows
 *                           laid out into styled lines, scrolling
 *   lattice-tui-composer.c  the composer line: editing, history,
 *                           completion, reply/edit banner, drafts
 *   lattice-tui-images.c    kitty / sixel detection (with a timeout) and
 *                           BlurHash placeholders drawn inline
 *
 * Presentation only: rooms, rows, runs, commands and completion come from
 * liblattice.
 */

#ifndef LATTICE_TUI_PRIVATE_H
#define LATTICE_TUI_PRIVATE_H

#define _XOPEN_SOURCE_EXTENDED 1

#include <lattice.h>
#include <ncurses.h>
#include <wchar.h>

G_BEGIN_DECLS

/* Colour pairs, one per role. */
enum
{
	PAIR_VIEW = 1,
	PAIR_SIDEBAR,
	PAIR_HEADER,
	PAIR_ACCENT,
	PAIR_DIM,
	PAIR_STATUS,
	PAIR_SUCCESS,
	PAIR_WARNING,
	PAIR_COMPOSER,
	PAIR_ERROR,
	PAIR_LINK,
	PAIR_CODE,
	PAIR_MENTION,
	PAIR_SIDEBAR_DIM,
	PAIR_SIDEBAR_SEL,
	PAIR_SIDEBAR_SEL_DIM,
	PAIR_BADGE,
	PAIR_BADGE_HIGHLIGHT,
	PAIR_SIDEBAR_ACCENT,
	PAIR_POPUP,
	PAIR_POPUP_SEL,
	PAIR_POPUP_DIM,
	PAIR_HUE_0,
	PAIR_HUE_LAST = PAIR_HUE_0 + LATTICE_TEXT_SENDER_HUES - 1,
	PAIR_COUNT
};

typedef enum
{
	TUI_MODE_NORMAL,  /* vi normal: keys are commands */
	TUI_MODE_INSERT,  /* typing into the composer (always, in emacs) */
	TUI_MODE_FILTER   /* typing into the room filter */
} TuiMode;

typedef enum
{
	TUI_GFX_NONE,
	TUI_GFX_KITTY,
	TUI_GFX_SIXEL
} TuiGfx;

/* A run of text in one style. */
typedef struct
{
	gchar  *text;
	attr_t  attr;
	gshort  pair;
} TuiSeg;

/* One screen line: segments drawn from a start column. */
typedef struct
{
	GPtrArray *segs;   /* TuiSeg */
	gint       indent;
	gboolean   center;
	/* an inline image placeholder starts on this line */
	gchar     *image_hash;
	guint      image_w;
	guint      image_h;
	gint       image_rows;
} TuiLine;

/* A placed image for the frame being drawn. */
typedef struct
{
	gint   y;
	gint   x;
	gint   cols;
	gint   rows;
	gchar *hash;
	guint  media_w;
	guint  media_h;
} TuiImage;

#define LATTICE_TYPE_TUI_BACKEND (lattice_tui_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE, TUI_BACKEND, LatticeBackend)

struct _LatticeTuiBackend
{
	LatticeBackend          parent_instance;

	LatticeApp             *app;
	GMainLoop              *loop;
	gchar                  *status;        /* transient status message */
	gboolean                help;
	gboolean                vi;            /* ui.tui.keymap */
	gboolean                mouse;
	TuiMode                 mode;
	guint                   redraw_id;
	gint                    rows;
	gint                    cols;

	/* rooms */
	LatticeRoomListModel   *rooms;
	gulong                  rooms_changed_id;
	gint                    room_sel;      /* index in the filtered list */
	gint                    room_top;      /* first room shown */
	GString                *filter;

	/* the open room */
	gchar                  *room_id;
	LatticeTimelineModel   *timeline;
	LatticeChatController  *controller;
	LatticeFollow          *follow;
	gulong                  timeline_changed_id;
	gint                    scroll;        /* lines above the bottom */
	gboolean                at_top;        /* the last frame showed the first line */
	LatticeTimeFormat       time_format;
	gboolean                show_receipts;

	/* composer */
	GString                *line;
	gsize                   cursor;        /* byte offset, on a character */
	GPtrArray              *history;
	gint                    history_pos;   /* -1: not browsing */
	gchar                  *history_saved;
	LatticeComposerCompletion *completion;
	GListModel             *completion_items;
	gint                    completion_active;

	/* graphics */
	TuiGfx                  gfx;
	GPtrArray              *images;        /* TuiImage for the frame */
	gboolean                images_shown;  /* graphics on screen to clear */
	gint                    room_rows_y;   /* first screen row of room entries */
};

/* lattice-tui-backend.c */
void
lattice_tui_queue_redraw(
	LatticeTuiBackend *self
);

void
lattice_tui_set_status(
	LatticeTuiBackend *self,
	const gchar       *text
);

void
lattice_tui_open_room(
	LatticeTuiBackend *self,
	const gchar       *room_id
);

/* lattice-tui-text.c */
TuiLine *
lattice_tui_line_new(
	gint indent
);

void
lattice_tui_line_free(
	gpointer line
);

void
lattice_tui_line_add(
	TuiLine     *line,
	const gchar *text,
	attr_t       attr,
	gshort       pair
);

gint
lattice_tui_text_width(
	const gchar *text
);

gint
lattice_tui_line_width(
	TuiLine *line
);

void
lattice_tui_draw_text(
	gint         y,
	gint         x,
	gint         max_cols,
	const gchar *text,
	attr_t       attr,
	gshort       pair
);

void
lattice_tui_draw_line(
	TuiLine *line,
	gint     y,
	gint     x,
	gint     width
);

void
lattice_tui_fill(
	gint   y,
	gint   x,
	gint   h,
	gint   w,
	gshort pair
);

gchar *
lattice_tui_ellipsize(
	const gchar *text,
	gint         max_cols
);

void
lattice_tui_wrap(
	GPtrArray  *out,
	GPtrArray  *segs,
	gint        width,
	gint        first_indent,
	gint        indent
);

/* lattice-tui-rooms.c */
void
lattice_tui_rooms_draw(
	LatticeTuiBackend *self,
	gint               width,
	gint               height
);

void
lattice_tui_rooms_move(
	LatticeTuiBackend *self,
	gint               delta
);

void
lattice_tui_rooms_open_selected(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_rooms_click(
	LatticeTuiBackend *self,
	gint               y
);

/* lattice-tui-timeline.c */
void
lattice_tui_timeline_draw(
	LatticeTuiBackend *self,
	gint               top,
	gint               x,
	gint               width,
	gint               height
);

void
lattice_tui_timeline_scroll(
	LatticeTuiBackend *self,
	gint               lines
);

void
lattice_tui_timeline_bottom(
	LatticeTuiBackend *self
);

/* lattice-tui-composer.c */
gint
lattice_tui_composer_draw(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               width
);

gint
lattice_tui_composer_height(
	LatticeTuiBackend *self
);

void
lattice_tui_completion_draw(
	LatticeTuiBackend *self,
	gint               bottom,
	gint               x,
	gint               width
);

gboolean
lattice_tui_composer_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
);

void
lattice_tui_composer_set_text(
	LatticeTuiBackend *self,
	const gchar       *text
);

void
lattice_tui_composer_save_draft(
	LatticeTuiBackend *self
);

void
lattice_tui_composer_load_draft(
	LatticeTuiBackend *self
);

void
lattice_tui_composer_update_completion(
	LatticeTuiBackend *self
);

/* lattice-tui-images.c */
TuiGfx
lattice_tui_gfx_detect(
	const gchar *setting
);

const gchar *
lattice_tui_gfx_name(
	TuiGfx gfx
);

void
lattice_tui_images_clear(
	LatticeTuiBackend *self
);

void
lattice_tui_images_flush(
	LatticeTuiBackend *self
);

G_END_DECLS

#endif /* LATTICE_TUI_PRIVATE_H */
