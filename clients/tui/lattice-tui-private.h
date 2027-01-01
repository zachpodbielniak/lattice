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
 *   lattice-tui-account.c   accounts: the secret prompt and notifier
 *                           liblattice asks through, the login screen,
 *                           the account switcher, account signals
 *   lattice-tui-overlay.c   the other overlays: room info, the public
 *                           room directory, the settings (every schema
 *                           option), y/n confirmations
 *   lattice-tui-security.c  security & privacy, verification (SAS emoji
 *                           and numbers, scanning a QR image file), the
 *                           unverified-send question
 *   lattice-tui-export.c    /export: runs the library's export and asks
 *                           before writing an encrypted room's plaintext
 *   lattice-tui-call.c      calls: the call line, /call and friends, the
 *                           incoming-call box (a / d)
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
	PAIR_CODE_PILL,   /* ui.code_style slack: inline code */
	PAIR_CODE_BOX,    /* and a code block */
	PAIR_MENTION,
	PAIR_SIDEBAR_DIM,
	PAIR_SIDEBAR_SEL,
	PAIR_SIDEBAR_SEL_DIM,
	PAIR_BADGE,
	PAIR_BADGE_HIGHLIGHT,
	PAIR_SIDEBAR_ACCENT,
	PAIR_SIDEBAR_OK,      /* the mark of a verified room */
	PAIR_SIDEBAR_SEL_OK,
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

/* What covers the panes, if anything (one at a time). */
typedef enum
{
	TUI_OVERLAY_NONE,
	TUI_OVERLAY_LOGIN,
	TUI_OVERLAY_PASSPHRASE,
	TUI_OVERLAY_ACCOUNTS,
	TUI_OVERLAY_ROOM_INFO,
	TUI_OVERLAY_DIRECTORY,
	TUI_OVERLAY_SETTINGS,
	TUI_OVERLAY_SECURITY,
	TUI_OVERLAY_VERIFY,
	TUI_OVERLAY_SEND_CONFIRM,
	TUI_OVERLAY_EXPORT_CONFIRM,
	TUI_OVERLAY_NOTIFICATIONS,
	TUI_OVERLAY_QR_LOGIN,          /* sign in with QR (lattice-tui-qr-login.c) */
	TUI_OVERLAY_ACCOUNT_ADMIN,      /* account settings (lattice-tui-qr-login.c) */
	TUI_OVERLAY_THREADS,            /* the open room's threads (lattice-tui-threads.c) */
	TUI_OVERLAY_SPACES,            /* spaces, the space browser, previews (lattice-tui-spaces.c) */
	TUI_OVERLAY_CALL,              /* an incoming ring, the unencrypted-call question (lattice-tui-call.c) */
	TUI_OVERLAY_PLUGINS,           /* plugins and their grants (lattice-tui-plugins.c) */
	TUI_OVERLAY_PUSHERS,           /* push gateways (lattice-tui-pushers.c) */
	TUI_OVERLAY_MODERATION,        /* server ACL, restricted joins, upgrade (lattice-tui-moderation.c) */
	TUI_OVERLAY_STICKERS,          /* the sticker picker (lattice-tui-stickers.c) */
	TUI_OVERLAY_QUERY,             /* the query pane (lattice-tui-query.c) */
	TUI_OVERLAY_TEXT,              /* a text to read: message source, share (lattice-tui-reader.c) */
	TUI_OVERLAY_ROOM_SIDEBAR,      /* the room info column, boxed on a narrow terminal (lattice-tui-dashboard.c) */
	TUI_OVERLAY_WIDGET,            /* one widget: its rows, settings, or adding one (lattice-tui-dashboard.c) */
	TUI_OVERLAY_AI,                /* an AI answer as it streams in (lattice-tui-ai.c) */
	TUI_OVERLAY_PICK,              /* a list to choose a setting's value from (lattice-tui-ai.c) */
	TUI_OVERLAY_MEDIA_PICKER,      /* a plugin's media picker, /gif-search (lattice-tui-media-picker.c) */
	TUI_OVERLAY_HELD               /* messages an earlier run did not send (lattice-tui-held.c) */
} TuiOverlay;

