/* lattice-gtk-private.h - state shared by the GTK frontend's files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The GTK frontend is split by what it draws, the way the sibling
 * clients are:
 *
 *   lattice-gtk-backend.c   the LatticeBackend, theming, window,
 *                           preferences, shortcuts, screenshots
 *   lattice-gtk-sidebar.c   the room list (LatticeRoomListModel)
 *   lattice-gtk-sidebar-width.c  the room list's width, dragged by its
 *                           edge (ui.sidebar_width)
 *   lattice-gtk-chat.c      the conversation: header, transcript,
 *                           follow-the-bottom, the message menu
 *   lattice-gtk-timeline.c  one transcript row per LatticeTimelineItem
 *   lattice-gtk-markup.c    GLib only: library markup checked before a
 *                           label gets it (tests/test-gtk-markup.c)
 *   lattice-gtk-composer.c  the composer: completion, attachments,
 *                           emoji and stickers, reply/edit banner, drafts
 *   lattice-gtk-accounts.c  accounts: start-up loading, the notifier and
 *                           passphrase prompt, the account switcher,
 *                           profile and sign-out, account signals
 *   lattice-gtk-login.c     the sign-in dialog (homeserver, password,
 *                           SSO, OIDC)
 *   lattice-gtk-room-settings.c  room details, settings and members;
 *                           invitations
 *   lattice-gtk-directory.c the public room directory, create room,
 *                           direct chat and join dialogs
 *   lattice-gtk-prefs.c     the preferences dialog, built from the schema
 *   lattice-gtk-security.c  Security & Privacy, verification dialogs, the
 *                           recovery key, shields, the "verify this
 *                           session" banner, the unverified-send dialog
 *   lattice-gtk-media.c     thumbnails, avatars, the image viewer,
 *                           downloads and playback
 *   lattice-gtk-composer-emoji.c  custom emoji as pictures in the composer
 *   lattice-gtk-file-preview.c  a text file's contents in a dialog
 *   lattice-gtk-animation.c animated images: a GdkPaintable over the
 *                           library's frames, played only while on screen
 *   lattice-gtk-media-picker.c  a plugin's media picker (/gif-search): a
 *                           dialog, a tab per group, a grid of previews
 *   lattice-gtk-export.c    "Export chat…" (org, JSON, HTML) and its
 *                           plaintext question
 *   lattice-gtk-scan.c      scanning a verification QR code: an image
 *                           file, or the camera (GStreamer, GST=1)
 *   lattice-gtk-threads.c   the threads pane: a room's threads and one
 *                           thread view with its own composer
 *   lattice-gtk-held.c      messages an earlier run did not send: the
 *                           banner, and Send or Discard per room
 *   lattice-gtk-call.c      calls: header buttons, the call banner, the
 *                           in-call grid and controls, the incoming card
 *   lattice-gtk-query.c     search: jumping to a result, the query pane
 *   lattice-gtk-wheel.c     the mouse wheel: further and gliding in the
 *                           transcript and the room list (ui.scroll_speed)
 *
 * Presentation only: every decision comes from liblattice.
 */

#ifndef LATTICE_GTK_PRIVATE_H
#define LATTICE_GTK_PRIVATE_H

#include <adwaita.h>

/* an iOS app (IOS=1 in config.mk) */
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#define LATTICE_GTK_IOS (1)
#endif
#endif

/* what the phone asks for when its key opens lattice */
#ifdef LATTICE_GTK_IOS
#define LATTICE_GTK_PHONE_KEY "Face ID, Touch ID or your passcode"
#else
#define LATTICE_GTK_PHONE_KEY "your fingerprint or your phone's screen lock"
#endif
#include <lattice.h>
#include "lattice-gtk-markup.h"

G_BEGIN_DECLS

typedef struct _LatticeGtkShares LatticeGtkShares;
typedef struct _LatticeGtkBackground LatticeGtkBackground;

/* where a window can be behind another app and count as shown */
#ifdef __ANDROID__
#define LATTICE_GTK_ANDROID (1)
#else
#define LATTICE_GTK_ANDROID (0)
#endif

/* the tray is macOS's menu bar (lattice-gtk-menu-bar.m) */
#if defined(__APPLE__) && !defined(LATTICE_GTK_IOS)
#define LATTICE_GTK_MENU_BAR (1)
#else
#define LATTICE_GTK_MENU_BAR (0)
#endif

/* Transcript geometry, in pixels. */
#define LATTICE_GTK_AVATAR      (36)
#define LATTICE_GTK_MAX_PANES   (6)
#define LATTICE_GTK_GUTTER      (LATTICE_GTK_AVATAR + 12)
/* read receipts on the right of a row: avatar size, how many, the
 * column's width (three avatars and a "+N") */
#define LATTICE_GTK_RECEIPT_AVATAR  (16)
#define LATTICE_GTK_RECEIPT_AVATARS (3)
#define LATTICE_GTK_RECEIPT_COLUMN  (80)
/* the same in a narrow window: one avatar, or how many they are */
#define LATTICE_GTK_RECEIPT_AVATARS_NARROW (1)
#define LATTICE_GTK_RECEIPT_COLUMN_NARROW  (18)
/* the image viewer: the largest side an original is decoded at, and
 * how far it zooms in (times the image's own size) */
#define LATTICE_GTK_VIEWER_MAX_PX   (4096)
#define LATTICE_GTK_VIEWER_MAX_ZOOM (8.0)
#define LATTICE_GTK_ROW_MARGIN  (16)
/* a phone has no room to give away at the edges */
#define LATTICE_GTK_ROW_MARGIN_NARROW (8)
#define LATTICE_GTK_RUN_SPACING (14)
#define LATTICE_GTK_MSG_SPACING (3)

/* The largest a media placeholder is drawn. */
#define LATTICE_GTK_MEDIA_MAX_W (340)
/* the narrowest an image, a video or an audio card goes in a narrow pane
 * (lattice-gtk-size-bin.c): a video card in an own bubble has 140 px left
 * on the narrowest phone (344 px), with the receipts beside it */
#define LATTICE_GTK_MEDIA_MIN_W (120)
#define LATTICE_GTK_MEDIA_MAX_H (240)

typedef struct _LatticeGtkHeld LatticeGtkHeld;
#if defined(LATTICE_GTK_IOS) || defined(__ANDROID__)
typedef struct _LatticeGtkPush LatticeGtkPush;
#endif
typedef struct _LatticeGtkChat LatticeGtkChat;
typedef struct _LatticeGtkCallView LatticeGtkCallView;

#define LATTICE_TYPE_GTK_SIZE_BIN (lattice_gtk_size_bin_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkSizeBin, lattice_gtk_size_bin, LATTICE, GTK_SIZE_BIN, GtkWidget)

GtkWidget *
lattice_gtk_size_bin_new(
	GtkWidget *child,
	gint       min_width,
	gint       natural_width,
	gdouble    ratio
);

/* a dialog's content that scrolls when the screen is lower than it */
GtkWidget *
lattice_gtk_dialog_scroller_new(
	GtkWidget *child
);

/* libadwaita's own dialogs ask for 360 px: more than some phones have */
void
lattice_gtk_dialog_allow_narrow(
	AdwDialog *dialog
);

/* centred widgets side by side, on more lines when they do not fit */
GtkWidget *
lattice_gtk_wrap_row_new(
	gint spacing
);

void
lattice_gtk_size_bin_set_shape(
	LatticeGtkSizeBin *self,
	gint               min_width,
	gint               natural_width,
	gdouble            ratio
);

void
lattice_gtk_split_set_min_sidebar_width(
	AdwOverlaySplitView *split,
	gdouble              width
);

void
lattice_gtk_split_follow_text(
	AdwOverlaySplitView *split
);

GtkWidget *
lattice_gtk_squeeze_bin_new(
	GtkWidget *child
);

gboolean
lattice_gtk_size_bin_get_squeezed(
	LatticeGtkSizeBin *self
);

#define LATTICE_TYPE_GTK_BACKEND (lattice_gtk_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkBackend, lattice_gtk_backend, LATTICE, GTK_BACKEND, LatticeBackend)

struct _LatticeGtkBackend
{
	LatticeBackend       parent_instance;

	/* private dirs of pasted images (lattice-paste-*): kept until the
	 * frontend closes, so no pane closing under a send can wipe a file
	 * its upload (or a retry) still reads; wiped at teardown, and main()
	 * flushes the I/O thread before exiting */
	GPtrArray           *pasted_dirs;
	LatticeGtkShares    *shares;           /* what other apps shared (lattice-gtk-share.c) */
	LatticeGtkBackground *background;      /* Android: off the screen (lattice-gtk-background.c) */

