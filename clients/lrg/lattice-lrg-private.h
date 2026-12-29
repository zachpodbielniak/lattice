/* lattice-lrg-private.h - the libregnum frontend's shared state
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * clients/lrg/ is laid out like clients/gtk/:
 *
 *   lattice-lrg-backend.c     LatticeBackend: start, stop, rooms, signals
 *   lattice-lrg-script.c      headless runs driven by a script
 *   lattice-lrg-surface.c     the window, input and the frame loop; the only
 *                             file that knows there is a window, so 3D and VR
 *                             can present the same canvas elsewhere
 *   lattice-lrg-scene.c       the look: background, particles, glow, panels,
 *                             fonts, the theme handed to libregnum's widgets
 *   lattice-lrg-shaders.c     the backgrounds, as GLSL
 *   lattice-lrg-view.c        a widget made of functions, and text helpers
 *   lattice-lrg-shell.c       where the panels go; header and space rail
 *   lattice-lrg-sidebar.c     the room list
 *   lattice-lrg-timeline.c    messages
 *   lattice-lrg-composer.c    writing, replies, completion
 *   lattice-lrg-media.c       pictures as textures
 *   lattice-lrg-keys.c        key sequences, commands, the minibuffer
 *   lattice-lrg-dialog.c      questions, sign-in, the lock page
 *   lattice-lrg-accounts.c    accounts, notifications, the secret prompt
 *   *-model.c                 decisions without libregnum, tested everywhere
 *
 * Everything runs on the main thread; what blocks is liblattice's to do.
 */

#ifndef LATTICE_LRG_PRIVATE_H
#define LATTICE_LRG_PRIVATE_H

#include <lattice.h>
#include <libregnum.h>

#include "lattice-lrg-models.h"

/* 0.35.1: the text layout, the text area, the flow list, checked effects;
 * 0.35.2: a password entry that wipes the texts it held
 * 0.35.4: input methods and clipboard pictures
 * 0.36.1: joined scripts, tab width, copying pictures
 * 0.37.0: keys and characters in their order, input methods for a prompt
 * 0.37.1: the frame of the window, text by the clipboard's reader
 * 0.37.3: the window's application id
 * 0.38.1: a long word does not freeze the window */
#if LRG_CHECK_VERSION(0, 38, 1)
#else
#error "clients/lrg needs libregnum 0.38.1 or newer (LRG_DIR)"
#endif

G_BEGIN_DECLS

#define LATTICE_TYPE_LRG_BACKEND (lattice_lrg_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeLrgBackend, lattice_lrg_backend, LATTICE, LRG_BACKEND, LatticeBackend)

#define LRG_MIN_WIDTH  (640)
#define LRG_MIN_HEIGHT (420)

typedef enum
{
	LATTICE_LRG_DRAG_NOTHING,
	LATTICE_LRG_DRAG_SIDE,
	LATTICE_LRG_DRAG_DIVIDER,
	LATTICE_LRG_DRAG_ROOM
} LatticeLrgDrag;

typedef enum
{
	LRG_FACE_REGULAR,
	LRG_FACE_BOLD,
	LRG_FACE_MONO,
	LRG_N_FACES
} LrgFace;

/* The events particles answer; also the scene's section names. */
typedef enum
{
	LRG_BURST_AMBIENT,
	LRG_BURST_SEND,
	LRG_BURST_RECEIVE,
	LRG_BURST_REACT,
	LRG_BURST_MENTION,
	LRG_N_BURSTS
} LrgBurst;

typedef enum
{
	LRG_PAGE_NONE,
	LRG_PAGE_LOCK,
	LRG_PAGE_LOGIN,
	LRG_PAGE_PASSPHRASE,
	LRG_PAGE_CONFIRM,
	LRG_PAGE_TEXT,
	LRG_PAGE_PIN
} LrgPage;

/* ── a widget made of functions (lattice-lrg-view.c) ─────────────────── */

#define LATTICE_TYPE_LRG_VIEW (lattice_lrg_view_get_type ())
typedef struct _LatticeLrgPane LatticeLrgPane;

G_DECLARE_FINAL_TYPE(LatticeLrgView, lattice_lrg_view, LATTICE, LRG_VIEW, LrgContainer)

typedef struct
{
	/* the height wanted at @width; without it the view takes what it gets */
	gfloat   (*measure)(LatticeLrgView *view, gfloat width);
	/* places the children, in the view's own coordinates */
	void     (*layout)(LatticeLrgView *view, gfloat width, gfloat height);
	/* draws under the children; coordinates are the window's */
	void     (*paint)(LatticeLrgView *view, LrgPaintList *list, gfloat x, gfloat y, gfloat width, gfloat height);
	/* draws over the children */
	void     (*paint_over)(LatticeLrgView *view, LrgPaintList *list, gfloat x, gfloat y, gfloat width, gfloat height);
	gboolean (*step)(LatticeLrgView *view, gfloat delta);
	/* what the children left; TRUE when used */
	gboolean (*event)(LatticeLrgView *view, const LrgUIEvent *event);
} LatticeLrgViewFuncs;

/* A place a view drew that can be clicked. */
typedef struct
{
	gfloat x;
	gfloat y;
	gfloat width;
	gfloat height;
	gint   id;
	gchar *data;
} LatticeLrgHit;

struct _LatticeLrgView
{
	LrgContainer               parent_instance;

	LatticeLrgBackend         *lattice;    /* not owned */
	LatticeLrgPane            *pane;       /* whose it is, or NULL: the window's */
	const LatticeLrgViewFuncs *funcs;
	gpointer                   data;
	GDestroyNotify             destroy;
	GArray                    *hits;       /* LatticeLrgHit, made anew by each paint */
	gfloat                     pointer_x;
	gfloat                     pointer_y;
	gboolean                   inside;
	gint                       pressed;    /* id of the hit pressed, -1 none */
	gchar                     *pressed_data;   /* and which of those with that id */
	gfloat                     clip_top;   /* while painting something clipped: what of a hit counts */
	gfloat                     clip_bottom;
};

LatticeLrgView *
lattice_lrg_view_new(
	LatticeLrgBackend         *self,
	const LatticeLrgViewFuncs *funcs,
	gpointer                   data,
	GDestroyNotify             destroy
);

void
lattice_lrg_view_tip(
	LatticeLrgView *view,
	const gchar    *text
);

void
lattice_lrg_view_tip_at(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	const gchar    *text
);

gboolean
lattice_lrg_view_hit(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	gint            id,
	const gchar    *data
);

const LatticeLrgHit *
lattice_lrg_view_hit_at(
	LatticeLrgView *view,
	gfloat          x,
	gfloat          y
);

const LatticeLrgHit *
lattice_lrg_view_clicked(
	LatticeLrgView   *view,
	const LrgUIEvent *event
);

/* ── the backend ─────────────────────────────────────────────────────── */

/* What plays and what is recorded; lattice-lrg-voice.c's own. */
typedef struct _LatticeLrgVoice LatticeLrgVoice;