/* keys are ignored this long after something opened by itself, so a
 * keystroke meant for something else neither accepts nor declines */
#define TUI_GRACE_USEC (500 * G_TIME_SPAN_MILLISECOND)

/* the most bytes of one paste */
#define TUI_PASTE_MAX (64 * 1024)

/* what curses says where a bracketed paste begins and ends (define_key();
 * above the codes ncurses gives the terminfo's own keys) */
#define TUI_KEY_PASTE_BEGIN (0x7e01)
#define TUI_KEY_PASTE_END   (0x7e02)

/* What the widget overlay shows (lattice-tui-dashboard.c). */
typedef enum
{
	TUI_WIDGET_PAGE_ITEMS,     /* the widget's rows; RET acts on one */
	TUI_WIDGET_PAGE_SETTINGS,  /* its title, settings and refresh */
	TUI_WIDGET_PAGE_ADD        /* the types that can be added */
} TuiWidgetPage;

/* What the security overlay's line editor is for. */
typedef enum
{
	TUI_SEC_EDIT_NONE,
	TUI_SEC_EDIT_RECOVERY_KEY,
	TUI_SEC_EDIT_PASSPHRASE,
	TUI_SEC_EDIT_SETUP_PASSPHRASE,
	TUI_SEC_EDIT_RENAME,
	TUI_SEC_EDIT_QR_PATH,    /* the verification overlay: an image of the other side's code */
	TUI_SEC_EDIT_FINGERPRINT /* manual trust: the fingerprint the other session shows */
} TuiSecEdit;

/* Where the login screen is. */
typedef enum
{
	TUI_LOGIN_SERVER,    /* typing the homeserver */
	TUI_LOGIN_PROBING,   /* asking it how to sign in */
	TUI_LOGIN_METHOD,    /* choosing password / SSO / OIDC */
	TUI_LOGIN_PASSWORD,  /* user and password */
	TUI_LOGIN_BUSY,      /* signing in */
	TUI_LOGIN_BROWSER    /* waiting for the browser (SSO, OIDC) */
} TuiLoginStep;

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
	GPtrArray *right;  /* TuiSeg drawn against the right edge (read receipts), or NULL */
	gint       indent;
	gboolean   center;
	/* an inline image placeholder starts on this line */
	gchar     *image_hash;
	gchar     *image_mxc;   /* the real image, fetched through liblattice */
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
	gchar *mxc;
	guint  media_w;
	guint  media_h;
} TuiImage;

/* A decoded thumbnail (RGBA from lattice_media_decode_image()). */
typedef struct
{
	GBytes *rgba;     /* NULL while loading or when it failed */
	guint   w;
	guint   h;
	gint64  used;       /* monotonic µs: last drawn (or asked for) */
	gint64  failed_at;  /* monotonic µs, or 0: asked again after a while */
} TuiThumb;

#define LATTICE_TYPE_TUI_BACKEND (lattice_tui_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE, TUI_BACKEND, LatticeBackend)

/* "Send anyway": sends @data, which the unverified-session gate refused,
 * once more through @controller (lattice_tui_send_confirm_ask()). */
typedef void (*TuiSendAgain)(LatticeTuiBackend *self, LatticeChatController *controller, gpointer data);

struct _LatticeTuiBackend
{
	LatticeBackend          parent_instance;

	LatticeApp             *app;
	GMainLoop              *loop;
	gchar                  *status;        /* transient status message */
	gboolean                help;
	gboolean                vi;            /* modal: ui.keymap doom or vim */
	/* keys and the minibuffer (lattice-tui-keys.c) */
	LatticeKeymap          *keymap;
	LatticeMinibuffer      *minibuffer;
	LatticeCommands        *commands;
	gulong                  mb_changed_id;
	GArray                 *mb_rows;    /* gint pairs: a screen row and the match drawn on it */
	gboolean                quit_requested;
	gboolean                mouse;
	TuiMode                 mode;
	guint                   redraw_id;
	guint                   stdin_id;      /* the key reader; removed while the terminal is lent */
	gboolean                terminal_lent; /* an external editor owns the terminal */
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
	gchar                  *thread_root;   /* the pane shows this thread, or NULL */
	gulong                  drafts_loaded_id; /* waiting for the drafts file */
	LatticeTimelineModel   *timeline;
	LatticePinnedMessages  *pinned;      /* ref: the open room's pins (not in threads) */
	gulong                  pinned_changed_id;
	LatticeChatController  *controller;
	LatticeFollow          *follow;
	gulong                  timeline_changed_id;
	gint                    scroll;        /* lines above the bottom */
	gchar                  *anchor_id;     /* scrolled up: the message at the bottom of the pane */
	gint                    anchor_lines;  /* lines from its first one to the end, when last drawn */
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
	GHashTable             *thumbs;        /* mxc -> TuiThumb */
	gint                    room_rows_y;   /* first screen row of room entries */

