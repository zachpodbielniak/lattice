/* lattice-web-private.h - state shared by the web frontend's files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The browser frontend (`lattice --backend web`, alias `htmx`): a
 * server-rendered HTMX interface on htmx-glib, split by concern:
 *
 *   lattice-web-backend.c  the LatticeBackend, the HtmxServer, the guard
 *                          (security headers, Host check, request size,
 *                          the access token, sessions, CSRF, Origin),
 *                          static files, the theme stylesheet, the
 *                          server-sent event stream
 *   lattice-web-render.c   HTML: the page shell, the room list with
 *                          unread badges, the timeline with run grouping,
 *                          the composer, sign-in, passphrase and lock pages
 *   lattice-web-routes.c   what a request does: open a room, send, reply,
 *                          react, edit, cancel; sign-in, the passphrase
 *                          prompt and the app lock; the notifier
 *   lattice-web-widgets.c  widgets (every LatticeWidgetData kind, charts as
 *                          the library's SVG), the dashboard, room info,
 *                          widget actions (commands through a headless
 *                          LatticeCommands, prompt-free ones only)
 *   lattice-web-query.c    the query pane (LatticeQueryPane), quick search
 *   lattice-web-ai.c       the AI pane: LatticeAi's gate and confirmation
 *                          steps, the answer streamed over /events
 *   lattice-web-account.c  the account: profile, themes, settings, sign out
 *   lattice-web-actions.c  message actions (thread, pin, forward, copy as,
 *                          source, report, remove), attachments, polls,
 *                          export
 *
 * Presentation only: rooms, rows, runs, the sanitized message HTML, what
 * Send does and every security decision about addresses come from
 * liblattice.  Message content reaches the page only as
 * lattice_rich_text_get_html() (the library's allowlist sanitizer) or as
 * text that htmx-glib escapes.
 */

#ifndef LATTICE_WEB_PRIVATE_H
#define LATTICE_WEB_PRIVATE_H

#include <lattice.h>
#include <htmx-glib.h>

G_BEGIN_DECLS

/* The most timeline rows one page shows (the newest ones). */
#define LATTICE_WEB_MAX_ROWS (200)

/* The session cookie; its value is a session id, never the access token. */
#define LATTICE_WEB_COOKIE "lattice_web"

/* Where a request's session id is kept on its HtmxContext. */
#define LATTICE_WEB_SESSION_KEY "lattice-web-session"

/* Bytes of kernel randomness in the access token and the session ids. */
#define LATTICE_WEB_TOKEN_BYTES (32)

/* Longest room id or event id accepted from a request. */
#define LATTICE_WEB_MAX_ID (512)

/* the inline preview of an image: at most this box, aspect kept */
#define LATTICE_WEB_THUMB_WIDTH (360)
#define LATTICE_WEB_THUMB_HEIGHT (270)

/* an image inside a message (a custom emoji): this square thumbnail */
#define LATTICE_WEB_INLINE_SIZE (96)

/* the account's own picture: this square thumbnail */
#define LATTICE_WEB_AVATAR_SIZE (256)

/* the most suggestions shown above the composer */
#define LATTICE_WEB_MAX_COMPLETIONS (8)

/* the longest composer text a completion request is looked at for */
#define LATTICE_WEB_MAX_BODY_TEXT (32768)

/* the most members a room settings page lists */
#define LATTICE_WEB_MAX_MEMBERS (200)

/* the most result rows the query pane shows, and quick search */
#define LATTICE_WEB_MAX_RESULT_ROWS (200)
#define LATTICE_WEB_MAX_QUICK_ROWS (12)

/* the longest query, question or AI text accepted from a request */
#define LATTICE_WEB_MAX_QUERY (16384)

/* the multipart framing allowed on top of an upload's file */
#define LATTICE_WEB_UPLOAD_SLACK (64 * 1024)

/* the size widgets' charts are drawn at (viewBox units) */
#define LATTICE_WEB_CHART_WIDTH (480)
#define LATTICE_WEB_CHART_HEIGHT (200)

#define LATTICE_TYPE_WEB_BACKEND (lattice_web_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWebBackend, lattice_web_backend, LATTICE, WEB_BACKEND, LatticeBackend)

