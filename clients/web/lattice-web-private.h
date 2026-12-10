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

/* the most suggestions shown above the composer */
#define LATTICE_WEB_MAX_COMPLETIONS (8)

/* the longest composer text a completion request is looked at for */
#define LATTICE_WEB_MAX_BODY_TEXT (32768)

/* the most members a room settings page lists */
#define LATTICE_WEB_MAX_MEMBERS (200)

#define LATTICE_TYPE_WEB_BACKEND (lattice_web_backend_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWebBackend, lattice_web_backend, LATTICE, WEB_BACKEND, LatticeBackend)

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
	LatticeSecurityCenter *security;   /* the active account's, followed for the setup notice */
	LatticeVerificationSession *verify; /* the verification the security pane shows (ref) */
	guint            idle_id;          /* the app lock's idle check */

	/* accounts (outside the demo) */
	GObject         *prompt;           /* LatticeWebPrompt */
	GObject         *notifier;         /* LatticeWebNotifier */
	GTask           *pass_task;        /* a passphrase question waiting */
	gboolean         pass_create;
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

HtmxResponse *
lattice_web_html(
	gchar *html
);

/* lattice-web-render.c */
gchar *
lattice_web_render_page(
	LatticeWebBackend *self,
	const gchar       *csrf,
	const gchar       *room_id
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
	const gchar       *thread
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
lattice_web_accounts_stop(
	LatticeWebBackend *self
);

const gchar *
lattice_web_valid_id(
	const gchar *value
);

G_END_DECLS

#endif /* LATTICE_WEB_PRIVATE_H */