	/* overlays */
	TuiOverlay              overlay;
	gint                    ov_sel;        /* selected row */
	LatticeMediaPicker     *media_picker;  /* the one shown (ref), or NULL (lattice-tui-media-picker.c) */
	guint                   picker_tab;    /* its group shown */
	LatticeMediaPickerItem *picker_card;   /* its card that is open (ref), or NULL */
	gint                    picker_action; /* the card's action selected */
	gint                    ov_top;        /* first row shown */
	GString                *ov_edit;       /* inline editor / search text */
	gboolean                ov_editing;    /* the editor has the keys */
	gboolean                ov_finding;    /* settings: "/" is finding an option by its key; stickers: the filter has the keys */
	gint                    ov_find_at;    /* settings: which of the matches is selected */
	gchar                  *ov_status;     /* a line of feedback in the overlay */
	gchar                  *reader_title;  /* TUI_OVERLAY_TEXT (lattice-tui-reader.c) */
	GString                *ai_text;       /* TUI_OVERLAY_AI: the answer so far (lattice-tui-ai.c) */
	LatticeAiResult        *ai_result;     /* the whole answer, once in */
	gchar                  *ai_source;     /* "via Ollama · … (local)" */
	gchar                  *ai_room_id;    /* the room the request was for */
	LatticeAiFeature        ai_feature;
	gboolean                ai_running;
	gchar                  *pick_key;      /* TUI_OVERLAY_PICK: the option */
	gchar                 **pick_choices;  /* its choices */
	gint                    pick_return_sel; /* the settings' row to go back to */
	gchar                  *reader_text;
	gchar                  *ov_confirm;    /* a pending y/n question, or NULL */
	gchar                  *ov_pending_key;    /* settings: what y applies */
	gchar                  *ov_pending_value;
	LatticeAccount         *ov_pending_account; /* accounts: what y signs out */
	LatticeAiConfirmation  *ov_ai_confirm;  /* settings: an AI confirmation being asked */
	guint                   ov_ai_step;     /* its step */
	GCancellable           *ov_choices_cancel;

	/* search (lattice-tui-query.c) */
	LatticeQueryPane       *query;         /* the query pane's state, or NULL */
	gulong                  query_changed_id;
	gchar                  *query_ran;     /* the text the shown result is for */
	GString                *query_name;    /* "save as" being typed, or NULL */
	gboolean                query_folder;  /* query_name names a smart folder, not a saved query */
	gboolean                query_prefix;  /* C-c was pressed in the query pane */
	gchar                  *jump_event_id; /* the search result marked in the timeline */
	gchar                  *cursor_id;     /* the normal mode's selected message (lattice-tui-cursor.c) */
	gboolean                cursor_reveal; /* the next draw scrolls it on screen */
	gchar                  *cursor_start;  /* the lowest message on screen, where j / k start */
	guint                   key_count;     /* a count typed before a key in normal mode (5k) */
	gboolean                jump_scrolled; /* it was scrolled to (the mark stays until a scroll) */

	/* the login screen */
	TuiLoginStep            login_step;
	GString                *login_server;
	GString                *login_user;
	GString                *login_pass;
	gint                    login_focus;   /* field (password step) or method */
	gchar                  *login_error;
	gchar                  *login_uri;
	LatticeHomeserver      *login_hs;
	LatticeAccount         *login_account;
	gboolean                login_nobody;   /* the sign-in screen is there because there was no account */
	gboolean                login_touched;  /* the user began to answer it */
	gboolean                accounts_loading; /* the stored accounts are being loaded */
	GCancellable           *login_cancel;