/* The device's key store (iOS: the Keychain and Face ID); a LatticeSystemKey */
#define LATTICE_TYPE_WEB_DEVICE_KEY (lattice_web_device_key_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWebDeviceKey, lattice_web_device_key, LATTICE, WEB_DEVICE_KEY, GObject)

/* why the device's key did not open lattice at the start */
typedef enum
{
	LATTICE_WEB_LOCKED_OUT_NO,
	LATTICE_WEB_LOCKED_OUT_CLOSED,  /* the user said no, or it failed: again */
	LATTICE_WEB_LOCKED_OUT_LOST     /* the key is gone: sign in again */
} LatticeWebLockedOut;

/* A question whose "Send anyway" sends what was refused (lattice-web-confirm.c). */
typedef struct _LatticeWebConfirm LatticeWebConfirm;

/* Sends @data, which the unverified-session gate refused, once more; the
 * answer replaces what the question named ("from").  @agreed: the user said
 * "Send anyway"; right before it sends (and not when it turns out that it
 * does not) it tells the library, lattice_web_confirm_agree(). */
typedef HtmxResponse *(*LatticeWebSendAgain)(LatticeWebBackend *self, HtmxRequest *request, const gchar *room_id,
                                             const gchar *thread, const gchar *sid, gboolean agreed, gpointer data);

struct _LatticeWebBackend
{
	LatticeBackend   parent_instance;

	LatticeApp      *app;              /* during run() only, not owned */
	GMainLoop       *loop;
	HtmxServer      *server;
	HtmxSession     *sessions;         /* browsers that presented the token */
	HtmxCsrf        *csrf;             /* one token per session */
	GHashTable      *expiry;           /* session id -> gint64 * (monotonic us) */
	GPtrArray       *streams;          /* HtmxSseConnection, the open /events */
	GHashTable      *watched;          /* room id -> LatticeTimelineModel (ref) */
	GHashTable      *dirty;            /* room ids with news since the last push */
	guint            push_id;          /* coalesces SSE pushes */
	gboolean         rooms_dirty;
	gboolean         theme_dirty;
	gboolean         security_dirty;   /* the security pane needs a refresh */

	gchar           *token;            /* the per-launch access token (wiped) */
	gchar           *listen;           /* web.listen */
	gchar           *host_name;        /* loopback: this run's private NAME.localhost; else NULL */
	gchar           *origin;           /* http://NAME.localhost:PORT (or the address, off loopback) */
	guint            port;             /* the bound port */
	gsize            max_body;         /* web.max_request_kb, bytes */
	gint64           session_seconds;  /* web.session_hours */

	LatticeRoomListModel *rooms;       /* the active account's list */
	gulong           rooms_changed_id;
	GSList          *app_handlers;     /* signal ids on the app */
	LatticeAccount  *account;          /* the active one, followed for its picture (ref) */
	gboolean         me_dirty;         /* that picture is another one */
	LatticeSecurityCenter *security;   /* the active account's, followed for the setup notice */
	LatticeVerificationSession *verify; /* the verification the security pane shows (ref) */
	guint            verify_n;         /* which one that is, counted: the buttons name it */
	guint            verify_seen;      /* the one whose popup was answered or whose pane was opened */
	guint            idle_id;          /* the app lock's idle check */

	/* accounts (outside the demo) */
	GObject         *prompt;           /* LatticeWebPrompt */
	GObject         *notifier;         /* LatticeWebNotifier */
	GTask           *pass_task;        /* a passphrase question waiting */
	gboolean         pass_create;
	gchar           *pass_description; /* what the library asks it for */
	gchar           *pass_title;
	gchar           *pass_error;
	gboolean         loaded;           /* stored accounts were loaded */
	gchar           *status;           /* last notice for the status line */

	/* sign-in */
	GCancellable    *signin_cancel;
	LatticeAccount  *signin_account;
	gboolean         signin_busy;
	gchar           *signin_error;
	gchar           *signin_server;
	gchar           *signin_user;
	gchar           *signin_password;  /* wiped as soon as it is handed over */
	LatticeHomeserver *signin_hs;      /* "other ways to sign in": the probed server */
	gchar           *signin_idp;       /* the SSO identity provider chosen, or NULL */
	gboolean         signin_oidc;      /* the sign-in in progress is OIDC */
	gchar           *signin_uri;       /* the address the user opens (SSO/OIDC) */
	LatticeQrLogin  *signin_qr;        /* a sign-in with a QR code in progress, or its failure */