/* Signs libregnum has no icon for. */
typedef enum
{
	LATTICE_LRG_GLYPH_MICROPHONE,
	LATTICE_LRG_GLYPH_SMILE,
	LATTICE_LRG_GLYPH_STICKER,
	LATTICE_LRG_GLYPH_MICROPHONE_OFF,
	LATTICE_LRG_GLYPH_CAMERA,
	LATTICE_LRG_GLYPH_CAMERA_OFF,
	LATTICE_LRG_GLYPH_PHONE,
	LATTICE_LRG_GLYPH_HANG_UP,
	LATTICE_LRG_GLYPH_SCREEN
} LatticeLrgGlyph;

typedef struct _LatticeLrgForm LatticeLrgForm;
typedef struct _LatticeLrgDashboard LatticeLrgDashboard;
typedef struct _LatticeLrgInfo LatticeLrgInfo;

/* What a drawn row may give its clicks as ids, and up. */
#define LATTICE_LRG_FORM_HIT (100000000)

/* What a form is made of; closed may be NULL, and so may set and act. */
typedef struct
{
	const gchar *name;                                                  /* for scripts and tests */
	void       (*fill)(LatticeLrgForm *form);                           /* adds the rows */
	void       (*set)(LatticeLrgForm *form, const gchar *id, const gchar *value);
	void       (*act)(LatticeLrgForm *form, const gchar *id);           /* a button or an item */
	void       (*closed)(LatticeLrgForm *form);
	gboolean   (*may_close)(LatticeLrgForm *form);                      /* FALSE keeps it open, the lock aside */
	void       (*draw)(LatticeLrgView *view, LatticeLrgForm *form, const gchar *id, LrgPaintList *list, gfloat x, gfloat y,
	                   gfloat width);                                   /* a drawn row */
	gboolean     live;                                                  /* a slider gives every value on its way */
	gboolean   (*key)(LatticeLrgForm *form, const gchar *key);          /* before the form's own; TRUE when used */
	void       (*hit)(LatticeLrgForm *form, gint index);                 /* a click on LATTICE_LRG_FORM_HIT + index, of a drawn row */
	void       (*style)(LatticeLrgForm *form, const gchar *id, LrgTextLayout *layout);   /* colours an entry of several lines */
} LatticeLrgFormFuncs;

struct _LatticeLrgForm
{
	LatticeLrgBackend         *self;       /* a reference */
	const LatticeLrgFormFuncs *funcs;
	gpointer                   data;
	GDestroyNotify             destroy;
	guint                      refs;
	gboolean                   closed;     /* it is off the screen for good */
	GCancellable              *cancel;     /* cancelled with the last reference */

	gchar                     *title;
	gchar                     *note;       /* a line at the bottom */
	GPtrArray                 *rows;       /* LatticeLrgFormRow */
	LrgTextLayout             *lines;      /* of its entry of several lines */
	GPtrArray                 *layouts;    /* LrgTextLayout of each row's detail, or NULL */
	GPtrArray                 *sections;   /* id, title, id, title ... */
	gchar                     *section;
	GArray                    *visible;    /* indices into rows */
	GArray                    *weights;    /* gdouble: how wide each column of its table is, together 1 */
	gchar                     *selected;   /* a row's id */
	gboolean                   chosen;     /* some row was selected in what is shown: see refresh_visible() */
	gboolean                   reveal;     /* scroll to it */
	gboolean                   editing;    /* the entry lies over a row */
	gchar                     *editing_id; /* that row's id: what is typed goes there or nowhere */
	gboolean                   clear;      /* nothing dims what is behind */
	gboolean                   small;      /* no search */
	gchar                     *query;      /* what is searched for, while another form lies over it */
	gfloat                     scroll;
	gfloat                     nav_scroll; /* of the list of sections */
	guint                      nav_at;     /* the section that list was last scrolled to */
	gfloat                     nav_room;   /* and how high it was then */
	gchar                     *pressed_id; /* the row pressed while an entry was left: its value may have moved the rows */
	gint                       pressed_dir;    /* which part of it: -1 and 1 the arrows of a choice, 0 the row */
	gfloat                     pressed_x;
	gfloat                     pressed_y;
	gfloat                     width;
	gint                       sliding;    /* a slider being dragged: its place + 1 */
	gfloat                     slide_x;
	gfloat                     slide_width;
};

/* The home screen's own; lattice-lrg-dashboard.c's. */
struct _LatticeLrgDashboard
{
	LatticeLrgBackend *self;       /* not counted */
	GHashTable        *shown;      /* widgets that are told they are seen */
	GHashTable        *drawn;      /* the ones the last frame had */
	gchar             *cursor;     /* a widget's id */
	gboolean           editing;    /* cards can be dragged */
	gboolean           painted;    /* since the widgets were last told */
	gchar             *dragged;
};


/*
 * One conversation: a room, or a thread of one, with its own transcript,
 * composer and message cursor.  There is always at least one; an empty one
 * shows no room.
 */
struct _LatticeLrgPane
{
	LatticeLrgBackend         *self;           /* not counted */
	LatticeLrgView            *header;
	LatticeLrgView            *chat;           /* the conversation panel */
	LatticeLrgView            *home;           /* the dashboard, while no room is open */
	LatticeLrgView            *banner;         /* pins and live locations, under the header */
	LrgFlowList               *timeline_list;
	LatticeLrgView            *bar;            /* the composer with its bar */
	LrgTextArea               *entry;
	LatticeLrgView            *popup;          /* completion */
	LatticeLrgView            *call_view;      /* the call, in place of the transcript */
	LatticeLrgView            *call_strip;     /* a call going on here, or the user's elsewhere */
	LatticeCall               *call;           /* the room's; NULL without one */
	gboolean                   call_aside;     /* the transcript is wanted while in it */
	gboolean                   info_shown;     /* the room's panel was about it when its button was pressed */
	gchar                     *room_id;
	gchar                     *thread_root;
	LatticeTimelineModel      *timeline;
	gulong                     timeline_changed_id;
	LatticeChatController     *controller;
	GCancellable              *older_cancel;   /* a page being loaded to fill the view */
	guint                      older_before;   /* rows there were before it */
	guint                      older_empty;    /* pages in a row that brought none */
	gint64                     older_retry_at; /* when to try again after too many of them */
	guint                      unseen;
	gint64                     opened_at;      /* rows older than this do not fly in */
	gint64                     flown_to;       /* the newest message that flew in */
	gchar                     *reveal_id;
	LatticePinnedMessages     *pinned;
	guint                      pinned_index;   /* the pin the banner shows */
	guint                      banner_lines;
	gchar                     *cursor_id;      /* key of the selected message */
	GHashTable                *seen_reactions; /* event id -> count drawn */
	LatticeComposerCompletion *completion;
	GListModel                *matches;
	gint                       match;
	gboolean                   loading_draft;
	GHashTable                *members;        /* user id -> LatticeMember, see member_of() */
	GListModel                *members_from;   /* the list they are of */
	guint                      members_due;    /* it changed: read again soon */
};

struct _LatticeLrgBackend
{
	LatticeBackend             parent_instance;

	LatticeApp                *app;
	LatticeConfig             *config;

	/* surface */
	LrgCanvas                 *canvas;
	gboolean                   has_window;
	LrgClipboardReader        *clipboard;      /* NULL without a window */
	gboolean                   login_nobody;   /* nobody was signed in: see leave_sign_in() */
	gboolean                   quit;
	gboolean                   dirty;
	gboolean                   focused;
	gboolean                   hidden;         /* in the tray: nobody sees it */
	gfloat                     scale;          /* ui.zoom */
	gint                       width;          /* canvas units */
	gint                       height;
	gdouble                    clock;
	gfloat                     pointer_x;
	gfloat                     pointer_y;