	/* the secret-store passphrase prompt */
	GTask                  *pass_task;
	GString                *pass1;
	GString                *pass2;
	gboolean                pass_create;
	gint                    pass_focus;
	gchar                  *pass_title;
	gchar                  *pass_description; /* what it is for, or NULL */
	gchar                  *pass_error;
	TuiOverlay              pass_covers;   /* the overlay under the prompt, shown again after it */

	/* accounts */
	GObject                *prompt;        /* LatticeSecretPrompt */
	GObject                *notifier;      /* LatticeNotifier */
	LatticeAccount         *account;       /* the active account we listen to */
	gchar                  *pending_room;  /* open when it appears (room-joined) */

	/* the directory */
	GListModel             *dir_rooms;     /* LatticePublicRoom */
	GCancellable           *dir_cancel;

	/* end-to-end encryption */
	LatticeSecurityCenter  *security;      /* followed, ref */
	LatticeVerificationSession *verify;    /* the open (or pending) verification */
	gboolean                verify_decimals;
	gboolean                verify_pending; /* a request arrived while busy: open when idle */
	gint64                  verify_shown_at; /* monotonic µs the prompt opened by itself, else 0 */
	gboolean                verify_demo_armed; /* LATTICE_TUI_VERIFY_REQUEST=typing fired once */
	gint                    sec_hint;        /* last security hint shown: 0 none, 1 verify, 2 set up */
	gchar                  *recovery_key;  /* shown once; wiped on "saved" */
	gint64                  recovery_shown_at; /* monotonic µs the page came by itself */
	TuiSecEdit              sec_edit;
	gboolean                sec_reset;     /* setup: a reset */
	gchar                  *sec_device;    /* the device a confirmation is about */
	gchar                  *send_confirm;  /* the library's unverified-session message */
	gchar                  *send_sessions; /* the sessions it names (lattice_chat_controller_get_unverified_key()) */
	LatticeChatController  *send_controller; /* ref: who refused, and sends when the answer is y */
	gulong                  send_changed_id;
	TuiSendAgain            send_again;
	gpointer                send_data;     /* what send_again sends, once */
	GDestroyNotify          send_data_free;
	gint64                  send_shown_at; /* monotonic µs the question came by itself, else 0 */
	gboolean                members_reveal; /* room info: the next draw shows the selected member */

	/* a plugin's consent question longer than its box (lattice-tui-plugins.c) */
	gint                    consent_top;
	gboolean                consent_seen;  /* its last line was on screen */

	/* messages an earlier run did not send (lattice-tui-held.c) */
	GListModel             *held;          /* ref: the followed account's */
	gboolean                held_pending;  /* the list waits for the user to be done */
	gboolean                held_told;     /* this account's were announced */
	gint64                  held_shown_at; /* monotonic µs the list opened by itself, else 0 */

	/* a bracketed paste (lattice-tui-backend.c) */
	GString                *paste;         /* what came so far, or NULL */
	gboolean                paste_open;    /* its end has not come yet */
	gboolean                paste_cr;
	gboolean                paste_cut;     /* longer than TUI_PASTE_MAX */
	gint64                  paste_ended_at; /* monotonic µs */

	/* /export */
	gchar                  *export_room;     /* the room being exported */
	gchar                  *export_path;
	LatticeExportFormat     export_format;
	GObject                *export_options;  /* LatticeExportOptions */
	gchar                  *export_confirm;  /* the library's plaintext question */
	gboolean                export_busy;

	/* spell checking (composer.spellcheck; lattice-tui-composer.c) */
	LatticeSpellChecker    *spell;         /* lazy; NULL when off or unavailable */
	gboolean                spell_tried;
	gboolean                spell_loading; /* being made on a worker thread */
	gchar                 **spell_suggest; /* Alt+$: the offered words, or NULL */
	gsize                   spell_start;   /* the word they would replace (bytes) */
	gsize                   spell_end;