	/* the app lock */
	gboolean         unlock_busy;
	gchar           *unlock_error;

	/* the device's key (iOS; else NULL) */
	LatticeWebDeviceKey *device_key;
	LatticeWebLockedOut locked_out;
	gboolean         device_again;     /* the passphrase question ends: ask the key once more */
	gboolean         device_busy;      /* asking for the user is being turned on or off */

	/* widgets: the ones a page shows are visible (they refresh) */
	GPtrArray       *shown;            /* LatticeWidgetInstance (ref) */
	LatticeRoomSidebar *sidebar;       /* the room info shown (ref), or NULL */
	gboolean         widgets_dirty;
	LatticeCommands *commands;         /* headless, for widget commands (lazy) */

	/* the query pane */
	LatticeQueryPane *query;           /* lazy */
	gboolean         query_dirty;
	GCancellable    *quick_cancel;     /* the quick search in flight */
	GHashTable      *pins;             /* room id -> LatticePinnedMessages (ref) */

	/* the AI pane: one request at a time */
	LatticeAiRequest *ai_pending;      /* waiting for the user's agreement */
	LatticeAiConfirmation *ai_confirm;
	guint            ai_step;          /* the step the page asks now */
	LatticeAiRequest *ai_current;      /* the running request */
	GCancellable    *ai_running;
	GString         *ai_text;          /* the answer so far, as text */
	gchar           *ai_title;         /* the feature's label */
	gchar           *ai_room;          /* the room it is about, or NULL */
	gchar           *ai_notice;        /* what happened: a refusal, a stop */
	gchar           *ai_source;        /* where the answer came from */
	gchar           *ai_lql;           /* ask-history: the query written */
	gboolean         ai_done;
	gboolean         ai_dirty;
	LatticeMediaPicker *picker;        /* a plugin's open media picker (ref), or NULL (lattice-web-picker.c) */
	gboolean         picker_dirty;     /* the page should load /picker again */
	gulong           ai_delta_id;

	/* uploads */
	GPtrArray       *upload_dirs;      /* private directories, wiped at the end */
	gsize            max_upload;       /* web.max_upload_mb, bytes */

	gchar           *focus_event;      /* the next chat pane scrolls to this message */

	GPtrArray       *confirms;         /* LatticeWebConfirm: the open "Send anyway" questions */
	const gchar     *agreed;           /* while one is answered: the sessions it named */
	GListModel      *held;             /* the followed account's held rooms (ref), or NULL */
	gchar           *gate_state;       /* the gate the open pages were told of last */
};

/* lattice-web-backend.c */
void
lattice_web_set_status(
	LatticeWebBackend *self,
	const gchar       *status
);

void
lattice_web_queue_push(
	LatticeWebBackend *self,
	const gchar       *room_id
);

void
lattice_web_watch_room(
	LatticeWebBackend *self,
	const gchar       *room_id
);

void
lattice_web_watch_thread(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
);

const gchar *
lattice_web_request_csrf(
	LatticeWebBackend *self,
	HtmxRequest       *request
);

gchar *
lattice_web_request_sid(
	LatticeWebBackend *self,
	HtmxRequest       *request
);

gchar *
lattice_web_gate_state(
	LatticeWebBackend *self
);

void
lattice_web_next_verification(
	LatticeWebBackend *self
);

void
lattice_web_complete(
	LatticeWebBackend *self,
	HtmxResponse      *deferred,
	HtmxResponse      *response
);

/* lattice-web-confirm.c */
gchar *
lattice_web_confirm_ask(
	LatticeWebBackend   *self,
	const gchar         *sid,
	const gchar         *room_id,
	const gchar         *thread,
	const gchar         *from,
	const GError        *error,
	LatticeWebSendAgain  again,
	gpointer             data,
	GDestroyNotify       destroy
);

void
lattice_web_confirm_agree(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread
);

void
lattice_web_confirm_drop_all(
	LatticeWebBackend *self
);