	LatticeApp          *app;          /* borrowed for the duration of run() */
	AdwApplication      *adw_app;
	gulong               touch_windows_id;  /* each new window takes fingers (lattice-gtk-touch.c) */
	GtkWidget           *window;
	/* the tray and the window's life (lattice-gtk-tray.c) */
	LatticeInstance     *instance;     /* this store is ours until the process ends */
	LatticeTray         *tray;         /* NULL without a session bus */
	guint                app_name_id;  /* org.lattice.Client, for notification clicks */
	gboolean             default_store; /* the user's default store: only it takes app_name_id */
	gboolean             call_noted;   /* a notification about a call is out */
	gboolean             quitting;     /* closing the window quits, whatever the option says */
	gboolean             closing;      /* the window is going: do not touch it */
	AdwToastOverlay     *toasts;
	AdwOverlaySplitView *split;
	/* keys and the minibuffer (lattice-gtk-keys.c) */
	LatticeKeymap       *keymap;
	GtkWidget           *query_status;  /* weak: the open query pane's status line */
	LatticeMinibuffer   *minibuffer;
	LatticeCommands     *commands;
	GtkWidget           *mb_root;
	GtkWidget           *mb_list;
	GtkWidget           *mb_note;
	GtkWidget           *mb_actions;
	GtkWidget           *mb_status;
	GtkWidget           *mb_hints;
	GtkWidget           *mb_buttons;          /* the touch layout's Cancel, Paste and OK, or NULL */
	GtkWidget           *mb_keys;             /* there: what has the focus, for the keyboard, while a prompt is typed in */
	GtkWidget           *mb_scroller;         /* there: around the matches, for a finger to scroll */
	gchar               *mb_typed;            /* there: what the matches in it are for */
	GtkWidget           *mb_before;           /* weak: what had it before the prompt */
	gboolean             mb_prompting;        /* a prompt was open when it was last drawn */
	GHashTable          *mb_pictures;   /* image -> its widget: a prompt's thumbnails, kept while it is open */
	gulong               mb_changed_id;
	GtkCssProvider      *structure_css;
	GtkCssProvider      *palette_css;
	GtkCssProvider      *user_css;

	/* accounts */
	GtkWidget           *account_button;
	GtkWidget           *account_popover;  /* weak */
	GObject             *notifier;         /* LatticeNotifier */
	GObject             *prompt;           /* LatticeSecretPrompt */
#if defined(LATTICE_GTK_IOS) || defined(__ANDROID__)
	LatticeGtkPush      *push;             /* lattice-gtk-push.c */
#endif
	LatticeSystemKey    *system_key;       /* Android's or iOS's; NULL elsewhere */
	gboolean             accounts_loading; /* the accounts are being read and unlocked */
	gboolean             sign_in_again;    /* its key was lost: once the accounts are listed */
	LatticeAccount      *watched;          /* the active account we follow */
	gchar               *pending_room;     /* select when it appears (room-joined) */
	AdwDialog           *login;            /* weak: the open sign-in dialog */

	/* sidebar */
	GtkWidget           *sidebar_title;
	GtkWidget           *sync_bar;         /* first-sync progress, under the header */
	GtkWidget           *room_stack;
	GtkWidget           *room_empty;       /* its page without rooms */
	GtkWidget           *room_search;
	GtkListView         *room_view;
	GListModel                *room_sections;   /* the rooms as a GtkSectionModel (group headers) */
	GPtrArray                 *panes;           /* LatticeGtkChat: the tiled panes, self->chat focused (lattice-gtk-tiles.c) */
	GtkWidget                 *tiles;           /* AdwBin: the conversation area */
	guint                      equalize_id;     /* idle sharing the splits evenly */
	gint                       zoom;            /* ui.zoom, percent (lattice-gtk-zoom.c) */
	gint                       base_dpi;        /* the desktop's gtk-xft-dpi, before the zoom */
	GtkCssProvider            *zoom_css;        /* icon sizes at the zoom */
	AdwToast                  *zoom_toast;      /* "Zoom 120 %" while it shows (nullable) */
	GtkWidget                 *sidebar_handle;  /* the room list's edge, to drag (lattice-gtk-sidebar-width.c) */
	gint                       sidebar_drag_width; /* where the drag is, sp */
	gboolean                   sidebar_dragged; /* the pointer moved: a drag, not a click */
	GPtrArray                 *group_headers;   /* GtkListHeader: the bound group headers, refilled on change */
	GtkWidget                 *group_footer;    /* collapsed groups after the last shown one */
	gulong                     groups_changed_id; /* LatticeRoomListModel::groups-changed */
	gboolean                   rooms_at_top;    /* the list shows its top: rooms arriving keep it there */
	gint64                     rooms_user_time; /* monotonic: the user's last scroll, key or pick in the list */
	guint                      rooms_arrived;   /* ticks until rooms that arrived at the top are laid out */
	guint                      rooms_picked;    /* ticks until the list is at a room that was picked further down */
	gdouble                    rooms_strayed;   /* how far from its top arriving rooms ever took it (gui-smoke) */
	guint                      rooms_top_id;    /* idle putting the list back at its top */
	GtkSingleSelection  *room_selection;
	gulong               rooms_changed_id;
	LatticeRoomListModel *rooms;       /* the one room_selection wraps */

	/* conversation */
	LatticeGtkChat      *chat;
	struct _LatticeGtkThreads *threads;    /* the threads pane (lattice-gtk-threads.c) */
	struct _LatticeGtkRoomInfo *room_info; /* the room info pane (lattice-gtk-room-info.c) */
	struct _LatticeGtkAiPane   *ai_pane;   /* AI answers in the side pane (lattice-gtk-ai.c) */
	struct _LatticeGtkDashboard *dashboard; /* the home screen (lattice-gtk-dashboard.c) */
	gboolean             cursor_in_thread;  /* the normal state's keys act on the thread (l) */
	guint                key_count;         /* a count typed before a key in the normal state (5k) */

	/* end-to-end encryption and media */
	GtkWidget           *banner;           /* AdwBanner: verify this session */
	LatticeGtkHeld      *held;             /* messages not sent by an earlier run (lattice-gtk-held.c) */
	LatticeSecurityCenter *security;       /* the followed center, ref */
	GHashTable          *textures;         /* "mxc@WxH" -> GdkTexture */
	GHashTable          *animations;       /* "mxc@anim@WxH" -> LatticeGtkAnimation (lattice-gtk-animation.c) */
	guint64              animation_bytes;  /* decoded bytes the animation cache holds */
	GHashTable          *audio_sessions;   /* event id -> an audio file's state (lattice-gtk-audio.c) */
	GHashTable          *video_sessions;   /* "event id\nurl" -> a video link's state (lattice-gtk-video.c) */
	GListModel          *video_players;    /* LatticeExternalPlayer: found at start-up, off the UI thread */

	/* calls (lattice-gtk-call.c) */
	GtkWidget           *incoming;         /* GtkRevealer: the incoming-call card */
	GtkWidget           *incoming_avatar;
	GtkWidget           *incoming_title;
	GtkWidget           *incoming_detail;
	GtkWidget           *incoming_accept;
	LatticeCall         *incoming_call;    /* ref, while the card shows */
	LatticeCall         *active_call;      /* ref: the call we joined, followed */
	gboolean                phone_turns;     /* Android: the window's size is watched for a turned phone */
	/* the app lock (lattice-gtk-lock.c) */
	GtkWidget           *lock_stack;       /* "app" | "locked" */
	GtkWidget           *lock_page;
	GtkWidget           *lock_entry;
	GtkWidget           *lock_list;        /* around the entry */
	GtkWidget           *lock_system;      /* "Use fingerprint or screen lock" */
	GtkWidget           *lock_error;
	GtkWidget           *lock_unlock;
	GPtrArray           *lock_hidden;      /* GtkWindow refs: the other windows, hidden while locked */
	GPtrArray           *lock_keys;        /* recovery keys to show once unlocked (LockedKey, wiped on free) */
	guint                lock_sweep_id;    /* idle closing a dialog presented while locked */

	/* make gui-smoke (headless only) */
	gboolean             smoke;
	guint                screenshot_tries;  /* screenshot_tick() retries while nothing is drawn */
	GtkWidget           *screenshot_window; /* the window to capture instead of the main one, or NULL */
	gboolean             smoke_failed;
	gint64               smoke_deadline;
	gint64               smoke_ready_since; /* screenshot_tick()'s first wait for the call view, 0 before */
	GSourceFunc          smoke_settle_next;  /* the keys run's step once its search or query is done */
	gint64               smoke_settle_since; /* when that wait began */
	gint64               smoke_seen;       /* when the rooms appeared */
};

/*
 * The open conversation.  One per window; switching rooms rebinds it.
 */
struct _LatticeGtkChat
{
	LatticeGtkBackend         *backend;