	/* push gateways (lattice-tui-pushers.c) */
	GListModel             *pushers;       /* LatticePusher, as last listed */
	gchar                  *pusher_url;    /* adding: the URL typed first */

	/* moderation editors (lattice-tui-moderation.c) */
	gchar                 **mod_allow;
	gchar                 **mod_deny;
	gboolean                mod_ip;
	gchar                 **mod_rooms;
	gboolean                mod_knock;
	gint                    mod_edit;      /* the field being typed, or 0 */
	gchar                  *mod_version;

	/* voice messages (lattice-tui-voice.c) */
	struct _LatticeVoiceRecorder *voice_recorder;  /* recording or previewing, or NULL */
	gboolean                voice_preview;
	guint                   voice_tick;

	/* the dashboard, the room info column, the widget overlay (lattice-tui-dashboard.c) */
	LatticeDashboard       *dash;          /* ref: lattice_app_get_dashboard() */
	gulong                  dash_changed_id;
	gchar                  *dash_sel;      /* the selected card's widget id */
	gint                    dash_top;      /* the first grid row shown */
	gboolean                dash_edit;     /* h / j / k / l move the card */
	gboolean                dash_d;        /* d pressed: a second d removes */
	GHashTable             *shown;         /* LatticeWidgetInstance (ref) -> its ::changed handler */
	GPtrArray              *frame;         /* the widgets drawn this frame (no refs) */
	gboolean                started;       /* ui.start_page was applied to the first room list */
	gboolean                info_open;     /* the room info column is up */
	gboolean                info_focus;    /* ... and has the keys */
	gint                    info_sel;      /* the selected row: entries, then widgets */
	gint                    info_top;
	LatticeRoomSidebar     *info;          /* for the open room, or NULL */
	gulong                  info_changed_id;
	gulong                  info_widgets_id;
	LatticeWidgetInstance  *page;          /* TUI_OVERLAY_WIDGET's widget (ref), or NULL */
	gboolean                page_placed;   /* on a dashboard or in a sidebar (removable, sizable) */
	TuiWidgetPage           page_mode;
	GHashTable             *page_values;   /* settings being edited: key -> value */
	gchar                  *add_room;      /* adding: to this room's sidebar, else the dashboard */
	gboolean                add_every_room;