	/* look */
	GListModel                *scenes;
	GFileMonitor              *scenes_watch;
	guint                      scenes_due;
	LatticeScene              *scene;
	LatticeScene              *scene_draft;    /* the scene editor's, shown instead */
	LatticeLrgPalette          palette;
	LatticeLrgEffects          effects;
	LrgTheme                  *theme;
	LrgPaintFont              *faces[LRG_N_FACES];
	GHashTable                *labels;         /* text drawn often, laid out once */
	gint                       background;     /* effect id, 0 none */
	LrgPaintList              *scene_list;
	LrgPaintRenderer          *scene_renderer;
	LrgPostProcessor          *post;
	LrgBloom                  *bloom;
	LrgParticleSystem         *particles[LRG_N_BURSTS];
	LrgParticleEmitter        *emitters[LRG_N_BURSTS];
	LrgParticleForce          *gravity[LRG_N_BURSTS];
	gfloat                     look_radius;
	gfloat                     look_gap;
	gfloat                     text_size;      /* of messages: ui.font's */

	/* what the pointer rests on */
	gchar                     *tip;
	gchar                     *tip_next;       /* this frame's */
	gfloat                     tip_x;
	gfloat                     tip_y;
	gfloat                     tip_height;
	gint64                     tip_since;
	gboolean                   tip_shown;      /* it is on the screen */

	LrgInputMethod            *input_method;   /* the window's, or NULL */
	gboolean                   method_in_prompt;
	gchar                     *preedit;        /* composed for the prompt, not entered yet */
	gchar                     *font_names;     /* the fonts that are loaded */
	/* the window's own title bar (lattice-lrg-frame.c) */
	LatticeLrgView            *frame_view;
	LatticeLrgFrameLayout      frame_layout;
	gboolean                   frame_bar;      /* there is one */
	gboolean                   frame_held;     /* pressed, and not moved yet */
	gint64                     frame_pressed_at;
	gfloat                     frame_x;
	gfloat                     frame_y;
	guint                      frame_edges;    /* the window's edge under the pointer */
	guint                      frame_buttons;  /* pressed on the frame, and nobody else's until they are up */
	gboolean                   close_asked;    /* its close button */

	gboolean                   side_at_top;    /* the room list shows its first row whole */

	/* what is dragged: the room list's edge, a divider, a room */
	LatticeLrgDrag             dragging;
	gfloat                     drag_from;      /* where on the edge it was taken */
	gfloat                     drag_width;     /* the room list's, until it is let go */
	gint64                     edge_pressed;   /* for a second press */
	LatticeLrgDrag             edge_kind;      /* on the same edge */
	guint                      edge_index;
	gboolean                   edge_moved;
	LatticeLrgTileShares       shares;
	gchar                     *shares_layout;  /* what they are for */
	guint                      shares_n;
	LatticeLrgTileEdge         edge;
	gchar                     *drag_room;      /* pressed; dragged once dragging says so */
	gchar                     *drag_name;
	gchar                     *drag_group;     /* where it would go, or NULL */
	LatticeLrgView            *drag_row;       /* the row that has the pointer; weak */
	gfloat                     drag_x;
	gfloat                     drag_y;
	gfloat                     rail_scroll;
	LatticeSpellChecker       *spell;          /* NULL until it is loaded, or without one */
	gboolean                   spell_tried;

	/* widgets */
	LatticeLrgView            *shell;
	LatticeLrgView            *rail;
	LatticeLrgView            *side;           /* the sidebar panel */
	LrgFlowList               *room_list;
	LatticeLrgView            *tiles;          /* the panes beside each other */
	LatticeLrgInfo            *info;           /* the room's panel at the right edge: lattice-lrg-info.c */
	LatticeLrgView            *info_view;
	LrgTextInput              *room_filter;
	LatticeLrgView            *video_view;     /* a video, over everything but questions */
	LatticeLrgView            *viewer_view;    /* a picture, over the panels */
	LatticeLrgView            *picker_view;    /* emoji and stickers */
	LrgTextInput              *picker_entry;
	LatticeLrgView            *form_view;      /* settings and other forms */
	LrgTextInput              *form_search;
	LrgTextInput              *form_editor;    /* over the row being edited */
	LrgTextArea               *form_area;      /* the same for one of several lines */
	GPtrArray                 *forms;          /* LatticeLrgForm, the one shown last */
	LatticeLrgView            *menu_view;      /* a message's menu, over the panels */
	LatticeLrgView            *minibuffer_view;
	LatticeLrgView            *veil;           /* behind a page */
	LatticeLrgView            *page_view;
	LrgPage                    page;

	/* rooms */
	LatticeRoomListModel      *rooms;
	LatticeLrgSidebarModel    *sidebar;
	gchar                     *pending_room;    /* opens once it is listed: lattice_lrg_wait_for_room() */
	gchar                     *pending_account; /* whose room that is, or NULL when it was not known */
	gint64                     pending_since;
	gboolean                   started;

	/* the open rooms: lattice-lrg-pane.c */
	GPtrArray                 *panes;          /* LatticeLrgPane, from the left */
	LatticeLrgDashboard       *dashboard;      /* what a pane without a room shows; made on first use */
	LatticeLrgPane            *pane;           /* the one with the focus; never NULL while there is a shell */

	/* composer */
	LatticeChatController     *unverified_for; /* whose send is being asked about */
	gchar                     *unverified_key; /* the sessions the question names */
	LatticeSticker            *unverified_sticker; /* what, when it is no text */

	/* keys */
	LatticeKeymap             *keymap;
	LatticeMinibuffer         *minibuffer;
	LatticeCommands           *commands;
	guint                      key_count;

	/* accounts */
	LatticeAccount            *account;
	LatticeSecurityCenter     *security;       /* the active account's */
	LatticeVerificationSession *asked;         /* a request that waits until nothing is in the way */
	LatticeTray               *tray;           /* only without a daemon */
	gchar                     *recovery_key;   /* shown once; wiped when it was saved */
	gchar                     *recovery_warning;  /* what its setup could not do (nullable) */
	GPtrArray                 *held_models;    /* each account and its held rooms (lattice-lrg-held.c) */
	GObject                   *prompt;
	GObject                   *notifier;
	gpointer                   parked;         /* a sign-in page under the lock or a question */
	gboolean                   room_untold;    /* opened while locked: the account does not know */
	gboolean                   accounts_loaded;
	gboolean                   accounts_again; /* loading was cut short by the lock */
	gchar                     *login_address;  /* while the store is being unlocked */
	gchar                     *status;
	gint64                     status_until;

	/* calls */
	LatticeLrgView            *call_card;      /* somebody rings; or the lock over a call */
	LatticeCall               *incoming_call;
	LatticeCall               *active_call;    /* the one the user is in, as the panes know it */
	gchar                     *call_told;      /* the room a notification of a call is about */
	LatticeCall               *call_joining;   /* its join says how it went; not counted */
	gboolean                   call_end_told;  /* why the active call failed was said already */
	guint                      leaving;        /* calls being left while the window goes */
	gboolean                   share_pending;  /* the desktop asks which screen */