GPtrArray *
lattice_web_confirm_new_list(void);

void
lattice_web_held_follow(
	LatticeWebBackend *self
);

guint
lattice_web_held_count(
	LatticeWebBackend *self
);

HtmxButton *
lattice_web_identity_button(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
);

void
lattice_web_confirm_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

HtmxResponse *
lattice_web_html(
	gchar *html
);

/* lattice-web-render.c */
gchar *
lattice_web_render_page(
	LatticeWebBackend *self,
	const gchar       *csrf,
	const gchar       *room_id,
	const gchar       *pane
);

gchar *
lattice_web_render_rooms(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           oob
);

gchar *
lattice_web_render_chat(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
);

gchar *
lattice_web_render_timeline(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *at
);

gchar *
lattice_web_render_mode(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	gboolean           oob
);

gchar *
lattice_web_render_composer(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
);

gchar *
lattice_web_render_composer_at(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice,
	const gchar       *asks,
	gint               cursor
);

GListModel *
lattice_web_completion_items(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *text,
	gint               cursor
);

gchar *
lattice_web_render_completion(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *text,
	gint               cursor
);

gchar *
lattice_web_render_room_settings(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           pane,
	const gchar       *notice
);

gchar *
lattice_web_render_threads(
	LatticeWebBackend *self,
	const gchar       *room_id
);

gchar *
lattice_web_render_security(
	LatticeWebBackend *self,
	gboolean           pane
);

gchar *
lattice_web_render_token_page(
	const gchar *error
);

gchar *
lattice_web_render_gate(
	LatticeWebBackend *self,
	const gchar       *csrf
);

gboolean
lattice_web_needs_gate(
	LatticeWebBackend *self
);

void
lattice_web_set_verification(
	LatticeWebBackend          *self,
	LatticeVerificationSession *session
);

gsize
lattice_web_upload_bound(
	LatticeWebBackend *self
);

/* lattice-web-render.c: the builders the other files share */
HtmxNode *
lattice_web_dress(
	gpointer     element,
	const gchar *cls,
	const gchar *text
);

void
lattice_web_adopt(
	gpointer parent,
	gpointer child
);

HtmxSpan *
lattice_web_span(
	const gchar *cls,
	const gchar *text
);

gchar *
lattice_web_url_with(
	const gchar *path,
	const gchar *key,
	const gchar *value
);

HtmxA *
lattice_web_pane_link(
	const gchar *href,
	const gchar *url,
	const gchar *cls,
	const gchar *text
);

HtmxButton *
lattice_web_action_button(
	const gchar *label,
	const gchar *cls,
	const gchar *action,
	const gchar *vals,
	const gchar *target,
	const gchar *title
);

HtmxInput *
lattice_web_csrf_field(
	const gchar *csrf
);

gchar *
lattice_web_finish(
	gpointer element
);

gchar *
lattice_web_vals(
	const gchar *first_key,
	...
) G_GNUC_NULL_TERMINATED;

gchar *
lattice_web_render_pane(
	LatticeWebBackend *self,
	const gchar       *cls,
	const gchar       *title,
	const gchar       *room_id,
	gchar             *part
);

/* lattice-web-routes.c */
const gchar *
lattice_web_param(
	HtmxRequest *request,
	const gchar *name
);

const gchar *
lattice_web_request_room(
	LatticeWebBackend *self,
	HtmxRequest       *request
);

const gchar *
lattice_web_request_thread(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id
);

LatticeChatController *
lattice_web_controller_for(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *root
);

HtmxResponse *
lattice_web_not_found(void);

HtmxResponse *
lattice_web_see_page(void);

HtmxResponse *
lattice_web_gated(
	LatticeWebBackend *self
);

LatticeTimelineItem *
lattice_web_lookup_item(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
);

HtmxResponse *
lattice_web_composer_and_timeline(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
);

HtmxResponse *
lattice_web_composer_asks(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *asks
);

HtmxResponse *
lattice_web_upload_answer(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *notice,
	const gchar       *asks
);

gchar *
lattice_web_attachment_disposition(
	const gchar *name
);