	/* the app lock (lattice-tui-lock.c) */
	GString                *lock_buf;      /* masked, wiped */
	GString                *lock_buf2;     /* /lockpin: the repeat */
	gboolean                lock_setting;  /* the /lockpin page is up */
	gint                    lock_focus;
	gboolean                lock_busy;
	gchar                  *lock_error;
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
lattice_tui_lend_terminal(
	LatticeTuiBackend *self
);

void
lattice_tui_reclaim_terminal(
	LatticeTuiBackend *self
);

void
lattice_tui_save_config(
	LatticeTuiBackend *self,
	const gchar       *done
);

/* lattice-tui-stickers.c */
void
lattice_tui_sticker_command(
	LatticeTuiBackend *self,
	const gchar       *argument
);

void
lattice_tui_open_room(
	LatticeTuiBackend *self,
	const gchar       *room_id
);

void
lattice_tui_open_thread(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
);

/* lattice-tui-spaces.c */
void
lattice_tui_spaces_open(
	LatticeTuiBackend *self
);

void
lattice_tui_spaces_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_spaces_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

gboolean
lattice_tui_spaces_command(
	LatticeTuiBackend *self,
	const gchar       *command,
	const gchar       *argument
);

/* lattice-tui-poll.c */
void
lattice_tui_poll_lines(
	LatticeTuiBackend   *self,
	LatticeTimelineItem *item,
	gint                 width,
	gint                 gutter,
	GPtrArray           *out
);

const gchar *
lattice_tui_poll_prefix(
	LatticeTimelineItem *item
);

gchar *
lattice_tui_live_line(
	LatticeTuiBackend *self
);

/* lattice-tui-threads.c */
void
lattice_tui_threads_open(
	LatticeTuiBackend *self
);

void
lattice_tui_threads_draw(
	LatticeTuiBackend *self
);

/* lattice-tui-cursor.c */
void
lattice_tui_cursor_move(
	LatticeTuiBackend *self,
	gint               count
);

void
lattice_tui_cursor_ends(
	LatticeTuiBackend *self,
	gboolean           newest
);

void
lattice_tui_cursor_clear(
	LatticeTuiBackend *self
);

void
lattice_tui_cursor_register(
	LatticeTuiBackend *self
);

void
lattice_tui_cursor_bind_keys(
	LatticeTuiBackend *self
);

/* lattice-tui-backend.c: what the normal mode's keys did before */
gboolean
lattice_tui_answer_invite(
	LatticeTuiBackend *self,
	gboolean           accept
);

gboolean
lattice_tui_cancel_mode(
	LatticeTuiBackend *self
);

void
lattice_tui_reply_newest(
	LatticeTuiBackend *self
);

void
lattice_tui_edit_last(
	LatticeTuiBackend *self
);

/* lattice-tui-reader.c */
gboolean
lattice_tui_copy_text(
	LatticeTuiBackend *self,
	const gchar       *text
);

void
lattice_tui_reader_open(
	LatticeTuiBackend *self,
	const gchar       *title,
	const gchar       *text
);

/* /read: the newest text file of the open room */
void
lattice_tui_reader_read_file(
	LatticeTuiBackend *self
);

void
lattice_tui_reader_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_reader_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

gboolean
lattice_tui_threads_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

gboolean
lattice_tui_thread_command(
	LatticeTuiBackend *self,
	const gchar       *command,
	const gchar       *argument
);

void
lattice_tui_rebind_rooms(
	LatticeTuiBackend *self
);

/* lattice-tui-account.c */
void
lattice_tui_accounts_start(
	LatticeTuiBackend *self
);

void
lattice_tui_accounts_stop(
	LatticeTuiBackend *self
);

void
lattice_tui_login_open(
	LatticeTuiBackend *self
);

void
lattice_tui_account_overlay_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_account_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
);

gboolean
lattice_tui_field_key(
	GString  *field,
	wint_t    ch,
	gboolean  function_key,
	gsize     max_bytes
);

void
lattice_tui_wipe_string(
	GString *text
);

/* lattice-tui-query.c: search results and the query pane */
void
lattice_tui_query_open(
	LatticeTuiBackend *self,
	const gchar       *query
);

void
lattice_tui_query_propose(
	LatticeTuiBackend *self,
	const gchar       *query
);

void
lattice_tui_query_jump(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	gint64             ts_ms
);

void
lattice_tui_query_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_query_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
);

void
lattice_tui_query_free(
	LatticeTuiBackend *self
);

/* lattice-tui-stickers.c: the sticker picker */
void
lattice_tui_media_picker_open(
	LatticeTuiBackend  *self,
	LatticeMediaPicker *picker
);

void
lattice_tui_media_picker_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_media_picker_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_stickers_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_stickers_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
);

/* lattice-tui-moderation.c: server ACL, restricted joins, upgrade */
void
lattice_tui_moderation_open(
	LatticeTuiBackend *self
);

void
lattice_tui_moderation_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_moderation_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-pushers.c: push gateways */
void
lattice_tui_pushers_open(
	LatticeTuiBackend *self
);

void
lattice_tui_pushers_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_pushers_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-plugins.c: the plugin consent overlay */
void
lattice_tui_plugins_open(
	LatticeTuiBackend *self
);

void
lattice_tui_plugins_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_plugins_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-voice.c: voice messages */
gchar *
lattice_tui_voice_line(
	LatticeTimelineItem *item
);

gboolean
lattice_tui_voice_play_newest(
	LatticeTuiBackend *self
);