	/* media */
	GHashTable                *films;          /* what each video is doing: lattice-lrg-video.c */
	gpointer                   theatre;        /* the one that is shown large, or NULL */
	GListModel                *players;        /* external ones, once they were looked for */
	gboolean                   painted;        /* a frame was drawn since the videos were looked at */
	GHashTable                *frames;         /* a call's or a video's newest pictures, as textures */
	GHashTable                *textures;       /* "mxc size" -> LatticeLrgTexture */
	GCancellable              *media_cancel;
	guint64                    texture_clock;
	LatticeLrgVoice           *voice;          /* made on first use */
	GPtrArray                 *pasted;         /* pictures from the clipboard, wiped at the end */
	guint                      cleanups;       /* workers writing private files */
	gchar                     *ending_poll;    /* the poll being asked about */
	GHashTable                *animations;     /* "mxc size" -> LatticeLrgAnimation */
	gint64                     frame_due;      /* a moving picture's next frame, 0 none */

	/* screenshots and scripted keys, headless only */
	gchar                     *shot_path;
	gint64                     shot_at;
	gchar                    **smoke_keys;
	guint                      smoke_next;
	gint64                     script_deadline;
	gchar                     *script_text;    /* being typed; may be a password */
	gsize                      script_offset;
	gint                       script_key;
	gint                       script_button;  /* 1 to press, 2 to let go, more: frames of a drag left */
	gboolean                   script_right;   /* the right one */
	gfloat                     script_x;
	gfloat                     script_y;
	gfloat                     script_to_x;    /* where a drag ends */
	gfloat                     script_to_y;
	gboolean                   script_drags;
	gfloat                     script_wheel;
	gboolean                   script_failed;
	GArray                    *script_frames;  /* gdouble: seconds each frame took */
};

/* ── colours and drawing (lattice-lrg-scene.c, lattice-lrg-view.c) ───── */

GrlColor
lattice_lrg_color(
	LatticeLrgRgb c,
	gdouble       alpha
);

void
lattice_lrg_look_init(
	LatticeLrgBackend *self
);

void
lattice_lrg_look_refresh(
	LatticeLrgBackend *self
);

void
lattice_lrg_look_load_scenes(
	LatticeLrgBackend *self
);

void
lattice_lrg_look_watch_scenes(
	LatticeLrgBackend *self
);

void
lattice_lrg_look_clear(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_scene_step(
	LatticeLrgBackend *self,
	gfloat             delta
);

void
lattice_lrg_scene_render(
	LatticeLrgBackend *self,
	gfloat             delta
);

void
lattice_lrg_burst(
	LatticeLrgBackend *self,
	LrgBurst           burst,
	gfloat             x,
	gfloat             y
);

void
lattice_lrg_paint_bursts(
	LatticeLrgBackend *self,
	LrgPaintList      *list
);

const gchar *
lattice_lrg_shader(
	const gchar *effect
);

void
lattice_lrg_paint_panel(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
);

void
lattice_lrg_paint_sheet(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
);

void
lattice_lrg_paint_selection(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height,
	gdouble            strength
);

gfloat
lattice_lrg_paint_label(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *text,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             size,
	LrgFace            face,
	const GrlColor    *color
);

gfloat
lattice_lrg_label_width(
	LatticeLrgBackend *self,
	const gchar       *text,
	gfloat             size,
	LrgFace            face
);

void
lattice_lrg_paint_avatar(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *id,
	const gchar       *name,
	const gchar       *mxc,
	gfloat             x,
	gfloat             y,
	gfloat             size
);

gfloat
lattice_lrg_paint_badge(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	guint              count,
	gboolean           highlight,
	gfloat             right,
	gfloat             middle
);

/* A sign of our own around a point; 1 is a tool button's size. */
void
lattice_lrg_paint_glyph(
	LrgPaintList    *list,
	LatticeLrgGlyph  glyph,
	gfloat           cx,
	gfloat           cy,
	gfloat           scale,
	const GrlColor  *color
);

gboolean
lattice_lrg_paint_tool(
	LatticeLrgView  *view,
	LrgPaintList    *list,
	LatticeLrgGlyph  glyph,
	gfloat           x,
	gfloat           y,
	gfloat           size,
	gint             id
);

gboolean
lattice_lrg_paint_button(
	LatticeLrgView *view,
	LrgPaintList   *list,
	LrgIcon         icon,
	const gchar    *label,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	gboolean        primary,
	gint            id
);

/* ── pictures (lattice-lrg-media.c) ──────────────────────────────────── */

GrlTexture *
lattice_lrg_media_get(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	guint              size
);

gboolean
lattice_lrg_media_has(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	guint              size
);

GrlTexture *
lattice_lrg_media_get_original(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	const gchar       *mime,
	gboolean          *failed
);

GrlTexture *
lattice_lrg_media_get_file(
	LatticeLrgBackend *self,
	const gchar       *path,
	guint              size
);

GrlTexture *
lattice_lrg_media_animate(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	guint              size,
	gboolean           play,
	gboolean          *moves
);

/* The height of a custom emoji in a line, and the size asked for. */
#define LATTICE_LRG_EMOTE_SIZE  (22.0f)
#define LATTICE_LRG_EMOTE_PIXELS (64)

GrlTexture *
lattice_lrg_media_blurhash(
	LatticeLrgBackend *self,
	const gchar       *hash
);

void
lattice_lrg_media_clear(
	LatticeLrgBackend *self
);

void
lattice_lrg_media_trim(
	LatticeLrgBackend *self
);

/* ── headless scripts (lattice-lrg-script.c) ─────────────────────────── */

void
lattice_lrg_script_start(
	LatticeLrgBackend *self
);

void
lattice_lrg_script_stop(
	LatticeLrgBackend *self
);

void
lattice_lrg_script_input(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
);

void
lattice_lrg_script_step(
	LatticeLrgBackend *self
);

void
lattice_lrg_script_frame(
	LatticeLrgBackend *self,
	gdouble            seconds
);

/* ── the parts ───────────────────────────────────────────────────────── */

gint
lattice_lrg_surface_run(
	LatticeLrgBackend *self
);

void
lattice_lrg_wake(
	LatticeLrgBackend *self
);

void
lattice_lrg_shell_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_shell_add_veil(
	LatticeLrgBackend *self
);

void
lattice_lrg_shell_relayout(
	LatticeLrgBackend *self
);

void
lattice_lrg_sidebar_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_sidebar_rebind(
	LatticeLrgBackend *self
);

void
lattice_lrg_sidebar_reveal(
	LatticeLrgBackend *self
);

void
lattice_lrg_timeline_build(
	LatticeLrgPane    *pane
);

void
lattice_lrg_timeline_rebind(
	LatticeLrgPane    *pane
);

gboolean
lattice_lrg_timeline_light(
	LatticeLrgPane    *pane,
	guint              position
);

void
lattice_lrg_timeline_fill(
	LatticeLrgPane *pane
);

void
lattice_lrg_timeline_seen(
	LatticeLrgPane    *pane
);

const gchar *
lattice_lrg_timeline_row_text(
	LatticeLrgView *view
);

void
lattice_lrg_timeline_forget_members(
	LatticeLrgPane *pane
);

void
lattice_lrg_timeline_redraw(
	LatticeLrgPane    *pane
);

/* ── polls, places, the banner (lattice-lrg-cards.c) ─────────────────── */

/* What a card's places are for; above a row's own. */
enum
{
	LATTICE_LRG_HIT_VOTE = 100,
	LATTICE_LRG_HIT_END_POLL,
	LATTICE_LRG_HIT_MAP,
	LATTICE_LRG_HIT_GEO,
	LATTICE_LRG_HIT_GAME,
	LATTICE_LRG_HIT_GAME_JOIN,
	LATTICE_LRG_HIT_GAME_DECLINE,
	LATTICE_LRG_HIT_FILM_PLAY,
	LATTICE_LRG_HIT_FILM_STOP,
	LATTICE_LRG_HIT_FILM_SEEK,
	LATTICE_LRG_HIT_FILM_VOLUME,
	LATTICE_LRG_HIT_FILM_QUALITY,
	LATTICE_LRG_HIT_FILM_LARGE,
	LATTICE_LRG_HIT_FILM_OUTSIDE,
	LATTICE_LRG_HIT_SOUND_OUTSIDE,
	LATTICE_LRG_HIT_SOUND_VOLUME
};

gfloat
lattice_lrg_card_height(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               width
);

void
lattice_lrg_card_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft
);