	GtkWidget                 *root;            /* AdwToolbarView */
	GtkWidget                 *header;          /* AdwHeaderBar: window buttons only on the top corners */
	GtkWidget                 *pane_close;      /* close this pane (with two or more) */
	GtkWidget                 *stack;           /* "empty" | "room" */
	GtkWidget                 *welcome;
	GtkWidget                 *welcome_actions; /* "Sign in", "Try the offline demo": without an account */
	AdwWindowTitle            *title;
	GtkWidget                 *encrypted_icon;
	LatticeRoomListItem       *room_item;       /* ref: the open room's list item (shield) */
	gulong                     room_flags_id;
	GtkWidget                 *details_button;
	GtkWidget                 *invite_bar;      /* Accept / Decline */
	gchar                     *topic_line;      /* the header subtitle without typing */
	GtkWidget                 *sidebar_button;
	GtkWidget                 *overlay;         /* the scroller, the pill and popovers */
	GtkWidget                 *scroller;
	AdwClampScrollable        *clamp;
	GtkListView               *view;
	GtkWidget                 *pill;
	GtkWidget                 *pill_label;
	GtkWidget                 *msg_toolbar;     /* over the highlighted message (one per conversation) */
	GtkEventController        *toolbar_motion;
	LatticeTimelineItem       *toolbar_item;    /* ref: the message it acts on */
	GtkWidget                 *toolbar_row;     /* weak: the highlighted row */
	guint                      toolbar_hide_id;
	guint                      toolbar_menus;   /* its menus open: it stays */
	gboolean                   toolbar_hiding;   /* its buttons are being unmapped: they stay */

	gchar                     *room_id;
	LatticeTimelineModel      *timeline;        /* ref */
	LatticeChatController     *controller;      /* ref */
	LatticeFollow             *follow;
	gulong                     items_changed_id;
	gulong                     reply_notify_id;
	gulong                     edit_notify_id;
	gint64                     user_scroll_until; /* monotonic us */
	gboolean                   programmatic;
	/* older history (back-pagination) this chat asked for */
	GCancellable              *older_cancel;    /* the open room's; cancelled when it closes */
	GtkWidget                 *scheduled_button; /* "Scheduled (N)" beside Send; holds the list it follows */
	LatticeRoomListItem       *presence_item;    /* the open direct chat's row, followed for the header (ref) */
	gboolean                   older_loading;
	guint                      older_before;    /* items before the running page */
	guint                      older_empty;     /* pages in a row that added no row */

	/* how rows are drawn, read from the config when a room opens */
	gboolean                   compact;
	gboolean                   show_avatars;
	gboolean                   show_receipts;
	gboolean                   narrow;         /* the split view is collapsed: a phone */
	LatticeTimeFormat          time_format;

	/* the composer */
	GtkWidget                 *composer_clamp;
	gint                       pane_width;      /* the conversation's width (ui.chat_width 0 follows it) */
	GtkWidget  *composer_extra;   /* the poll, location and game buttons */
	GtkWidget  *composer_more;    /* GtkMenuButton that holds them in a narrow window */
	GtkWidget  *composer_attach;  /* with them there: these two, else in the row and the text's frame */
	GtkWidget  *composer_sticker;
	GtkWidget                 *banner_revealer;
	GtkWidget                 *banner_icon;
	GtkWidget                 *banner_label;
	GtkWidget                 *completion_revealer;
	GtkListBox                *completion_list;
	GListModel                *completion_items;
	gint                       completion_active;
	LatticeComposerCompletion *completion;
	GtkWidget                 *chips;
	GPtrArray                 *attachments;     /* ref: the open conversation's files (lattice-gtk-composer.c) */
	gchar                     *room_placeholder; /* "Message <room>": the placeholder without attachments */
	GtkTextView               *text;
	GtkTextBuffer             *buffer;          /* ref: outlives the window for the last draft */
	GObject                   *spelling;        /* SpellingTextBufferAdapter (LIBSPELLING), or NULL */
	gulong                     spelling_id;     /* changed::composer.spellcheck */
	gboolean                   composer_bound;
	gboolean                   restoring;       /* kept text is being put back, not typed */
	gboolean                   composing;       /* an input method has a word that is no text yet */
	gulong                     drafts_loaded_id; /* waiting for the drafts file, while bound */
	gboolean                   widgets_gone;    /* the window was destroyed */
	gboolean                   root_there;      /* root is not finalized yet: its handlers have the chat */
	gboolean                   freed;           /* lattice_gtk_chat_free() was called */
	GtkWidget                 *voice_button;    /* the microphone, or NULL (no GStreamer) */
	GtkWidget                 *placeholder;
	AdwDialog                 *sticker_dialog;  /* the open sticker picker, weak */
	LatticeSticker            *sticker_pending; /* waiting for "Send anyway" */
	gboolean                   suppress_completion;

	GtkWidget                 *menu;            /* the open message menu, weak */

	/* the normal state's message cursor and smooth scrolling (lattice-gtk-cursor.c) */
	gchar                     *cursor_id;       /* the selected message's event (or transaction) id */
	guint                      cursor_toolbar_id;
	guint                      jump_id;           /* a jump to a message coming to rest */
	guint                      smooth_tick_id;
	gdouble                    smooth_target;   /* where the glide is going */
	gdouble                    smooth_set;      /* what it set last (to see rows being measured) */
	gint64                     smooth_last;     /* the last frame's time */

	/* threads */
	gchar                     *thread_root;     /* this pane shows a thread, or NULL */
	GtkWidget                 *threads_button;  /* the main chat's "Threads" toggle */
	GtkWidget                 *info_button;     /* the main chat's "Room info" toggle */
	GtkWidget                 *home_stack;      /* the empty page: "welcome" | "home" */
	GtkWidget                 *home_bin;        /* AdwBin: the dashboard, when this pane holds it */

	/* polls and locations (lattice-gtk-poll.c) */
	GtkWidget                 *live_bar;        /* running live-location shares */
	GtkWidget                 *pinned_bar;      /* the pinned messages banner (not in threads) */
	GtkWidget                 *pinned_title;
	GtkWidget                 *pinned_text;
	GtkWidget                 *pinned_show;
	LatticePinnedMessages     *pinned;          /* ref: the open room's pins */
	gulong                     pinned_changed_id;
	guint                      pinned_index;    /* which pin the banner shows */

	/* calls (lattice-gtk-call.c; the main chat only) */
	LatticeCall               *call;            /* ref: the open room's call */
	LatticeGtkCallView        *call_view;       /* the "call" page */
	GtkWidget                 *call_voice_button;
	GtkWidget                 *call_video_button;
	GtkWidget                 *typing_revealer; /* "Alice is typing…" just above the composer */
	GtkWidget                 *typing_label;
	GtkWidget                 *call_banner;     /* GtkRevealer */
	GtkWidget                 *call_banner_label;
	GtkWidget                 *call_banner_detail;
	GtkWidget                 *call_banner_voice;
	GtkWidget                 *call_banner_video;
	GtkWidget                 *call_banner_return;
	GtkWidget                 *call_pip;        /* picture-in-picture: a button around a GtkPicture */
	GtkWidget                 *call_pip_picture;
};