/* lattice-web-widgets.c */
gchar *
lattice_web_render_widget(
	LatticeWebBackend *self,
	LatticeWidgetData *data,
	const gchar       *scope_key,
	const gchar       *scope,
	const gchar       *widget_id
);

gchar *
lattice_web_render_dashboard(
	LatticeWebBackend *self,
	const gchar       *board_id,
	gboolean           pane,
	const gchar       *notice
);

gchar *
lattice_web_render_room_info(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           pane,
	const gchar       *notice
);

void
lattice_web_widgets_hide(
	LatticeWebBackend *self
);

void
lattice_web_widgets_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

/* lattice-web-query.c */
gchar *
lattice_web_render_query(
	LatticeWebBackend *self,
	gboolean           pane,
	const gchar       *notice
);

HtmxResponse *
lattice_web_open_event(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
);

void
lattice_web_query_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

/* lattice-web-ai.c */
gchar *
lattice_web_render_ai(
	LatticeWebBackend *self,
	gboolean           pane
);

void
lattice_web_ai_stop(
	LatticeWebBackend *self
);

void
lattice_web_ai_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

/* lattice-web-actions.c */
void
lattice_web_actions_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

void
lattice_web_actions_stop(
	LatticeWebBackend *self
);

/* lattice-web-routes.c */
void
lattice_web_routes_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

void
lattice_web_accounts_start(
	LatticeWebBackend *self
);

void
lattice_web_accounts_load(
	LatticeWebBackend *self
);

void
lattice_web_passphrase_cancel(
	LatticeWebBackend *self
);

/* lattice-web-notify.m (iOS), lattice-web-device.c */
void
lattice_web_notify_prepare(void);

void
lattice_web_notify_show(
	const gchar *id,
	const gchar *title,
	const gchar *body
);

void
lattice_web_notify_remove(
	const gchar *id
);

gboolean
lattice_web_verification_waits(
	LatticeWebBackend *self
);

gchar *
lattice_web_render_verify_ask(
	LatticeWebBackend *self
);

/* lattice-web-device-key.m (iOS), lattice-web-device.c */
LatticeWebDeviceKey *
lattice_web_device_key_new(void);

gboolean
lattice_web_device_key_get_asks(
	LatticeWebDeviceKey *self
);

const gchar *
lattice_web_device_key_get_method(
	LatticeWebDeviceKey *self
);

void
lattice_web_device_key_set_asks_async(
	LatticeWebDeviceKey *self,
	gboolean             asks,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_web_device_key_set_asks_finish(
	LatticeWebDeviceKey  *self,
	GAsyncResult         *result,
	GError              **error
);

void
lattice_web_device_start(
	LatticeWebBackend *self
);

void
lattice_web_device_stop(
	LatticeWebBackend *self
);

gboolean
lattice_web_device_load_failed(
	LatticeWebBackend *self,
	const GError      *error
);

void
lattice_web_device_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

void
lattice_web_accounts_stop(
	LatticeWebBackend *self
);

const gchar *
lattice_web_valid_id(
	const gchar *value
);

guint64
lattice_web_animate_max(
	LatticeConfig *config
);

/* lattice-web-picker.c */
gchar *
lattice_web_render_picker(
	LatticeWebBackend *self,
	const gchar       *group,
	const gchar       *asks
);

void
lattice_web_picker_show(
	LatticeWebBackend  *self,
	LatticeMediaPicker *picker
);

void
lattice_web_picker_stop(
	LatticeWebBackend *self
);

void
lattice_web_picker_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

/* lattice-web-account.c */

gchar *
lattice_web_render_account(
	LatticeWebBackend *self,
	const gchar       *name
);

HtmxA *
lattice_web_account_back(void);

HtmxSpan *
lattice_web_account_face(
	LatticeWebBackend *self
);

void
lattice_web_account_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
);

/* lattice-web-routes.c, for a picture that is not in a room */
HtmxResponse *
lattice_web_picture(
	LatticeWebBackend *self,
	const gchar       *mxc,
	guint              size
);

/* lattice-web-render.c: a round initial in @id's colour */
HtmxSpan *
lattice_web_initial(
	const gchar *id,
	const gchar *name
);

G_END_DECLS

#endif /* LATTICE_WEB_PRIVATE_H */