gboolean
lattice_lrg_card_clicked(
	LatticeLrgPane      *pane,
	LatticeTimelineItem *item,
	const LatticeLrgHit *hit
);

void
lattice_lrg_banner_build(
	LatticeLrgPane    *pane
);

void
lattice_lrg_banner_room_changed(
	LatticeLrgPane    *pane
);

void
lattice_lrg_show_threads(
	LatticeLrgBackend *self
);

/* ── files to send (lattice-lrg-attach.c) ────────────────────────────── */

guint
lattice_lrg_attach_count(
	LatticeLrgPane    *pane
);

gchar *
lattice_lrg_attach_describe(
	LatticeLrgPane    *pane,
	guint              index
);

void
lattice_lrg_attach_remove(
	LatticeLrgPane    *pane,
	guint              index
);

void
lattice_lrg_attach_path(
	LatticeLrgPane *pane,
	const gchar    *path
);

void
lattice_lrg_attach_bytes(
	LatticeLrgBackend *self,
	GBytes            *bytes,
	const gchar       *mime
);

void
lattice_lrg_attach_choose(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_attach_paste(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_attach_send(
	LatticeLrgPane *pane,
	const gchar    *text
);

void
lattice_lrg_attach_init(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_attach_is_busy(
	LatticeLrgBackend *self
);

void
lattice_lrg_attach_clear(
	LatticeLrgBackend *self
);

/* ── sound (lattice-lrg-voice.c) ─────────────────────────────────────── */

void
lattice_lrg_voice_toggle(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
);

gboolean
lattice_lrg_voice_seek(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gdouble              fraction
);

void
lattice_lrg_voice_record(
	LatticeLrgBackend *self,
	const gchar       *source
);

gboolean
lattice_lrg_voice_send(
	LatticeLrgPane *pane
);

/* The microphone closes when nothing on screen says that it is open; what was said is kept. */
void
lattice_lrg_voice_in_sight(
	LatticeLrgBackend *self
);

/* The same, for a pane that shows a call, or will: that of @room_id (nullable). */
void
lattice_lrg_voice_covered(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

gboolean
lattice_lrg_voice_is_recording(
	LatticeLrgPane *pane
);

void
lattice_lrg_voice_leave(
	LatticeLrgBackend *self
);

void
lattice_lrg_voice_clear(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_voice_is_busy(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_voice_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

gboolean
lattice_lrg_voice_bar_clicked(
	LatticeLrgBackend *self,
	gint               id
);

void
lattice_lrg_voice_paint_bar(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
);

void
lattice_lrg_voice_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft,
	gint                 play_hit,
	gint                 wave_hit
);

/* ── emoji and stickers (lattice-lrg-picker.c) ───────────────────────── */

void
lattice_lrg_picker_build(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_picker_is_open(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_picker(
	LatticeLrgBackend  *self,
	LatticeLrgPickKind  kind,
	const gchar        *event_id
);

void
lattice_lrg_close_picker(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_picker_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

/* ── forms (lattice-lrg-form.c) ──────────────────────────────────────── */

void
lattice_lrg_form_build(
	LatticeLrgBackend *self
);

LatticeLrgForm *
lattice_lrg_open_form(
	LatticeLrgBackend         *self,
	const LatticeLrgFormFuncs *funcs,
	const gchar               *title,
	gpointer                   data,
	GDestroyNotify             destroy
);

void
lattice_lrg_close_form(
	LatticeLrgForm *form
);

void
lattice_lrg_close_forms(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_form_is_open(
	LatticeLrgBackend *self
);

LatticeLrgForm *
lattice_lrg_form_top(
	LatticeLrgBackend *self
);

LatticeLrgForm *
lattice_lrg_form_ref(
	LatticeLrgForm *form
);

void
lattice_lrg_form_unref(
	LatticeLrgForm *form
);

void
lattice_lrg_form_section(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *title
);

void
lattice_lrg_form_update(
	LatticeLrgForm *form
);

void
lattice_lrg_form_select(
	LatticeLrgForm *form,
	const gchar    *id
);

void
lattice_lrg_form_update_later(
	LatticeLrgForm *form
);

void
lattice_lrg_form_edit(
	LatticeLrgForm *form,
	const gchar    *id
);

void
lattice_lrg_form_paint_cells(
	LatticeLrgForm *form,
	LrgPaintList   *list,
	GStrv           cells,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          size,
	guint           face,
	const GrlColor *color
);

void
lattice_lrg_form_say(
	LatticeLrgForm *form,
	const gchar    *text
);

void
lattice_lrg_form_choose(
	LatticeLrgForm      *form,
	const gchar         *id,
	const gchar * const *choices,
	const gchar * const *labels,
	gboolean             typed
);

gboolean
lattice_lrg_form_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

/* ── dragging ─────────────────────────────────────────────────────────── */

LatticeLrgTileShares *
lattice_lrg_pane_shares(
	LatticeLrgBackend *self,
	const gchar       *layout
);

void
lattice_lrg_set_side_width(
	LatticeLrgBackend *self,
	gint               width
);

void
lattice_lrg_drag_cancel(
	LatticeLrgBackend *self
);

void
lattice_lrg_sidebar_paint_dragged(
	LatticeLrgBackend *self,
	LrgPaintList      *list
);

void
lattice_lrg_open_space_menu(
	LatticeLrgBackend *self,
	const gchar       *space_id
);

void
lattice_lrg_media_copy(
	LatticeLrgBackend *self,
	const gchar       *mxc
);

void
lattice_lrg_play_outside(
	LatticeLrgBackend *self,
	const gchar       *mxc,
	const gchar       *name
);

/* ── spelling (lattice-lrg-spell.c) ───────────────────────────────────── */

void
lattice_lrg_spell_mark(
	LatticeLrgPane *pane
);

void
lattice_lrg_spell_offer(
	LatticeLrgBackend *self
);

/* ── the desktop's file chooser (lattice-lrg-choose.c) ────────────────── */

typedef enum
{
	LATTICE_LRG_CHOOSE_FILES,     /* any number of them */
	LATTICE_LRG_CHOOSE_PICTURE,
	LATTICE_LRG_CHOOSE_THEME,
	LATTICE_LRG_CHOOSE_SAVE       /* where to write one */
} LatticeLrgChoose;

/* @files (GFile) is NULL where there is no chooser. */
typedef void (*LatticeLrgChosen)(LatticeLrgBackend *self, GPtrArray *files, gpointer user_data);

void
lattice_lrg_choose(
	LatticeLrgBackend *self,
	LatticeLrgChoose   what,
	const gchar       *title,
	const gchar       *name,
	LatticeLrgChosen   chosen,
	gpointer           user_data,
	GDestroyNotify     destroy
);

void
lattice_lrg_choose_for(
	LatticeLrgForm   *form,
	const gchar      *id,
	LatticeLrgChoose  what,
	const gchar      *title,
	const gchar      *name
);

/* ── what else goes into a conversation (lattice-lrg-add.c) ───────────── */

void
lattice_lrg_open_add(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_new_poll(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_share_place(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_sticker_packs(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_send_later(
	LatticeLrgBackend *self
);

/* ── encryption (lattice-lrg-security.c) ─────────────────────────────── */

void
lattice_lrg_open_security(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_verification(
	LatticeLrgBackend          *self,
	LatticeVerificationSession *session
);

void
lattice_lrg_open_devices_of(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
);

void
lattice_lrg_open_qr_login(
	LatticeLrgBackend *self,
	LatticeQrLogin    *login
);

void
lattice_lrg_security_follow(
	LatticeLrgBackend *self
);

void
lattice_lrg_security_poll(
	LatticeLrgBackend *self
);

void
lattice_lrg_security_stop(
	LatticeLrgBackend *self
);

const gchar *
lattice_lrg_security_hint(
	LatticeLrgBackend *self
);

/* ── messages not sent by an earlier run (lattice-lrg-held.c) ────────── */

gchar *
lattice_lrg_held_hint(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_held(
	LatticeLrgBackend *self
);

void
lattice_lrg_held_start(
	LatticeLrgBackend *self
);

void
lattice_lrg_held_stop(
	LatticeLrgBackend *self
);

/* ── accounts (lattice-lrg-profile.c) ────────────────────────────────── */

void
lattice_lrg_open_accounts(
	LatticeLrgBackend *self
);

/* ── a room's pages (lattice-lrg-room.c) ─────────────────────────────── */

void
lattice_lrg_open_room_page(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *section
);

/* ── panes (lattice-lrg-pane.c) ──────────────────────────────────────── */

void
lattice_lrg_panes_init(
	LatticeLrgBackend *self
);

void
lattice_lrg_panes_finalize(
	LatticeLrgBackend *self
);

void
lattice_lrg_pane_clear(
	LatticeLrgPane *pane
);

LatticeLrgPane *
lattice_lrg_pane_with(
	LatticeLrgBackend     *self,
	LatticeChatController *controller
);

LatticeLrgPane *
lattice_lrg_pane_showing(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *thread_root
);

void
lattice_lrg_panes_foreach(
	LatticeLrgBackend *self,
	void             (*func)(LatticeLrgPane *pane)
);

void
lattice_lrg_pane_focus(
	LatticeLrgPane *pane
);

void
lattice_lrg_pane_close(
	LatticeLrgPane *pane
);

void
lattice_lrg_pane_close_later(
	LatticeLrgPane *pane
);

void
lattice_lrg_pane_leave(
	LatticeLrgPane *pane
);

void
lattice_lrg_shell_build_pane(
	LatticeLrgPane *pane
);

void
lattice_lrg_panes_follow(
	LatticeLrgBackend *self
);

void
lattice_lrg_panes_close_others(
	LatticeLrgBackend *self
);

void
lattice_lrg_panes_step(
	LatticeLrgBackend *self,
	gint               step
);

void
lattice_lrg_open_beside(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *layout
);

void
lattice_lrg_set_layout(
	LatticeLrgBackend *self,
	const gchar       *layout
);

void
lattice_lrg_tell_shown(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_room_list(
	LatticeLrgBackend           *self,
	const gchar                 *room_id,
	LatticeRoomSidebarEntryKind  kind
);

/* ── charts and the query pane ───────────────────────────────────────── */

gfloat
lattice_lrg_chart_height(
	LatticeWidgetData *data
);

void
lattice_lrg_paint_chart(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	LatticeWidgetData *data,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
);

/* a code by the camera: lattice-lrg-scan.c */
typedef void (*LatticeLrgScanned)(LatticeLrgForm *about, GBytes *payload);

gboolean
lattice_lrg_scan_is_available(void);

/* The camera closes, when it is open. */
void
lattice_lrg_scan_close(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_scan(
	LatticeLrgForm    *about,
	const gchar       *source,
	LatticeLrgScanned  scanned
);

/* video: lattice-lrg-video.c */
void
lattice_lrg_video_build(
	LatticeLrgBackend *self
);

gfloat
lattice_lrg_video_height(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               width
);

void
lattice_lrg_video_paint(
	LatticeLrgView      *view,
	LatticeTimelineItem *item,
	LrgPaintList        *list,
	gfloat               x,
	gfloat               y,
	gfloat               width,
	const GrlColor      *ink,
	const GrlColor      *soft
);

gboolean
lattice_lrg_video_clicked(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	const LatticeLrgHit *hit
);

void
lattice_lrg_video_load(
	gpointer film
);

void
lattice_lrg_video_pause(
	LatticeLrgBackend *self
);

/* As it pauses, and nothing that is still on its way begins. */
void
lattice_lrg_video_hush(
	LatticeLrgBackend *self
);

void
lattice_lrg_video_settle(
	LatticeLrgBackend *self
);

void
lattice_lrg_video_clear(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_video_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

gboolean
lattice_lrg_video_any(
	LatticeLrgBackend *self,
	const gchar       *what
);

gchar *
lattice_lrg_video_describe(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
);

gboolean
lattice_lrg_theatre_is_open(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_theatre(
	LatticeLrgBackend *self,
	gpointer           film
);

void
lattice_lrg_close_theatre(
	LatticeLrgBackend *self
);

/* games: lattice-lrg-game.c */
gfloat
lattice_lrg_game_height(
	LatticeGame *game,
	gfloat       width
);

void
lattice_lrg_game_paint(
	LatticeLrgView *view,
	LatticeGame    *game,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	const GrlColor *ink,
	const GrlColor *soft
);

gboolean
lattice_lrg_game_clicked(
	LatticeLrgPane *pane,
	LatticeGame    *game,
	gint            id
);

void
lattice_lrg_open_game(
	LatticeLrgBackend *self,
	LatticeGame       *game,
	const gchar       *room_id
);

void
lattice_lrg_open_new_game(
	LatticeLrgBackend *self
);

void
lattice_lrg_paint_ink_button(
	LatticeLrgView *view,
	LrgPaintList   *list,
	const gchar    *label,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height,
	const GrlColor *ink,
	gint            id
);

/* Whether the selected row is the first that can be. */
gboolean
lattice_lrg_form_is_first(
	LatticeLrgForm *form
);

void
lattice_lrg_hidden_changed(
	LatticeLrgBackend *self,
	gboolean           hidden
);

/* calls: lattice-lrg-call.c */
void
lattice_lrg_call_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_build_pane(
	LatticeLrgPane *pane
);

void
lattice_lrg_call_raise_card(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_stop(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_hidden_changed(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_follow(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_room_changed(
	LatticeLrgPane *pane
);

gboolean
lattice_lrg_call_is_shown(
	LatticeLrgPane *pane
);

gboolean
lattice_lrg_call_card_is_shown(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_return(
	LatticeLrgBackend *self
);

void
lattice_lrg_call_answer(
	LatticeLrgBackend *self,
	gboolean           accept
);

void
lattice_lrg_call_join(
	LatticeLrgBackend *self,
	LatticeCall       *call,
	LatticeCallIntent  intent,
	gboolean           accept
);

gchar *
lattice_lrg_call_describe(
	LatticeCall *call
);

gfloat
lattice_lrg_call_paint_header(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          right,
	gfloat          y,
	gint            voice_id,
	gint            video_id
);

gboolean
lattice_lrg_call_command(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *command,
	const gchar       *argument
);

/* An answer's query: put into the pane, not run. */
void
lattice_lrg_show_query(
	LatticeLrgBackend *self,
	const gchar       *query
);

void
lattice_lrg_open_media_picker(
	LatticeLrgBackend  *self,
	LatticeMediaPicker *picker
);

void
lattice_lrg_ai_connect(
	LatticeLrgBackend *self
);

/* The page with an answer goes, when there is one. */
void
lattice_lrg_ai_close(
	LatticeLrgBackend *self
);

void
lattice_lrg_ai_caption(
	LatticeLrgBackend *self
);

gchar *
lattice_lrg_attach_first_picture(
	LatticeLrgPane  *pane,
	gchar          **mime
);

void
lattice_lrg_media_adopt(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *key,
	GBytes            *bytes,
	guint              size
);

GrlTexture *
lattice_lrg_media_adopted(
	LatticeLrgBackend *self,
	const gchar       *key,
	gboolean           play
);

GrlTexture *
lattice_lrg_media_frame(
	LatticeLrgBackend *self,
	const gchar       *key,
	GBytes            *pixels,
	guint              width,
	guint              height,
	guint              stride
);

void
lattice_lrg_media_frames_clear(
	LatticeLrgBackend *self,
	const gchar       *prefix
);

void
lattice_lrg_media_forget(
	LatticeLrgBackend *self,
	const gchar       *prefix
);

void
lattice_lrg_open_query(
	LatticeLrgBackend *self,
	const gchar       *query
);

/* ── widgets (lattice-lrg-widget.c) ──────────────────────────────────── */

void
lattice_lrg_paint_widget(
	LatticeLrgView        *view,
	LrgPaintList          *list,
	LatticeWidgetInstance *widget,
	gfloat                 x,
	gfloat                 y,
	gfloat                 width,
	gfloat                 height,
	gint                   hit_id
);

LatticeWidgetAction *
lattice_lrg_widget_action_at(
	LatticeWidgetInstance *widget,
	guint                  index
);

void
lattice_lrg_widget_do(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeWidgetAction   *action
);

gboolean
lattice_lrg_widget_has_page(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
);

void
lattice_lrg_open_widget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
);

void
lattice_lrg_open_widget_settings(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget,
	const gchar           *room_id
);

void
lattice_lrg_open_widget_add(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

/* ── the room's panel (lattice-lrg-info.c) ───────────────────────────── */

void
lattice_lrg_info_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_info_clear(
	LatticeLrgBackend *self
);

void
lattice_lrg_info_wake(
	LatticeLrgInfo *info
);

void
lattice_lrg_info_follow(
	LatticeLrgBackend *self
);

void
lattice_lrg_info_toggle(
	LatticeLrgBackend *self
);

/* As lattice_lrg_info_toggle(), and what it is to be then. */
void
lattice_lrg_info_set_shown(
	LatticeLrgBackend *self,
	gboolean           shown
);

/* Whether it is there, and about @room_id. */
gboolean
lattice_lrg_info_shows(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

gboolean
lattice_lrg_info_is_shown(
	LatticeLrgBackend *self
);

gfloat
lattice_lrg_info_place(
	LatticeLrgBackend *self,
	gfloat             width
);

void
lattice_lrg_info_settle(
	LatticeLrgBackend *self
);

void
lattice_lrg_info_forget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
);

/* ── the dashboard (lattice-lrg-dashboard.c) ─────────────────────────── */

LatticeLrgView *
lattice_lrg_dashboard_view_new(
	LatticeLrgPane *pane
);

/* @widget is not seen any more by a page: who else shows it takes notice. */
void
lattice_lrg_dashboard_forget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
);

gboolean
lattice_lrg_dashboard_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

void
lattice_lrg_dashboard_settle(
	LatticeLrgBackend *self
);

void
lattice_lrg_dashboard_clear(
	LatticeLrgBackend *self
);

void
lattice_lrg_dashboard_next(
	LatticeLrgBackend *self
);

void
lattice_lrg_dashboard_edit(
	LatticeLrgBackend *self
);

void
lattice_lrg_dashboard_refresh(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_dashboard_menu(
	LatticeLrgBackend *self
);

/* ── finding and making rooms (lattice-lrg-find.c) ───────────────────── */

typedef enum
{
	LATTICE_LRG_NEW_ROOM,
	LATTICE_LRG_NEW_SPACE,
	LATTICE_LRG_NEW_CHAT
} LatticeLrgNew;

void
lattice_lrg_open_when_there(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

void
lattice_lrg_open_preview(
	LatticeLrgBackend *self,
	const gchar       *target
);

void
lattice_lrg_open_invitation(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

void
lattice_lrg_open_directory(
	LatticeLrgBackend *self,
	const gchar       *term
);

void
lattice_lrg_open_new(
	LatticeLrgBackend *self,
	LatticeLrgNew      kind
);

void
lattice_lrg_open_space(
	LatticeLrgBackend *self,
	const gchar       *space_id
);

/* ── the room list's menus (lattice-lrg-groups.c) ────────────────────── */

void
lattice_lrg_open_room_menu(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

void
lattice_lrg_open_group_menu(
	LatticeLrgBackend *self,
	const gchar       *group_id
);

void
lattice_lrg_open_groups(
	LatticeLrgBackend *self
);

/* ── notifications, export, plugins ──────────────────────────────────── */

void
lattice_lrg_open_notifications(
	LatticeLrgBackend *self,
	const gchar       *section
);

void
lattice_lrg_open_export(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *arguments
);

void
lattice_lrg_open_plugins(
	LatticeLrgBackend *self
);

/* ── settings (lattice-lrg-settings.c) ───────────────────────────────── */

void
lattice_lrg_open_preferences(
	LatticeLrgBackend *self,
	const gchar       *key
);

void
lattice_lrg_open_scene_editor(
	LatticeLrgBackend *self
);

void
lattice_lrg_change_setting(
	LatticeLrgForm *form,
	const gchar    *key,
	const gchar    *value
);

void
lattice_lrg_settings_watch(
	LatticeLrgBackend *self
);

/* ── the picture viewer (lattice-lrg-viewer.c) ───────────────────────── */

void
lattice_lrg_viewer_build(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_viewer_is_open(
	LatticeLrgBackend *self
);

void
lattice_lrg_view_picture(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	const gchar       *mime,
	const gchar       *title
);

void
lattice_lrg_view_message(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
);

void
lattice_lrg_close_viewer(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_viewer_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

/* ── one message (lattice-lrg-actions.c) ─────────────────────────────── */

LatticeTimelineItem *
lattice_lrg_cursor_item(
	LatticeLrgBackend *self
);

void
lattice_lrg_cursor_move(
	LatticeLrgBackend *self,
	gint               count
);

void
lattice_lrg_cursor_end(
	LatticeLrgBackend *self,
	gboolean           newest
);

void
lattice_lrg_cursor_clear(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_leave_thread(
	LatticeLrgBackend *self
);

void
lattice_lrg_message_action(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	const gchar         *action
);

void
lattice_lrg_actions_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_actions_register(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_menu_is_open(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_menu(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               x,
	gfloat               y
);

void
lattice_lrg_close_menu(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_menu_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

void
lattice_lrg_composer_build(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_room_changed(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_save_draft(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_keep_draft(
	LatticeLrgBackend     *self,
	LatticeChatController *controller,
	const gchar           *text
);

void
lattice_lrg_composer_look(
	LatticeLrgPane *pane
);

void
lattice_lrg_composer_settings(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_leave_mode(
	LatticeLrgPane *pane
);

void
lattice_lrg_composer_keep_written(
	LatticeLrgBackend     *self,
	LatticeChatController *controller,
	const gchar           *text
);

void
lattice_lrg_composer_begin_edit(
	LatticeLrgPane *pane,
	const gchar    *text
);

void
lattice_lrg_composer_drafts_loaded(
	LatticeLrgPane *pane
);

void
lattice_lrg_composer_mode_changed(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_send(
	LatticeLrgPane    *pane
);

void
lattice_lrg_composer_send_text(
	LatticeLrgPane    *pane
);

void
lattice_lrg_send_sticker(
	LatticeLrgPane    *pane,
	LatticeSticker    *sticker
);

void
lattice_lrg_composer_sent(
	LatticeLrgPane *pane
);

void
lattice_lrg_composer_ask_unverified(
	LatticeLrgPane    *pane,
	const gchar       *why
);

gboolean
lattice_lrg_composer_key(
	LatticeLrgPane    *pane,
	const gchar       *key
);

void
lattice_lrg_keys_init(
	LatticeLrgBackend *self
);

void
lattice_lrg_keys_refresh(
	LatticeLrgBackend *self
);

void
lattice_lrg_keys_clear(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_keys_feed(
	LatticeLrgBackend *self,
	const gchar       *key
);

gboolean
lattice_lrg_keys_typing(
	LatticeLrgBackend *self
);

void
lattice_lrg_open_page(
	LatticeLrgBackend *self,
	LrgPage            page
);

guint
lattice_lrg_dialog_n_fields(
	LatticeLrgBackend *self
);

const gchar *
lattice_lrg_dialog_get_text(
	LatticeLrgBackend *self
);

LrgTextArea *
lattice_lrg_dialog_get_reader(
	LatticeLrgBackend *self
);

guint
lattice_lrg_dialog_n_choices(
	LatticeLrgBackend *self
);

void
lattice_lrg_dialog_clear(
	LatticeLrgBackend *self
);

void
lattice_lrg_dialog_focus(
	LatticeLrgBackend *self
);

void
lattice_lrg_dialog_back(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_dialog_key(
	LatticeLrgBackend *self,
	const gchar       *key
);

void
lattice_lrg_close_page(
	LatticeLrgBackend *self
);

void
lattice_lrg_show_text(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text
);

typedef void (*LatticeLrgAnswer)(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
);

void
lattice_lrg_ask(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text,
	const gchar       *yes,
	LatticeLrgAnswer   answer,
	gpointer           user_data
);

/* The same as lattice_lrg_ask(), with what frees @user_data when it is not a yes. */
void
lattice_lrg_ask_text(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text,
	const gchar       *yes,
	LatticeLrgAnswer   answer,
	gpointer           user_data,
	GDestroyNotify     destroy
);

void
lattice_lrg_ask_full(
	LatticeLrgForm   *about,
	const gchar      *title,
	const gchar      *text,
	const gchar      *yes,
	LatticeLrgAnswer  answer,
	gpointer          user_data,
	GDestroyNotify    destroy
);

void
lattice_lrg_dialog_forms_closed(
	LatticeLrgBackend *self
);

gchar *
lattice_lrg_take_secret(
	LrgTextInput *field
);

void
lattice_lrg_ask_passphrase(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *detail,
	gboolean           create,
	GTask             *task
);

/* Whether something lies over the room: a page or a form. */
gboolean
lattice_lrg_is_covered(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_is_locked(
	LatticeLrgBackend *self
);

void
lattice_lrg_lock_changed(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_lock_gate(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
);

void
lattice_lrg_accounts_start(
	LatticeLrgBackend *self
);

/* ── the icon of a --standalone window (lattice-lrg-tray.c) ──────────── */

void
lattice_lrg_tray_start(
	LatticeLrgBackend *self
);

void
lattice_lrg_tray_stop(
	LatticeLrgBackend *self
);

gboolean
lattice_lrg_tray_close_hides(
	LatticeLrgBackend *self
);

void
lattice_lrg_hide(
	LatticeLrgBackend *self
);

/* The window in front, un-minimized; nothing without a window. */
void
lattice_lrg_raise(
	LatticeLrgBackend *self
);

/* Closes the sign-in page unless its user has begun to answer. */
void
lattice_lrg_leave_login(
	LatticeLrgBackend *self
);

LatticeAccount *
lattice_lrg_accounts_signed_in(
	LatticeLrgBackend *self
);

void
lattice_lrg_accounts_check(
	LatticeLrgBackend *self
);

void
lattice_lrg_accounts_stop(
	LatticeLrgBackend *self
);

void
lattice_lrg_set_status(
	LatticeLrgBackend *self,
	const gchar       *text
);

void
lattice_lrg_set_focused(
	LatticeLrgBackend *self,
	gboolean           focused
);

gboolean
lattice_lrg_shows_room(
	LatticeLrgPane    *pane,
	const gchar       *room_id
);

void
lattice_lrg_open_room(
	LatticeLrgBackend *self,
	const gchar       *room_id
);

void
lattice_lrg_wait_for_room(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *account_id
);

void
lattice_lrg_open_thread(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
);

void
lattice_lrg_reveal_event(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
);

void
lattice_lrg_open_uri(
	LatticeLrgBackend *self,
	const gchar       *uri
);

void
lattice_lrg_setup(
	LatticeLrgBackend *self,
	LatticeApp        *app
);

void
lattice_lrg_teardown(
	LatticeLrgBackend *self
);

void
lattice_lrg_finish(
	LatticeLrgBackend *self
);

/* ── the title bar (lattice-lrg-frame.c) ─────────────────────────────── */

void
lattice_lrg_frame_build(
	LatticeLrgBackend *self
);

void
lattice_lrg_frame_start(
	LatticeLrgBackend *self
);

void
lattice_lrg_frame_refresh(
	LatticeLrgBackend *self
);

gfloat
lattice_lrg_frame_height(
	LatticeLrgBackend *self
);

void
lattice_lrg_frame_input(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
);

G_END_DECLS

#endif /* LATTICE_LRG_PRIVATE_H */