/* lattice-gtk-files.c */
void
lattice_gtk_file_fetch_async(
	GFile               *file,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_gtk_file_fetch_finish(
	LatticeGtkBackend  *self,
	GAsyncResult       *result,
	GError            **error
);

void
lattice_gtk_file_deliver_async(
	GFile               *file,
	GBytes              *bytes,
	const gchar         *path,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_gtk_file_deliver_finish(
	GAsyncResult  *result,
	GError       **error
);

void
lattice_gtk_file_save_async(
	LatticeGtkBackend   *self,
	const gchar         *title,
	const gchar         *name,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GFile *
lattice_gtk_file_save_finish(
	GAsyncResult  *result,
	GError       **error
);

/* lattice-gtk-backend.c */
AdwToast *
lattice_gtk_toast_new(
	const gchar *text
);

void
lattice_gtk_toast(
	LatticeGtkBackend *self,
	const gchar       *text
);

void
lattice_gtk_group_set_title_plain(
	GtkWidget   *group,
	const gchar *text
);

void
lattice_gtk_group_set_description_plain(
	GtkWidget   *group,
	const gchar *text
);

void
lattice_gtk_status_page_set_description_plain(
	GtkWidget   *page,
	const gchar *text
);

void
lattice_gtk_show_preferences(
	LatticeGtkBackend *self
);

void
lattice_gtk_save_config(
	LatticeGtkBackend *self,
	const gchar       *done
);

/* lattice-gtk-prefs.c */
AdwDialog *
lattice_gtk_prefs_new(
	LatticeGtkBackend *self,
	const gchar       *page
);

/* lattice-gtk-notifications.c */
void
lattice_gtk_notifications_add_groups(
	LatticeGtkBackend  *self,
	AdwPreferencesPage *page
);

GtkWidget *
lattice_gtk_notifications_room_group_new(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

/* lattice-gtk-accounts.c */
void
lattice_gtk_accounts_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_accounts_load(
	LatticeGtkBackend *self
);

/* lattice-gtk-background.c */
void
lattice_gtk_background_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_background_follow(
	LatticeGtkBackend *self
);

void
lattice_gtk_background_teardown(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_background_is_running(
	LatticeGtkBackend *self
);

#ifdef __ANDROID__
gboolean
lattice_gtk_background_notify(
	const gchar  *id,
	const gchar  *title,
	const gchar  *body,
	const gchar  *account_id,
	const gchar  *room_id,
	gboolean      urgent,
	GError      **error
);

void
lattice_gtk_background_withdraw(
	const gchar *id
);
#endif

/* lattice-gtk-share.c */
void
lattice_gtk_share_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_share_follow(
	LatticeGtkBackend *self
);

void
lattice_gtk_share_take(
	LatticeGtkBackend   *self,
	const gchar         *target,
	const gchar         *subject,
	const gchar         *text,
	const gchar         *directory,
	const gchar * const *files
);

void
lattice_gtk_share_teardown(
	LatticeGtkBackend *self
);

void
lattice_gtk_share_smoke_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_composer_add_shared(
	LatticeGtkChat *chat,
	const gchar    *subject,
	const gchar    *text
);

const gchar *
lattice_gtk_composer_peek_text(
	LatticeGtkChat *chat
);

/* lattice-gtk-system-key.c */
LatticeSystemKey *
lattice_gtk_system_key_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_locked_out_show(
	LatticeGtkBackend *self,
	const GError      *error
);

/* lattice-gtk-accounts.c, once more */
void
lattice_gtk_accounts_stop(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_account_button_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_accounts_refresh(
	LatticeGtkBackend *self
);

void
lattice_gtk_accounts_avatar_failed(
	LatticeGtkBackend *self,
	GtkWidget         *avatar
);

void
lattice_gtk_accounts_smoke_face(
	LatticeGtkBackend *self
);

void
lattice_gtk_accounts_smoke_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_profile_dialog(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_window_in_front(
	GtkWidget *window
);

void
lattice_gtk_window_follow_surface(
	GtkWidget   *window,
	const gchar *signal,
	GCallback    callback,
	gpointer     user_data
);

void
lattice_gtk_window_follow_front(
	GtkWidget *window,
	GCallback  callback,
	gpointer   user_data
);

gboolean
lattice_gtk_window_in_use(
	LatticeGtkBackend *self
);

void
lattice_gtk_show_room(
	LatticeGtkBackend *self,
	const gchar       *account_id,
	const gchar       *room_id
);

gboolean
lattice_gtk_window_shows_room(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

/* lattice-gtk-login.c */
void
lattice_gtk_login_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_login_again(
	LatticeGtkBackend *self
);

void
lattice_gtk_login_autopilot(
	LatticeGtkBackend *self
);

/* lattice-gtk-room-settings.c */
/* Runs @show again once @room's details are there (a client of the daemon
 * may have to wait for them); FALSE when they are and it can go on. */
gboolean
lattice_gtk_room_wait(
	LatticeGtkBackend *self,
	LatticeRoom       *room,
	void             (*show)(LatticeGtkBackend *self, const gchar *room_id)
);

void
lattice_gtk_room_avatar_choose(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

void
lattice_gtk_room_settings_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

GtkWidget *
lattice_gtk_invite_bar_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_invite_bar_update(
	LatticeGtkChat *chat
);

/* lattice-gtk-export.c */
void
lattice_gtk_export_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

/* lattice-gtk-scan.c */
void
lattice_gtk_scan_file(
	LatticeGtkBackend *self,
	GObject           *target
);

gboolean
lattice_gtk_scan_camera_available(void);

void
lattice_gtk_scan_camera(
	LatticeGtkBackend *self,
	GObject           *target
);

void
lattice_gtk_scan_close(
	LatticeGtkBackend *self
);

/* lattice-gtk-security.c: a QR code as a paintable */
GdkPaintable *
lattice_gtk_qr_paintable_new(
	GBytes *modules,
	guint   width
);

/* lattice-gtk-account-admin.c */
void
lattice_gtk_qr_login_show(
	LatticeGtkBackend *self,
	LatticeQrLogin    *login
);

void
lattice_gtk_qr_login_scanned(
	LatticeGtkBackend *self,
	LatticeQrLogin    *login,
	GBytes            *payload
);

void
lattice_gtk_link_device_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_account_admin_show(
	LatticeGtkBackend *self
);

/* lattice-gtk-directory.c */
void
lattice_gtk_directory_show(
	LatticeGtkBackend *self,
	const gchar       *search
);

void
lattice_gtk_create_room_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_create_space_show(
	LatticeGtkBackend *self
);

/* lattice-gtk-push.c: notifications through Apple;
 * lattice-gtk-push-android.c: through UnifiedPush, the first two alone */
#if defined(LATTICE_GTK_IOS) || defined(__ANDROID__)
void
lattice_gtk_push_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_push_stop(
	LatticeGtkBackend *self
);
#endif

#ifdef LATTICE_GTK_IOS

void
lattice_gtk_push_accounts_loaded(
	LatticeGtkBackend *self
);

void
lattice_gtk_push_window_changed(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_push_active(
	LatticeGtkBackend *self,
	const gchar       *account_id
);

void
lattice_gtk_push_withdraw(
	LatticeGtkBackend *self,
	const gchar       *room_id
);
#endif

/* lattice-gtk-pushers.c: push gateways */
void
lattice_gtk_pushers_add_groups(
	LatticeGtkBackend *self,
	LatticeAccount    *account,
	GtkWidget         *page
);

/* lattice-gtk-plugins.c: the plugin consent UI */
GtkWidget *
lattice_gtk_plugins_group_new(
	LatticeGtkBackend *self
);

/* lattice-gtk-voice.c: voice messages */
GtkWidget *
lattice_gtk_voice_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

void
lattice_gtk_voice_composer_button(
	LatticeGtkChat *chat,
	GtkWidget      *outer,
	GtkWidget      *row
);

/* lattice-gtk-lock.c: the app lock */
gboolean
lattice_gtk_is_locked(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_lock_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *app
);

void
lattice_gtk_lock_show_page(
	LatticeGtkBackend *self
);

void
lattice_gtk_lock_ask_system(
	LatticeGtkBackend *self
);

void
lattice_gtk_lock_settings_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_lock_now(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_lock_defer_recovery_key(
	LatticeGtkBackend *self,
	gchar             *key,
	const gchar       *warning
);

void
lattice_gtk_lock_teardown(
	LatticeGtkBackend *self
);

void
lattice_gtk_start_dm_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_join_room_show(
	LatticeGtkBackend *self
);

/* lattice-gtk-sidebar.c */
GtkWidget *
lattice_gtk_sidebar_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_sidebar_update_empty(
	LatticeGtkBackend *self
);

void
lattice_gtk_sidebar_bind(
	LatticeGtkBackend *self
);

void
lattice_gtk_sidebar_move(
	LatticeGtkBackend *self,
	gint               delta
);

void
lattice_gtk_sidebar_focus_search(
	LatticeGtkBackend *self
);

GListModel *
lattice_gtk_room_sections_new(
	LatticeRoomListModel *rooms
);

GtkListItemFactory *
lattice_gtk_room_groups_header_factory(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_groups_refresh(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_groups_add_row_dnd(
	LatticeGtkBackend *self,
	GtkWidget         *row
);

gboolean
lattice_gtk_room_groups_drop(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *group_id
);

void
lattice_gtk_room_groups_fill_room_menu(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *room_id
);

gint
lattice_gtk_zoom_px(
	LatticeGtkBackend *self,
	gint               px
);

void
lattice_gtk_zoom_init(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_sidebar_width_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *content
);

void
lattice_gtk_sidebar_width_init(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_tiles_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_tiles_free(
	LatticeGtkBackend *self
);

void
lattice_gtk_tiles_relayout(
	LatticeGtkBackend *self
);

void
lattice_gtk_tiles_focus(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
);

LatticeGtkChat *
lattice_gtk_tiles_open(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	LatticeGtkChat    *after
);

void
lattice_gtk_tiles_close(
	LatticeGtkBackend *self,
	LatticeGtkChat    *chat
);

LatticeGtkChat *
lattice_gtk_tiles_find(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

void
lattice_gtk_tiles_close_all(
	LatticeGtkBackend *self
);

void
lattice_gtk_tiles_drop_gone(
	LatticeGtkBackend    *self,
	LatticeRoomListModel *rooms
);

/* lattice-gtk-keys.c: key sequences, M-x, the minibuffer */
GtkWidget *
lattice_gtk_keys_init(
	LatticeGtkBackend *self
);

void
lattice_gtk_keys_free(
	LatticeGtkBackend *self
);

gchar *
lattice_gtk_key_name(
	guint           keyval,
	GdkModifierType state
);

void
lattice_gtk_run_command(
	LatticeGtkBackend *self,
	const gchar       *command
);

gboolean
lattice_gtk_keys_feed_name(
	LatticeGtkBackend *self,
	const gchar       *key,
	gboolean           typing
);

void
lattice_gtk_tiles_foreach(
	LatticeGtkBackend *self,
	void             (*func)(LatticeGtkChat *chat)
);

void
lattice_gtk_sidebar_follow_open_room(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_follow_pane(
	LatticeGtkBackend *self
);

void
lattice_gtk_sidebar_user_scrolled(
	LatticeGtkBackend *self
);

void
lattice_gtk_sidebar_select_first(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_sidebar_select_room(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

/* lattice-gtk-moderation.c: previews, reports, ACLs, upgrades, ignoring */
void
lattice_gtk_report_show(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	const gchar       *user_id
);

void
lattice_gtk_ignore_user(
	LatticeGtkBackend *self,
	const gchar       *user_id,
	gboolean           ignore
);

GtkWidget *
lattice_gtk_ignored_group_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_preview_show(
	LatticeGtkBackend *self,
	const gchar       *target
);

GtkWidget *
lattice_gtk_tombstone_banner_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_tombstone_update(
	LatticeGtkChat *chat
);

void
lattice_gtk_invite_bar_preview(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_moderation_page_new(
	LatticeGtkBackend *self,
	LatticeRoom       *room
);

/* lattice-gtk-spaces.c: the spaces rail and the space browser */
GtkWidget *
lattice_gtk_spaces_rail_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_spaces_show_new(
	LatticeGtkBackend *self,
	const gchar       *space_id,
	gboolean           filled
);

void
lattice_gtk_spaces_fill_room_menu(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *room_id
);

GtkWidget *
lattice_gtk_spaces_mute_item(
	LatticeGtkBackend *self,
	const gchar       *id,
	gboolean           space
);

void
lattice_gtk_spaces_bind(
	LatticeGtkBackend *self
);

void
lattice_gtk_space_browser_show(
	LatticeGtkBackend *self,
	const gchar       *space_id
);

void
lattice_gtk_spaces_command(
	LatticeGtkBackend *self,
	const gchar       *argument
);

void
lattice_gtk_add_read_menu(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	gboolean           space
);

void
lattice_gtk_sidebar_update_status(
	LatticeGtkBackend *self
);

/* lattice-gtk-chat.c */
LatticeGtkChat *
lattice_gtk_chat_new(
	LatticeGtkBackend *self
);

LatticeGtkChat *
lattice_gtk_chat_new_thread(
	LatticeGtkBackend *self
);

void
lattice_gtk_chat_open_thread(
	LatticeGtkChat *chat,
	const gchar    *room_id,
	const gchar    *root_id
);

/* lattice-gtk-game.c */
GtkWidget *
lattice_gtk_game_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

void
lattice_gtk_game_dialog(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_game_screenshot(
	LatticeGtkChat *chat,
	const gchar    *kind
);

/* lattice-gtk-poll.c */
GtkWidget *
lattice_gtk_poll_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

GtkWidget *
lattice_gtk_location_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

GtkWidget *
lattice_gtk_pinned_bar_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_pinned_bar_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
);

AdwDialog *
lattice_gtk_pinned_list_show(
	LatticeGtkChat *chat
);

gchar *
lattice_gtk_pinned_describe(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_live_bar_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_live_bar_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
);

void
lattice_gtk_poll_dialog(
	LatticeGtkChat *chat
);

void
lattice_gtk_location_dialog(
	LatticeGtkChat *chat
);

void
lattice_gtk_poll_composer_buttons(
	LatticeGtkChat *chat,
	GtkWidget      *row
);
void
lattice_gtk_file_dialog_photos(
	GtkFileDialog *dialog,
	gboolean       videos
);

void
lattice_gtk_file_dialog_avatar(
	GtkFileDialog *dialog
);

gint
lattice_gtk_timeline_margin(
	LatticeGtkChat *chat
);

void
lattice_gtk_timeline_narrow_changed(
	LatticeGtkChat *chat
);
void
lattice_gtk_threads_set_narrow(
	LatticeGtkBackend *self,
	gboolean           narrow
);
void
lattice_gtk_chat_set_narrow(
	LatticeGtkChat *chat,
	gboolean        narrow
);
void
lattice_gtk_composer_set_narrow(
	LatticeGtkChat *chat,
	gboolean        narrow
);
void
lattice_gtk_revealer_hide_closed(
	GtkWidget *revealer
);

/* lattice-gtk-threads.c */
GtkWidget *
lattice_gtk_threads_wrap(
	LatticeGtkBackend *self,
	GtkWidget         *content
);

void
lattice_gtk_threads_free(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_room_changed(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

void
lattice_gtk_threads_open_list(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_toggle(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_show_list(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_close(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_open(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
);

LatticeGtkChat *
lattice_gtk_threads_get_pane(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_reset(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_screenshot(
	LatticeGtkBackend *self
);

void
lattice_gtk_chat_update_welcome(
	LatticeGtkChat *chat
);

GObject *
lattice_gtk_threads_get_split(
	LatticeGtkBackend *self
);

void
lattice_gtk_chat_free(
	LatticeGtkChat *chat
);

/*
 * LatticeGtkTarget:
 *
 * The conversation an action was started for: a dialog, a file chooser, a
 * recording, files on their way out.  Whatever answers it later acts on
 * @controller (one per account and room, or thread) and never on what a
 * pane shows by then; the pane itself may be gone.
 */
typedef struct
{
	LatticeGtkBackend     *backend;     /* ref */
	LatticeChatController *controller;  /* ref */
	GWeakRef               account;     /* LatticeAccount: signed in when it was started */
	gboolean               demo;        /* no account: the demo */
	guint                  order;       /* a file on its way in: which one it is; 0 otherwise */
} LatticeGtkTarget;

LatticeGtkTarget *
lattice_gtk_target_new(
	LatticeGtkChat *chat
);

LatticeGtkTarget *
lattice_gtk_target_copy(
	LatticeGtkTarget *target
);

void
lattice_gtk_target_free(
	LatticeGtkTarget *target
);

gboolean
lattice_gtk_target_check(
	LatticeGtkTarget *target
);

LatticeGtkChat *
lattice_gtk_target_get_pane(
	LatticeGtkTarget *target
);

void
lattice_gtk_target_toast(
	LatticeGtkTarget *target,
	const gchar      *text
);

LatticeGtkChat *
lattice_gtk_pane_showing(
	LatticeGtkBackend     *self,
	LatticeChatController *controller
);

void
lattice_gtk_chat_close_room(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_begin_edit(
	LatticeGtkChat *chat,
	const gchar    *text
);

void
lattice_gtk_chat_mark_seen(
	LatticeGtkChat *chat
);

void
lattice_gtk_mark_all_seen(
	LatticeGtkBackend *self
);

void
lattice_gtk_chat_open_room(
	LatticeGtkChat *chat,
	const gchar    *room_id
);

void
lattice_gtk_chat_reload(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_update_subtitle(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_scroll_to_bottom(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_leave_bottom(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_reader_scrolls(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_scroll_to_message(
	LatticeGtkChat *chat,
	guint           position
);

GtkWidget *
lattice_gtk_chat_popover_at(
	LatticeGtkChat *chat,
	GtkWidget      *anchor,
	gdouble         x,
	gdouble         y,
	GtkWidget      *child
);

void
lattice_gtk_message_toolbar_init(
	LatticeGtkChat *chat
);

void
lattice_gtk_message_toolbar_clear(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_hover_row(
	LatticeGtkChat *chat,
	GtkWidget      *row
);

void
lattice_gtk_chat_leave_row(
	LatticeGtkChat *chat,
	GtkWidget      *row
);

gchar *
lattice_gtk_message_toolbar_describe(
	LatticeGtkChat *chat
);

gchar *
lattice_gtk_message_menu_describe(
	GtkWidget *popover
);

gboolean
lattice_gtk_message_menu_activate(
	GtkWidget   *popover,
	const gchar *action
);

GtkWidget *
lattice_gtk_chat_show_menu(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *anchor,
	gdouble              x,
	gdouble              y
);

GtkWidget *
lattice_gtk_chat_show_touch_menu(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *anchor,
	gdouble              x,
	gdouble              y
);

GtkWidget *
lattice_gtk_chat_react_picker(
	LatticeGtkChat *chat,
	const gchar    *event_id,
	GtkWidget      *anchor,
	gdouble         x,
	gdouble         y
);

const gchar *
lattice_gtk_chat_member_avatar(
	LatticeGtkChat *chat,
	const gchar    *user_id
);

const gchar *
lattice_gtk_chat_member_name(
	LatticeGtkChat *chat,
	const gchar    *user_id
);

/* lattice-gtk-timeline.c */
GtkListItemFactory *
lattice_gtk_timeline_factory_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_retry_message(
	LatticeGtkChat *chat,
	const gchar    *txn_id
);

/* a factory's bind handler, run again when the bound item changes */
typedef void (*LatticeGtkRowRebind)(GtkSignalListItemFactory *factory, GObject *object, gpointer user_data);

void
lattice_gtk_row_follow(
	GtkListItem         *list_item,
	GtkWidget           *row,
	gpointer             item,
	LatticeGtkRowRebind  rebind,
	gpointer             data
);

void
lattice_gtk_row_unfollow(
	GtkWidget *row
);

void
lattice_gtk_timeline_set_tab_width(
	gint columns
);

GtkWidget *
lattice_gtk_markup_label(
	const gchar *markup,
	const gchar *plain
);

GtkWidget *
lattice_gtk_rich_text_new(
	LatticeRichText *rich
);

gboolean
lattice_gtk_markup_parses(
	const gchar *markup
);


/* lattice-gtk-security.c */
void
lattice_gtk_security_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_unlock_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_verification_show(
	LatticeGtkBackend          *self,
	LatticeVerificationSession *session
);

void
lattice_gtk_verify_member(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
);

void
lattice_gtk_recovery_key_show(
	LatticeGtkBackend *self,
	gchar             *key,
	const gchar       *warning
);

gchar *
lattice_gtk_recovery_key_take(
	AdwDialog  *dialog,
	gchar     **warning
);

/* ── lattice-gtk-held.c ─────────────────────────────────────────────── */

GtkWidget *
lattice_gtk_held_banner_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_held_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_held_stop(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_held_show(
	LatticeGtkBackend *self
);

void
lattice_gtk_held_screenshot(
	LatticeGtkBackend *self,
	const gchar       *what
);

void
lattice_gtk_shield_update(
	GtkWidget         *image,
	LatticeTrustLevel  level
);

void
lattice_gtk_security_follow(
	LatticeGtkBackend *self
);

void
lattice_gtk_security_banner_update(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_security_banner_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_unverified_confirm(
	LatticeGtkChat *chat,
	const gchar    *message,
	void          (*resend)(LatticeGtkChat *chat)
);

/* The same question about something that is not in the composer: @again runs
 * once with @data after "Send anyway", whatever pane is shown by then. */
void
lattice_gtk_unverified_ask(
	LatticeGtkTarget *target,
	const gchar      *message,
	void            (*again)(gpointer data),
	gpointer          data,
	GDestroyNotify    destroy
);

/* lattice-gtk-video.c */
void
lattice_gtk_video_init(
	LatticeGtkBackend *self
);

LatticeExternalPlayer *
lattice_gtk_video_player(
	LatticeGtkBackend  *self,
	GError            **error
);

GtkWidget *
lattice_gtk_video_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             encrypted
);

GtkWidget *
lattice_gtk_video_upload_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

gboolean
lattice_gtk_video_play_upload(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
);

void
lattice_gtk_video_clear(
	LatticeGtkBackend *self
);

void
lattice_gtk_video_pause_inline(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_video_play_first(
	LatticeGtkBackend *self,
	gboolean           upload
);

gchar *
lattice_gtk_video_describe_thumbnails(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_video_seek_first(
	LatticeGtkBackend *self,
	gdouble            seconds
);

gchar *
lattice_gtk_video_switch_quality(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_video_smoke_step(
	LatticeGtkBackend *self,
	const gchar       *step
);

gchar *
lattice_gtk_video_describe(
	LatticeGtkBackend *self
);

/* lattice-gtk-animation.c */
#define LATTICE_TYPE_GTK_ANIMATION (lattice_gtk_animation_get_type ())
G_DECLARE_FINAL_TYPE(LatticeGtkAnimation, lattice_gtk_animation, LATTICE, GTK_ANIMATION, GObject)

LatticeGtkAnimation *
lattice_gtk_animation_new(
	LatticeAnimation *animation
);

GdkTexture *
lattice_gtk_animation_get_current_texture(
	LatticeGtkAnimation *self
);

gboolean
lattice_gtk_animation_is_playing(
	LatticeGtkAnimation *self
);

gboolean
lattice_gtk_animation_is_animated(
	LatticeGtkAnimation *self
);

void
lattice_gtk_animation_watch(
	GtkWidget           *picture,
	LatticeGtkAnimation *animation,
	LatticeGifAutoplay   mode,
	GtkWidget           *badge_parent,
	const gchar         *what
);

gboolean
lattice_gtk_animation_watch_stop(
	GtkWidget *picture
);

/* lattice-gtk-media-picker.c */
AdwDialog *
lattice_gtk_media_picker_present(
	LatticeGtkBackend  *self,
	LatticeMediaPicker *picker
);

/* lattice-gtk-media.c */
LatticeGifAutoplay
lattice_gtk_media_gif_autoplay(
	LatticeGtkBackend *self
);

void
lattice_gtk_media_load_animated(
	LatticeGtkBackend  *self,
	GtkWidget          *picture,
	const gchar        *mxc,
	guint               w,
	guint               h,
	LatticeGifAutoplay  mode,
	GtkWidget          *badge_parent,
	const gchar        *what
);

void
lattice_gtk_media_load_message_picture(
	LatticeGtkBackend   *self,
	GtkWidget           *picture,
	LatticeTimelineItem *item,
	guint                w,
	guint                h,
	GtkLabel            *problem
);

void
lattice_gtk_media_load_picture(
	LatticeGtkBackend *self,
	GtkWidget         *picture,
	const gchar       *mxc,
	guint              w,
	guint              h
);

void
lattice_gtk_media_load_file_picture(
	GtkWidget   *picture,
	const gchar *path,
	guint        size
);

void
lattice_gtk_media_load_avatar(
	LatticeGtkBackend *self,
	GtkWidget         *avatar,
	const gchar       *mxc
);

/* A picture on its way into a widget; NONE once it is shown, or when none
 * was asked for. */
typedef enum
{
	LATTICE_GTK_LOAD_NONE,
	LATTICE_GTK_LOAD_RUNNING,
	LATTICE_GTK_LOAD_FAILED
} LatticeGtkLoadState;

LatticeGtkLoadState
lattice_gtk_media_get_load_state(
	GtkWidget *widget
);

gboolean
lattice_gtk_media_auto_ok(
	LatticeGtkBackend *self,
	guint64            size
);

void
lattice_gtk_media_copy_image(
	LatticeGtkBackend *self,
	const gchar       *mxc
);

void
lattice_gtk_media_copy_texture(
	LatticeGtkBackend *self,
	GdkTexture        *texture
);

void
lattice_gtk_media_load_original(
	LatticeGtkBackend *self,
	GtkWidget         *picture,
	const gchar       *mxc,
	gboolean           animate,
	void             (*done)(GtkWidget *picture, gpointer data),
	void             (*failed)(GtkWidget *picture, gboolean arrived, const gchar *why, gpointer data),
	gpointer           data
);

gboolean
lattice_gtk_media_can_animate(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

AdwDialog *
lattice_gtk_media_view(
	LatticeGtkBackend   *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
);

AdwDialog *
lattice_gtk_media_view_avatar(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *name
);

void
lattice_gtk_avatar_make_viewable(
	LatticeGtkBackend *self,
	GtkWidget         *avatar,
	const gchar       *mxc,
	const gchar       *name
);

/* gui-smoke: pops up the right-click menu */
void
lattice_gtk_viewer_open_menu(
	AdwDialog *dialog
);

void
lattice_gtk_viewer_copy(
	AdwDialog *dialog
);

gchar *
lattice_gtk_viewer_describe(
	AdwDialog *dialog
);

gdouble
lattice_gtk_viewer_scroll_factor(
	GdkScrollUnit unit,
	gdouble       dy
);

void
lattice_gtk_viewer_zoom(
	AdwDialog *dialog,
	gdouble    factor
);

gboolean
lattice_gtk_media_stream_failed(
	LatticeGtkBackend *self,
	GtkMediaStream    *stream,
	const gchar       *mxc,
	const gchar       *filename
);

void
lattice_gtk_media_save(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
);

void
lattice_gtk_media_save_mxc(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename
);

/* lattice-gtk-document.c: the pages of a PDF */
GtkWidget *
lattice_gtk_document_new(
	LatticeDocument *document
);

void
lattice_gtk_document_zoom(
	GtkWidget *widget,
	gdouble    factor
);

/* lattice-gtk-file-preview.c: reading a text file somebody sent */
void
lattice_gtk_file_preview_show_newest(
	LatticeGtkBackend *self,
	GListModel        *timeline
);

void
lattice_gtk_file_preview_show(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename,
	const gchar       *mimetype
);

void
lattice_gtk_media_save_clicked(
	LatticeGtkBackend *self,
	GtkWidget         *button
);

void
lattice_gtk_player_open_external(
	LatticeGtkBackend *self,
	GBytes            *bytes,
	const gchar       *filename
);

/* lattice-gtk-keys.c */
void
lattice_gtk_show_text(
	LatticeGtkBackend *self,
	const gchar       *title,
	const gchar       *text
);

/* lattice-gtk-wheel.c */
typedef void (*LatticeGtkWheelFunc)(gpointer user_data);

void
lattice_gtk_wheel_attach(
	LatticeGtkBackend  *self,
	GtkWidget          *scroller,
	LatticeGtkWheelFunc touched,
	gpointer            touched_data
);

void
lattice_gtk_wheel_stop(
	GtkWidget *scroller
);

gdouble
lattice_gtk_wheel_remaining(
	GtkWidget *scroller
);

/* lattice-gtk-cursor.c */
LatticeGtkChat *
lattice_gtk_cursor_pane(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_cursor_move(
	LatticeGtkBackend *self,
	gint               count
);

void
lattice_gtk_cursor_ends(
	LatticeGtkBackend *self,
	gboolean           newest
);

void
lattice_gtk_cursor_clear(
	LatticeGtkChat *chat
);

LatticeTimelineItem *
lattice_gtk_cursor_item(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_cursor_row(
	LatticeGtkChat *chat
);

void
lattice_gtk_cursor_refresh(
	LatticeGtkChat *chat
);

void
lattice_gtk_cursor_bind(
	LatticeGtkChat      *chat,
	GtkWidget           *row,
	LatticeTimelineItem *item
);

void
lattice_gtk_cursor_enter_thread(
	LatticeGtkBackend *self
);

void
lattice_gtk_cursor_leave_thread(
	LatticeGtkBackend *self
);

void
lattice_gtk_chat_smooth_scroll(
	LatticeGtkChat *chat,
	gdouble         pixels
);

gdouble
lattice_gtk_chat_smooth_remaining(
	LatticeGtkChat *chat
);

void
lattice_gtk_chat_smooth_stop(
	LatticeGtkChat *chat
);

LatticeGtkChat *
lattice_gtk_threads_get_chat(
	LatticeGtkBackend *self
);

void
lattice_gtk_message_action(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	const gchar         *action,
	GtkWidget           *anchor
);

/* lattice-gtk-audio.c */
GtkWidget *
lattice_gtk_audio_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

void
lattice_gtk_audio_clear(
	LatticeGtkBackend *self
);

void
lattice_gtk_audio_pause_inline(
	LatticeGtkBackend *self
);

gchar *
lattice_gtk_audio_smoke(
	LatticeGtkBackend *self,
	const gchar       *what
);

AdwDialog *
lattice_gtk_player_open(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename,
	gboolean           audio
);

void
lattice_gtk_player_play_stream(
	AdwDialog      *dialog,
	GtkMediaStream *stream
);

void
lattice_gtk_player_fullscreen(
	AdwDialog *dialog
);

gchar *
lattice_gtk_player_describe(
	AdwDialog *dialog
);

void
lattice_gtk_media_play(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
);

void
lattice_gtk_media_clear(
	LatticeGtkBackend *self
);

/* lattice-gtk-composer.c */
GtkWidget *
lattice_gtk_composer_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_add_drop_target(
	LatticeGtkChat *chat,
	GtkWidget      *widget
);

void
lattice_gtk_composer_attach_path(
	LatticeGtkChat *chat,
	const gchar    *path
);

void
lattice_gtk_keep_pasted_dir(
	LatticeGtkBackend *self,
	gchar             *dir
);

void
lattice_gtk_composer_take_image(
	LatticeGtkChat *chat,
	GBytes         *bytes
);

gboolean
lattice_gtk_composer_attach_texture(
	LatticeGtkChat  *chat,
	GdkTexture      *texture,
	GError         **error
);

/* lattice-gtk-composer-emoji.c: custom emoji as pictures while typing */
void
lattice_gtk_composer_emoji_update(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_emoji_stop(
	LatticeGtkChat *chat
);

gboolean
lattice_gtk_composer_emoji_delete(
	LatticeGtkChat *chat,
	gboolean        forward
);

void
lattice_gtk_composer_emoji_smoke(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_bind(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_unbind(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_focus(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_type(
	LatticeGtkChat *chat
);

/* make gui-smoke: what the completion list shows (lattice-gtk-composer.c) */
void
lattice_gtk_composer_completion_smoke(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_set_text(
	LatticeGtkChat *chat,
	const gchar    *text
);

/* the Scheduled button follows the active account's list */
void
lattice_gtk_composer_follow_scheduled(
	LatticeGtkChat *chat
);

gchar *
lattice_gtk_composer_get_text(
	LatticeGtkChat *chat
);

/* lattice-gtk-ai.c */
void
lattice_gtk_ai_connect(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_ai_smoke(
	LatticeGtkBackend *self
);

void
lattice_gtk_ai_describe_attachment(
	LatticeGtkChat *chat,
	const gchar    *path
);

GtkWidget *
lattice_gtk_ai_pane_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_ai_free(
	LatticeGtkBackend *self
);

void
lattice_gtk_threads_show_page(
	LatticeGtkBackend *self,
	const gchar       *name
);

void
lattice_gtk_threads_uncover(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_threads_showing(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_threads_page_showing(
	LatticeGtkBackend *self,
	const gchar       *name
);

void
lattice_gtk_ai_confirm_change(
	LatticeGtkBackend     *self,
	GtkWidget             *parent,
	LatticeAiConfirmation *confirmation,
	void                 (*done)(gboolean accepted, gpointer data),
	gpointer               data
);

void
lattice_gtk_composer_edit_externally(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_send(
	LatticeGtkChat *chat
);

gboolean
lattice_gtk_composer_cancel(
	LatticeGtkChat *chat
);

/* lattice-gtk-code.c: inline code and code blocks (ui.code_style) */
GtkWidget *
lattice_gtk_code_text(
	const gchar *markup,
	GListModel  *inline_code
);

GtkWidget *
lattice_gtk_code_block(
	const gchar *markup,
	const gchar *language
);

/* lattice-gtk-emote.c: custom emoji inline, image pack actions */
gboolean
lattice_gtk_emote_present(
	LatticeTimelineItem *item
);

GtkWidget *
lattice_gtk_emote_text(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
);

void
lattice_gtk_emote_set_preview(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	const gchar       *image,
	const gchar       *emoji,
	const gchar       *name
);

void
lattice_gtk_emote_set_reaction_preview(
	LatticeGtkChat  *chat,
	GtkWidget       *chip,
	LatticeReaction *reaction
);

void
lattice_gtk_emote_refresh_tip(
	GtkWidget *chip
);

void
lattice_gtk_emote_smoke_report(
	LatticeGtkBackend *self
);

GtkWidget *
lattice_gtk_emote_pack_header(
	LatticeGtkChat     *chat,
	LatticeStickerPack *pack
);

void
lattice_gtk_emote_sticker_command(
	LatticeGtkChat *chat,
	const gchar    *argument
);

void
lattice_gtk_sidebar_smoke_spaces(
	LatticeGtkBackend *self,
	GSourceFunc        next
);

/* lattice-gtk-room-addresses.c: a room's addresses in its settings */
void
lattice_gtk_room_addresses_add(
	LatticeGtkBackend  *self,
	LatticeRoom        *room,
	AdwPreferencesPage *page
);

void
lattice_gtk_room_addresses_smoke(
	LatticeGtkBackend *self,
	GSourceFunc        next
);

/* lattice-gtk-emoji.c, make gui-smoke */
void
lattice_gtk_emoji_chooser_smoke(
	GtkWidget *chooser,
	guint      n
);

void
lattice_gtk_emoji_smoke(
	LatticeGtkBackend *self,
	GSourceFunc        next
);

/* lattice-gtk-timeline.c, make gui-smoke */
void
lattice_gtk_timeline_smoke_media(
	LatticeGtkBackend *self
);

/* lattice-gtk-people.c: people to choose from under a field that names one */
GtkWidget *
lattice_gtk_people_new(
	LatticeGtkBackend *self,
	GtkWidget         *field,
	GListModel        *present,
	gboolean           many
);

void
lattice_gtk_people_smoke_start(
	LatticeGtkBackend *self,
	GSourceFunc        next
);

/* lattice-gtk-emoji.c: custom emoji beside the chooser; adding, removing */
void
lattice_gtk_emoji_dialog(
	LatticeGtkChat *chat
);

/* What a custom emoji chosen under an emoji chooser is for. */
typedef void (*LatticeGtkEmojiPicked)(LatticeGtkChat *chat, GtkWidget *chooser, LatticeSticker *emoji);

void
lattice_gtk_emoji_extend_chooser(
	LatticeGtkChat        *chat,
	GtkWidget             *chooser,
	LatticeGtkEmojiPicked  picked
);

/* lattice-gtk-stickers.c: the sticker picker, inside the window */
void
lattice_gtk_stickers_open(
	LatticeGtkChat *chat
);

void
lattice_gtk_stickers_close(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_stickers_thumbnail(
	LatticeGtkBackend *self,
	const gchar       *image,
	gint               size
);

void
lattice_gtk_stickers_send(
	LatticeGtkChat *chat,
	LatticeSticker *sticker
);

gboolean
lattice_gtk_stickers_feed_name(
	LatticeGtkChat *chat,
	const gchar    *key
);

gchar *
lattice_gtk_stickers_describe(
	LatticeGtkChat *chat
);

/* lattice-gtk-call.c */
void
lattice_gtk_call_join(
	LatticeGtkBackend *self,
	LatticeCall       *call,
	LatticeCallIntent  intent,
	gboolean           accept
);

void
lattice_gtk_call_header_buttons(
	LatticeGtkChat *chat,
	GtkWidget      *header
);

GtkWidget *
lattice_gtk_call_banner_new(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_call_view_new(
	LatticeGtkChat *chat
);

void
lattice_gtk_call_view_free(
	LatticeGtkChat *chat
);

void
lattice_gtk_call_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
);

void
lattice_gtk_call_update(
	LatticeGtkChat *chat
);

GtkWidget *
lattice_gtk_call_incoming_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_call_track(
	LatticeGtkBackend *self,
	LatticeCall       *call
);

void
lattice_gtk_call_stop(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_call_command(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *command,
	const gchar       *argument
);

void
lattice_gtk_call_report(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_call_smoke_ready(
	LatticeGtkBackend *self
);

void
lattice_gtk_call_screenshot(
	LatticeGtkBackend *self,
	const gchar       *what
);

/* lattice-gtk-query.c */
void
lattice_gtk_query_jump(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	gint64             ts_ms
);

void
lattice_gtk_query_open(
	LatticeGtkBackend *self,
	const gchar       *query
);

void
lattice_gtk_query_propose(
	LatticeGtkBackend *self,
	const gchar       *query
);

gboolean
lattice_gtk_query_running(
	LatticeGtkBackend *self
);

/* lattice-gtk-fit.c: does every dialog fit a phone (make gui-smoke) */
void
lattice_gtk_fit_smoke(
	LatticeGtkBackend *self
);

/* ── lattice-gtk-windows.c: the notification area, on Windows ─────────── */

#ifdef G_OS_WIN32
/* @title and @body beside the icon in the notification area; a click
 * activates @action of the application with @target (floating, or NULL). */
void
lattice_gtk_windows_notify(
	LatticeGtkBackend *self,
	const gchar       *id,
	const gchar       *title,
	const gchar       *body,
	const gchar       *action,
	GVariant          *target
);

/* Takes the notification away if it is still @id's. */
void
lattice_gtk_windows_withdraw(
	const gchar *id
);

/* @window, just presented, in front of other programs' windows too. */
void
lattice_gtk_windows_raise(
	GtkWidget *window
);

void
lattice_gtk_windows_stop(void);
#endif

G_END_DECLS


/* lattice-gtk-chart.c: charts of widget data */
void
lattice_gtk_chart_draw(
	GtkWidget         *widget,
	cairo_t           *cr,
	gint               width,
	gint               height,
	LatticeWidgetData *data
);

GtkWidget *
lattice_gtk_chart_new(
	LatticeWidgetData *data
);

/* lattice-gtk-widget-view.c: widget cards, settings, "Add widget" */
typedef enum
{
	LATTICE_GTK_WIDGET_PLACE_DASHBOARD,
	LATTICE_GTK_WIDGET_PLACE_SIDEBAR,
	LATTICE_GTK_WIDGET_PLACE_PAGE
} LatticeGtkWidgetPlace;

GtkWidget *
lattice_gtk_widget_card_new(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeGtkWidgetPlace  place,
	const gchar           *room_id
);

LatticeWidgetInstance *
lattice_gtk_widget_card_get_widget(
	GtkWidget *card
);

void
lattice_gtk_widget_activate(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeWidgetAction   *action
);

void
lattice_gtk_widget_settings_show(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget
);

void
lattice_gtk_widget_add_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

/* lattice-gtk-dashboard.c: the home screen */
typedef struct _LatticeGtkDashboard LatticeGtkDashboard;

void
lattice_gtk_dashboard_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_dashboard_attach(
	LatticeGtkBackend *self,
	GtkWidget         *bin
);
void
lattice_gtk_dashboard_set_narrow(
	LatticeGtkBackend *self,
	gboolean           narrow
);

void
lattice_gtk_dashboard_free(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_dashboard_key(
	LatticeGtkBackend *self,
	const gchar       *how
);

void
lattice_gtk_dashboard_refresh_all(
	LatticeGtkBackend *self
);

void
lattice_gtk_dashboard_toggle_edit(
	LatticeGtkBackend *self
);

void
lattice_gtk_dashboard_next(
	LatticeGtkBackend *self
);

void
lattice_gtk_show_home(
	LatticeGtkBackend *self
);

/* lattice-gtk-room-info.c: the room info sidebar */
typedef struct _LatticeGtkRoomInfo LatticeGtkRoomInfo;

GtkWidget *
lattice_gtk_room_info_new(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_info_room_changed(
	LatticeGtkBackend *self,
	const gchar       *room_id
);

void
lattice_gtk_room_info_free(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_info_activate(
	LatticeGtkBackend           *self,
	LatticeRoomSidebarEntryKind  kind
);

gint
lattice_gtk_room_info_entry_for_key(
	LatticeGtkBackend *self,
	const gchar       *key
);

/* lattice-gtk-threads.c: the end pane holds the room info too */
void
lattice_gtk_room_info_toggle(
	LatticeGtkBackend *self
);

void
lattice_gtk_room_info_show(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_room_info_showing(
	LatticeGtkBackend *self
);

void
lattice_gtk_player_pause_dialog(
	LatticeGtkBackend *self
);

void
lattice_gtk_voice_room_changed(
	LatticeGtkChat *chat
);

void
lattice_gtk_voice_stop_recording(
	LatticeGtkChat *chat
);

void
lattice_gtk_composer_save_draft(
	LatticeGtkChat *chat
);

/* lattice-gtk-tray.c: the window shown, hidden in the tray, quit */
gboolean
lattice_gtk_window_is_shown(
	LatticeGtkBackend *self
);

void
lattice_gtk_window_show(
	LatticeGtkBackend *self,
	const gchar       *token
);

void
lattice_gtk_window_hide(
	LatticeGtkBackend *self
);

void
lattice_gtk_quit(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_tray_close_hides(
	LatticeGtkBackend *self
);

void
lattice_gtk_tray_call_rings(
	LatticeGtkBackend *self,
	gboolean           rings
);

void
lattice_gtk_tray_start(
	LatticeGtkBackend *self
);

void
lattice_gtk_tray_stop(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_instance_claim(
	LatticeGtkBackend *self,
	gint              *status
);

void
lattice_gtk_tray_follow_row(
	LatticeGtkBackend *self,
	GtkWidget         *row,
	const gchar       *key,
	const gchar       *subtitle
);

/* lattice-gtk-prefs.c: every option has its row (make gui-smoke) */
void
lattice_gtk_prefs_smoke(
	LatticeGtkBackend *self
);

/* lattice-gtk-warmup.c */
void
lattice_gtk_warmup_attach(
	GtkOverlay *overlay
);

/* lattice-gtk-touch.c */
/* @pulled: how far below where it landed the finger is (0 once it left) */
typedef void (*LatticeGtkTouchScrollFunc)(gdouble pulled, gpointer user_data);

gboolean
lattice_gtk_is_touch(void);

gboolean
lattice_gtk_gesture_is_touch(
	GtkGesture *gesture
);

void
lattice_gtk_gesture_landed(
	GtkGesture *gesture,
	gdouble     x,
	gdouble     y
);

gboolean
lattice_gtk_gesture_is_tap(
	GtkGesture *gesture,
	gdouble     x,
	gdouble     y
);

/* a finger rests at @x, @y of @widget; returns whether that did something */
typedef gboolean (*LatticeGtkHoldFunc)(GtkWidget *widget, gdouble x, gdouble y, gpointer user_data);

void
lattice_gtk_touch_add_hold(
	GtkWidget          *widget,
	LatticeGtkHoldFunc  func,
	gpointer            user_data
);

void
lattice_gtk_touch_init(
	LatticeGtkBackend *self
);

void
lattice_gtk_touch_stop(
	LatticeGtkBackend *self
);

void
lattice_gtk_touch_follow_scroll(
	GtkWidget                 *scroller,
	LatticeGtkTouchScrollFunc  func,
	gpointer                   data
);

gboolean
lattice_gtk_touch_stop_glide(
	GtkWidget *scroller
);

gchar *
lattice_gtk_touch_link_at(
	GtkWidget *widget,
	gdouble    x,
	gdouble    y
);

gboolean
lattice_gtk_touch_tip_at(
	GtkWidget *row,
	gdouble    x,
	gdouble    y
);

void
lattice_gtk_touch_browse_first(
	GtkWidget *chooser
);

GtkWidget *
lattice_gtk_touch_menu_child(
	GtkWidget *window,
	GtkWidget *menu
);

gboolean
lattice_gtk_touch_keyboard_up(
	LatticeGtkBackend *self
);

void
lattice_gtk_touch_pretend_keyboard(
	LatticeGtkBackend *self,
	gint               height
);

gboolean
lattice_gtk_touch_back(
	LatticeGtkBackend *self
);

/* lattice-gtk-touch-smoke.c */
void
lattice_gtk_touch_smoke(
	LatticeGtkBackend *self
);

/* lattice-gtk-tray-icon.c */
GVariant *
lattice_gtk_tray_icon_new(
	const gchar *count
);

/* lattice-gtk-menu-bar.m (LATTICE_GTK_MENU_BAR) */
void
lattice_gtk_menu_bar_update(
	LatticeGtkBackend *self
);

gboolean
lattice_gtk_menu_bar_leave_full_screen(
	LatticeGtkBackend *self
);

void
lattice_gtk_menu_bar_stop(
	void
);

#endif /* LATTICE_GTK_PRIVATE_H */