gchar *
lattice_tui_voice_status(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_voice_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

gboolean
lattice_tui_voice_command(
	LatticeTuiBackend *self,
	const gchar       *command
);

void
lattice_tui_voice_shutdown(
	LatticeTuiBackend *self
);

/* lattice-tui-lock.c: the app lock */
void
lattice_tui_lock_attach(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_lock_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_lock_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

gboolean
lattice_tui_lock_command(
	LatticeTuiBackend *self,
	const gchar       *command
);

gboolean
lattice_tui_lock_mouse(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_lock_hides(
	LatticeTuiBackend *self
);

/* lattice-tui-backend.c: what waited for the lock (or the terminal) to come back */
void
lattice_tui_mark_seen(
	LatticeTuiBackend *self
);

void
lattice_tui_content_shown(
	LatticeTuiBackend *self
);

void
lattice_tui_draw_box(
	LatticeTuiBackend *self,
	gint              *y,
	gint              *x,
	gint              *h,
	gint              *w,
	const gchar       *title
);

/* lattice-tui-notifications.c */
void
lattice_tui_notifications_open(
	LatticeTuiBackend *self
);

void
lattice_tui_notifications_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_notifications_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-qr-login.c */
void
lattice_tui_link_device_open(
	LatticeTuiBackend *self
);

void
lattice_tui_qr_sign_in_open(
	LatticeTuiBackend *self,
	const gchar       *base_url
);

void
lattice_tui_account_admin_open(
	LatticeTuiBackend *self
);

void
lattice_tui_qr_login_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_qr_login_editing(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_qr_login_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-overlay.c */
void
lattice_tui_overlay_open(
	LatticeTuiBackend *self,
	TuiOverlay         overlay
);

void
lattice_tui_overlay_close(
	LatticeTuiBackend *self
);

void
lattice_tui_overlay_dismiss(
	LatticeTuiBackend *self,
	TuiOverlay         overlay
);

void
lattice_tui_room_members_open(
	LatticeTuiBackend *self
);

void
lattice_tui_directory_open(
	LatticeTuiBackend *self,
	const gchar       *search
);

void
lattice_tui_overlay_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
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

void
lattice_tui_line_add_right(
	TuiLine     *line,
	const gchar *text,
	attr_t       attr,
	gshort       pair
);

void
lattice_tui_set_tab_width(
	gint columns
);

gint
lattice_tui_text_width(
	const gchar *text
);

const gchar *
lattice_tui_media_word(
	LatticeTimelineItemKind  kind,
	const gchar             *mimetype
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

gint
lattice_tui_count_rows(
	const gchar *text,
	gint         w
);

gint
lattice_tui_draw_rows(
	gint         y,
	gint         x,
	gint         w,
	gint         max,
	const gchar *text,
	attr_t       attr,
	gshort       pair
);

gboolean
lattice_tui_paste_add(
	GString  *text,
	gboolean *after_cr,
	gunichar  c
);

gchar *
lattice_tui_paste_line(
	const gchar *text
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

gint
lattice_tui_rooms_first_openable(
	LatticeTuiBackend *self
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

/* lattice-tui-keys.c: key sequences, M-x, the minibuffer */
void
lattice_tui_keys_init(
	LatticeTuiBackend *self
);

void
lattice_tui_keys_free(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_keys_handle(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
);

gchar *
lattice_tui_key_name(
	wint_t   ch,
	gboolean function_key,
	gboolean alt
);

gboolean
lattice_tui_keys_feed_name(
	LatticeTuiBackend *self,
	const gchar       *key
);

void
lattice_tui_minibuffer_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_minibuffer_click(
	LatticeTuiBackend *self,
	gint               y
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
lattice_tui_composer_send(
	LatticeTuiBackend *self
);

void
lattice_tui_composer_paste(
	LatticeTuiBackend *self,
	const gchar       *text
);

void
lattice_tui_composer_begin_edit(
	LatticeTuiBackend *self,
	const gchar       *text
);

void
lattice_tui_composer_end_edit(
	LatticeTuiBackend *self
);

void
lattice_tui_composer_edit_externally(
	LatticeTuiBackend *self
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

/* lattice-tui-security.c */
void
lattice_tui_security_follow(
	LatticeTuiBackend *self
);

/* lattice-tui-dashboard.c */
void
lattice_tui_dashboard_init(
	LatticeTuiBackend *self
);

void
lattice_tui_dashboard_free(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_dashboard_shown(
	LatticeTuiBackend *self
);

void
lattice_tui_dashboard_draw(
	LatticeTuiBackend *self,
	gint               top,
	gint               x,
	gint               width,
	gint               height
);

gboolean
lattice_tui_dashboard_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_dashboard_register(
	LatticeTuiBackend *self
);

void
lattice_tui_widgets_frame_begin(
	LatticeTuiBackend *self
);

void
lattice_tui_widgets_frame_end(
	LatticeTuiBackend *self
);

gint
lattice_tui_room_info_width(
	LatticeTuiBackend *self
);

void
lattice_tui_room_info_draw(
	LatticeTuiBackend *self,
	gint               x,
	gint               width,
	gint               height
);

void
lattice_tui_room_info_toggle(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_room_info_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_room_sidebar_overlay_draw(
	LatticeTuiBackend *self
);

void
lattice_tui_widget_overlay_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_widget_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

/* lattice-tui-export.c */
void
lattice_tui_export_command(
	LatticeTuiBackend *self,
	const gchar       *argument
);

void
lattice_tui_export_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_export_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_export_stop(
	LatticeTuiBackend *self
);

void
lattice_tui_security_stop(
	LatticeTuiBackend *self
);

void
lattice_tui_security_open(
	LatticeTuiBackend *self
);

void
lattice_tui_verify_open(
	LatticeTuiBackend *self
);

void
lattice_tui_verify_poll(
	LatticeTuiBackend *self
);

void
lattice_tui_verify_demo_hook(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_can_interrupt(
	LatticeTuiBackend *self
);

void
lattice_tui_poll_waiting(
	LatticeTuiBackend *self
);

void
lattice_tui_start_verify(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *user_id,
	const gchar       *device_id
);

void
lattice_tui_send_confirm_ask(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	const gchar           *message,
	gboolean               late,
	TuiSendAgain           again,
	gpointer               data,
	GDestroyNotify         destroy
);

void
lattice_tui_send_confirm_drop(
	LatticeTuiBackend *self
);

/* lattice-tui-held.c */
void
lattice_tui_held_open(
	LatticeTuiBackend *self
);

void
lattice_tui_held_follow(
	LatticeTuiBackend *self
);

void
lattice_tui_held_poll(
	LatticeTuiBackend *self
);

void
lattice_tui_held_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_held_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_security_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_security_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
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
lattice_tui_images_forget(
	LatticeTuiBackend *self
);

void
lattice_tui_images_flush(
	LatticeTuiBackend *self
);

/* lattice-tui-call.c */
gboolean
lattice_tui_call_command(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *command,
	const gchar       *argument
);

void
lattice_tui_call_start(
	LatticeTuiBackend *self
);

void
lattice_tui_call_poll(
	LatticeTuiBackend *self
);

void
lattice_tui_call_stop(
	LatticeTuiBackend *self
);

gchar *
lattice_tui_call_line(
	LatticeTuiBackend *self,
	gboolean          *joined
);

void
lattice_tui_call_draw(
	LatticeTuiBackend *self
);

gboolean
lattice_tui_call_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
);

void
lattice_tui_call_screenshot(
	LatticeTuiBackend *self
);

/* lattice-tui-ai.c: the AI overlay and the list picker */
void      lattice_tui_ai_connect(LatticeTuiBackend *self);
void      lattice_tui_ai_free(LatticeTuiBackend *self);
void      lattice_tui_ai_draw(LatticeTuiBackend *self);
gboolean  lattice_tui_ai_key(LatticeTuiBackend *self, wint_t ch, gboolean function_key);
void      lattice_tui_pick_open(LatticeTuiBackend *self, const gchar *key, GStrv choices, const gchar *current);
void      lattice_tui_pick_draw(LatticeTuiBackend *self);
gboolean  lattice_tui_pick_key(LatticeTuiBackend *self, wint_t ch, gboolean function_key);

/* lattice-tui-reader.c: @text cut into rows at most @width columns wide */
GPtrArray *lattice_tui_wrap_rows(const gchar *text, gint width);

/* lattice-tui-overlay.c: a settings write, through its confirmations */
void      lattice_tui_settings_request(LatticeTuiBackend *self, const gchar *key, const gchar *value);

G_END_DECLS

#endif /* LATTICE_TUI_PRIVATE_H */
