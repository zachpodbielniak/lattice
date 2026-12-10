/* test-web.c - the web frontend over HTTP, end to end
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Starts the real binary, `lattice --demo --backend web`, on an ephemeral
 * port of 127.0.0.1 (web.port: 0 in a private config), reads the address
 * and the access token it prints, and drives it with libsoup:
 *
 *   - nothing but the token pages and static files without a session;
 *   - a wrong token is refused and sets no cookie;
 *   - the right token gives an HttpOnly, SameSite=Strict session cookie
 *     that is not the token, and no page ever contains the token;
 *   - every POST needs the session's CSRF token and a same-origin Origin;
 *   - a Host that does not name the listener is refused (DNS rebinding);
 *   - a sent message comes back in the timeline;
 *   - hostile message content comes back without a live tag or attribute;
 *   - an oversized or chunked body is refused before it is read;
 *   - every answer carries the strict security headers;
 *   - media comes only from the events of rooms the account holds, and
 *     only magic-checked images are shown inline.
 *
 * Hermetic: the server binds loopback only, the demo account never
 * leaves the machine, HOME and XDG are the private ones `make tests`
 * gives every binary.  Without WEB=1 every case is skipped.
 */

#include <lattice.h>
#include <libsoup/soup.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>

/* a custom emoji the demo's $dev-16 shows inline (lattice-demo-source.c) */
#define DEMO_EMOTE_LATTICE "mxc://lattice.demo/emote-lattice"

#ifndef LATTICE_TEST_BIN
#define LATTICE_TEST_BIN "lattice"
#endif

typedef struct
{
	GSubprocess  *process;
	gchar        *origin;   /* http://127.0.0.1:PORT */
	gchar        *token;
	gchar        *cookie;   /* "lattice_web=..." once signed in */
	gchar        *csrf;
	SoupSession  *session;
} WebServer;

static WebServer server;

/* ── the client ──────────────────────────────────────────────────────── */

typedef struct
{
	guint    status;
	gchar   *body;
	SoupMessageHeaders *headers;
} Reply;

static void
reply_free(
	Reply *reply
){
	g_free(reply->body);
	if (reply->headers != NULL)
		soup_message_headers_unref(reply->headers);
	g_free(reply);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(Reply, reply_free)

/*
 * request:
 *
 * One request to the server.  @headers is a NULL-terminated list of
 * name, value pairs; @form a urlencoded body (POST) or NULL (GET).  The
 * session cookie goes along when @with_cookie.
 */
static Reply *
request(
	const gchar         *method,
	const gchar         *path,
	const gchar         *form,
	gboolean             with_cookie,
	const gchar * const *headers
){
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	SoupMessageHeaders *req;
	Reply *reply;
	guint i;

	url = g_strconcat(server.origin, path, NULL);
	msg = soup_message_new(method, url);
	g_assert_nonnull(msg);
	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	req = soup_message_get_request_headers(msg);
	if (with_cookie && server.cookie != NULL)
		soup_message_headers_replace(req, "Cookie", server.cookie);
	for (i = 0; headers != NULL && headers[i] != NULL && headers[i + 1] != NULL; i += 2)
		soup_message_headers_replace(req, headers[i], headers[i + 1]);
	if (form != NULL)
	{
		g_autoptr(GBytes) payload = g_bytes_new(form, strlen(form));

		soup_message_set_request_body_from_bytes(msg, "application/x-www-form-urlencoded", payload);
	}
	body = soup_session_send_and_read(server.session, msg, NULL, &error);
	g_assert_no_error(error);
	reply = g_new0(Reply, 1);
	reply->status = soup_message_get_status(msg);
	reply->body = (g_bytes_get_size(body) > 0) ? g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body))
	                                           : g_strdup("");
	reply->headers = soup_message_headers_ref(soup_message_get_response_headers(msg));
	return reply;
}

/* A form field, urlencoded. */
static gchar *
pair(
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *escaped = g_uri_escape_string(value, NULL, FALSE);

	return g_strdup_printf("%s=%s", key, escaped);
}

/* A POST with the CSRF header, as htmx sends it. */
static Reply *
post_csrf(
	const gchar *path,
	const gchar *form
){
	const gchar *headers[] = { "X-CSRF-Token", server.csrf, "HX-Request", "true", NULL };

	return request("POST", path, form, TRUE, headers);
}

/* ── the server ──────────────────────────────────────────────────────── */

/* The server dies with the test, even when an assertion aborts it. */
static void
die_with_parent(
	gpointer user_data
){
	(void)user_data;
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
}

/* Reads the printed address and token (bounded: 20 s). */
static gboolean
start_server(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GDataInputStream) out = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	gint64 deadline;

	config = g_build_filename(g_get_tmp_dir(), "web-test.yaml", NULL);
	g_assert_true(g_file_set_contents(config, "web:\n  port: 0\n  max_request_kb: 16\n", -1, NULL));
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDIN_PIPE);
	g_subprocess_launcher_set_child_setup(launcher, die_with_parent, NULL, NULL);
	/* the demo's Alice asks to verify us at start (/web/security) */
	g_subprocess_launcher_setenv(launcher, "LATTICE_WEB_VERIFY_REQUEST", "1", TRUE);
	server.process = g_subprocess_launcher_spawn(launcher, &error, LATTICE_TEST_BIN, "--demo", "--backend", "web",
	                                             "-c", config, NULL);
	g_assert_no_error(error);
	out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(server.process));
	deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	while (server.token == NULL && g_get_monotonic_time() < deadline)
	{
		g_autofree gchar *line = g_data_input_stream_read_line_utf8(out, NULL, NULL, NULL);
		const gchar *at;

		if (line == NULL)
			break;
		at = strstr(line, "/login?token=");
		if (g_str_has_prefix(line, "lattice: open http://") && at != NULL)
		{
			server.origin = g_strndup(line + strlen("lattice: open "), (gsize)(at - line - strlen("lattice: open ")));
			server.token = g_strdup(at + strlen("/login?token="));
		}
	}
	if (server.token == NULL)
		return FALSE;
	server.session = soup_session_new();
	soup_session_set_timeout(server.session, 20);
	/* never through a proxy from the environment */
	soup_session_set_proxy_resolver(server.session, NULL);
	return TRUE;
}

static void
stop_server(void)
{
	if (server.process != NULL)
	{
		g_subprocess_send_signal(server.process, SIGTERM);
		g_subprocess_wait(server.process, NULL, NULL);
		g_assert_true(g_subprocess_get_if_exited(server.process));
		g_assert_cmpint(g_subprocess_get_exit_status(server.process), ==, 0);
	}
	g_clear_object(&server.process);
	g_clear_object(&server.session);
	g_free(server.origin);
	g_free(server.token);
	g_free(server.cookie);
	g_free(server.csrf);
}

/* Signs in once with the token; keeps the cookie and the CSRF token. */
static void
ensure_session(void)
{
	g_autoptr(Reply) login = NULL;
	g_autoptr(Reply) page = NULL;
	g_autofree gchar *path = NULL;
	const gchar *set_cookie;
	const gchar *at;
	const gchar *end;

	if (server.cookie != NULL)
		return;
	path = g_strconcat("/login?token=", server.token, NULL);
	login = request("GET", path, NULL, FALSE, NULL);
	g_assert_cmpuint(login->status, ==, 303);
	g_assert_cmpstr(soup_message_headers_get_one(login->headers, "Location"), ==, "/");
	set_cookie = soup_message_headers_get_one(login->headers, "Set-Cookie");
	g_assert_nonnull(set_cookie);
	end = strchr(set_cookie, ';');
	g_assert_nonnull(end);
	server.cookie = g_strndup(set_cookie, (gsize)(end - set_cookie));
	page = request("GET", "/", NULL, TRUE, NULL);
	g_assert_cmpuint(page->status, ==, 200);
	at = strstr(page->body, "X-CSRF-Token&quot;:&quot;");
	g_assert_nonnull(at);
	at += strlen("X-CSRF-Token&quot;:&quot;");
	end = strstr(at, "&quot;");
	g_assert_nonnull(end);
	server.csrf = g_strndup(at, (gsize)(end - at));
	g_assert_cmpuint(strlen(server.csrf), ==, 64);
}

#define REQUIRE_SERVER() \
	G_STMT_START { if (server.token == NULL) { g_test_skip("web frontend not built (WEB=0)"); return; } } G_STMT_END

/* ── cases ───────────────────────────────────────────────────────────── */

/* Without a session: the token page (401), never a room. */
static void
test_auth_required(void)
{
	static const gchar *const paths[] = { "/rooms", "/chat?room=%21weekend%3Alattice.demo",
	                                      "/timeline?room=%21weekend%3Alattice.demo", "/events", NULL };
	g_autoptr(Reply) page = NULL;
	g_autoptr(Reply) css = NULL;
	guint i;

	REQUIRE_SERVER();
	page = request("GET", "/", NULL, FALSE, NULL);
	g_assert_cmpuint(page->status, ==, 401);
	g_assert_nonnull(strstr(page->body, "access token"));
	g_assert_null(strstr(page->body, "Lattice Dev"));
	g_assert_null(strstr(page->body, server.token));
	for (i = 0; paths[i] != NULL; i++)
	{
		g_autoptr(Reply) r = request("GET", paths[i], NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_null(strstr(r->body, "Weekend"));
	}
	/* static files are public and carry nothing private */
	css = request("GET", "/static/lattice.css", NULL, FALSE, NULL);
	g_assert_cmpuint(css->status, ==, 200);
	{
		g_autoptr(Reply) missing = request("GET", "/static/..%2f..%2fetc%2fpasswd", NULL, FALSE, NULL);

		g_assert_cmpuint(missing->status, !=, 200);
	}
}

/* A wrong token: 401, no cookie, by URL and by form. */
static void
test_wrong_token(void)
{
	g_autofree gchar *almost = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *form = NULL;
	static const gchar *const bad[] = { "", "0", "not-a-token", NULL };
	guint i;

	REQUIRE_SERVER();
	/* the right length, one digit off */
	almost = g_strdup(server.token);
	almost[0] = (almost[0] == '0') ? '1' : '0';
	path = g_strconcat("/login?token=", almost, NULL);
	{
		g_autoptr(Reply) r = request("GET", path, NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_null(soup_message_headers_get_one(r->headers, "Set-Cookie"));
	}
	form = pair("token", almost);
	{
		g_autoptr(Reply) r = request("POST", "/login", form, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_null(soup_message_headers_get_one(r->headers, "Set-Cookie"));
	}
	for (i = 0; bad[i] != NULL; i++)
	{
		g_autofree gchar *p = g_strconcat("/login?token=", bad[i], NULL);
		g_autoptr(Reply) r = request("GET", p, NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_null(soup_message_headers_get_one(r->headers, "Set-Cookie"));
	}
	/* a forged session cookie is no session */
	{
		const gchar *headers[] = { "Cookie", "lattice_web=0000000000000000000000000000000000000000000000000000000000000000",
		                           NULL };
		g_autoptr(Reply) r = request("GET", "/rooms", NULL, FALSE, headers);

		g_assert_cmpuint(r->status, ==, 401);
	}
}

/* The cookie: HttpOnly, SameSite=Strict, not the token; the token is in no page. */
static void
test_session_cookie(void)
{
	g_autofree gchar *path = NULL;
	g_autoptr(Reply) login = NULL;
	g_autoptr(Reply) page = NULL;
	const gchar *set_cookie;

	REQUIRE_SERVER();
	path = g_strconcat("/login?token=", server.token, NULL);
	login = request("GET", path, NULL, FALSE, NULL);
	g_assert_cmpuint(login->status, ==, 303);
	set_cookie = soup_message_headers_get_one(login->headers, "Set-Cookie");
	g_assert_nonnull(set_cookie);
	g_assert_nonnull(strstr(set_cookie, "HttpOnly"));
	g_assert_nonnull(strstr(set_cookie, "SameSite=Strict"));
	g_assert_nonnull(strstr(set_cookie, "Path=/"));
	/* host-only (no Domain): it belongs to this run's private name alone */
	g_assert_null(strstr(set_cookie, "Domain"));
	g_assert_null(strstr(set_cookie, server.token));
	ensure_session();
	page = request("GET", "/", NULL, TRUE, NULL);
	g_assert_cmpuint(page->status, ==, 200);
	g_assert_nonnull(strstr(page->body, "Lattice Dev"));
	g_assert_nonnull(strstr(page->body, "class=\"badge"));
	g_assert_null(strstr(page->body, server.token));
	/* same-origin script only, no CDN, no inline code */
	g_assert_nonnull(strstr(page->body, "src=\"/static/htmx.min.js\""));
	g_assert_null(strstr(page->body, "<script defer=\"defer\" src=\"http"));
	g_assert_null(strstr(page->body, "src=\"//"));
	g_assert_null(strstr(page->body, "<script>"));
	g_assert_null(strstr(page->body, " style=\""));
}

/* Every POST: the session's CSRF token, and an Origin of ours. */
static void
test_csrf(void)
{
	g_autofree gchar *form = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *our_origin = NULL;

	REQUIRE_SERVER();
	ensure_session();
	room = pair("room", "!weekend:lattice.demo");
	text = pair("body", "csrf probe");
	form = g_strconcat(room, "&", text, NULL);
	{
		g_autoptr(Reply) r = request("POST", "/send", form, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
	}
	{
		const gchar *headers[] = { "X-CSRF-Token", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
		                           NULL };
		g_autoptr(Reply) r = request("POST", "/send", form, TRUE, headers);

		g_assert_cmpuint(r->status, ==, 403);
	}
	{
		g_autofree gchar *with_field = g_strconcat(form, "&_csrf=nope", NULL);
		g_autoptr(Reply) r = request("POST", "/send", with_field, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
	}
	/* the right token from another site: still refused */
	{
		const gchar *headers[] = { "X-CSRF-Token", server.csrf, "Origin", "http://evil.example", NULL };
		g_autoptr(Reply) r = request("POST", "/send", form, TRUE, headers);

		g_assert_cmpuint(r->status, ==, 403);
	}
	{
		const gchar *headers[] = { "X-CSRF-Token", server.csrf, "Sec-Fetch-Site", "cross-site", NULL };
		g_autoptr(Reply) r = request("POST", "/send", form, TRUE, headers);

		g_assert_cmpuint(r->status, ==, 403);
	}
	/* a POST without a session is refused before anything runs */
	{
		const gchar *headers[] = { "X-CSRF-Token", server.csrf, NULL };
		g_autoptr(Reply) r = request("POST", "/send", form, FALSE, headers);

		g_assert_cmpuint(r->status, ==, 401);
	}
	/* other methods are not served */
	{
		g_autoptr(Reply) r = request("PUT", "/send", form, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 405);
	}
	/* the token, as the page sends it, with our own Origin: accepted */
	our_origin = g_strdup(server.origin);
	{
		const gchar *headers[] = { "X-CSRF-Token", server.csrf, "Origin", our_origin, "HX-Request", "true", NULL };
		g_autoptr(Reply) r = request("POST", "/send", form, TRUE, headers);

		g_assert_cmpuint(r->status, ==, 200);
	}
}

/* The Host must name the listener: names, other ports and junk are refused. */
static void
test_host_check(void)
{
	static const gchar *const hosts[] = {
		"evil.example", "evil.example:80", "attacker.example:0", "127.0.0.1", "127.0.0.1:1",
		"localhost.evil.example", "127.0.0.1.nip.io", "user@127.0.0.1", "0x7f000001", NULL
	};
	static const gchar *const shared[] = { "127.0.0.1", "localhost", "[::1]", "127.0.0.2", NULL };
	g_autofree gchar *right = NULL;
	g_autofree gchar *login = NULL;
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	for (i = 0; hosts[i] != NULL; i++)
	{
		const gchar *headers[] = { "Host", hosts[i], NULL };
		g_autoptr(Reply) r = request("GET", "/rooms", NULL, TRUE, headers);

		/* libsoup itself answers 400 to a Host it cannot parse; ours is 421 */
		g_assert_true(r->status == 421 || r->status == 400);
		g_assert_null(strstr(r->body, "Weekend"));
	}
	/*
	 * The listener answers to this run's private name only.  The loopback
	 * address and `localhost`, right port and all, are refused, and the
	 * token buys no session there: a cookie for 127.0.0.1 or localhost is
	 * sent to every other port of the computer (cookies and SameSite know
	 * no port), where another user's listener would read it off a link
	 * followed from a message.
	 */
	g_assert_true(g_str_has_prefix(server.origin, "http://"));
	g_assert_nonnull(strstr(server.origin, ".localhost:"));
	g_assert_null(strstr(server.origin, "127.0.0.1"));
	g_assert_cmpuint(strcspn(server.origin + strlen("http://"), "."), ==, 32);
	login = g_strconcat("/login?token=", server.token, NULL);
	for (i = 0; shared[i] != NULL; i++)
	{
		const gchar *headers[] = { "Host", NULL, NULL };
		g_autoptr(Reply) rooms = NULL;
		g_autoptr(Reply) in = NULL;

		g_free(right);
		right = g_strdup_printf("%s:%s", shared[i], strrchr(server.origin, ':') + 1);
		headers[1] = right;
		rooms = request("GET", "/rooms", NULL, TRUE, headers);
		g_assert_cmpuint(rooms->status, ==, 421);
		g_assert_null(strstr(rooms->body, "Weekend"));
		in = request("GET", login, NULL, FALSE, headers);
		g_assert_cmpuint(in->status, ==, 421);
		g_assert_null(soup_message_headers_get_one(in->headers, "Set-Cookie"));
		/* the refusal does not give the name away */
		g_assert_null(strstr(in->body, ".localhost"));
	}
	/* the name itself, in any case, is this listener */
	g_free(right);
	right = g_ascii_strup(server.origin + strlen("http://"), -1);
	{
		const gchar *headers[] = { "Host", right, NULL };
		g_autoptr(Reply) r = request("GET", "/rooms", NULL, TRUE, headers);

		g_assert_cmpuint(r->status, ==, 200);
	}
}

/* Send, then find the message in the room's timeline. */
static void
test_send_roundtrip(void)
{
	g_autofree gchar *nonce = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *form = NULL;
	g_autoptr(Reply) sent = NULL;
	g_autoptr(Reply) timeline = NULL;

	REQUIRE_SERVER();
	ensure_session();
	nonce = g_strdup_printf("round trip %08x", g_random_int());
	room = pair("room", "!weekend:lattice.demo");
	text = pair("body", nonce);
	form = g_strconcat(room, "&", text, NULL);
	sent = post_csrf("/send", form);
	g_assert_cmpuint(sent->status, ==, 200);
	/* the composer comes back empty, the timeline out of band */
	g_assert_nonnull(strstr(sent->body, "id=\"composer\""));
	g_assert_nonnull(strstr(sent->body, "hx-swap-oob=\"true\""));
	timeline = request("GET", "/timeline?room=%21weekend%3Alattice.demo", NULL, TRUE, NULL);
	g_assert_cmpuint(timeline->status, ==, 200);
	g_assert_nonnull(strstr(timeline->body, nonce));
	/* an unknown room is nobody's */
	{
		g_autoptr(Reply) r = request("GET", "/timeline?room=%21nowhere%3Aevil.example", NULL, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 404);
	}
	/* react and reply take ids; a bogus one is refused, not crashed on */
	{
		g_autofree gchar *bogus = g_strconcat(room, "&event=%01%02&key=x", NULL);
		g_autoptr(Reply) r = post_csrf("/react", bogus);

		g_assert_cmpuint(r->status, ==, 404);
	}
}

/* No live tag or attribute survives from hostile message content. */
static void
test_sanitized_output(void)
{
	static const gchar *const corpus[] = {
		"<script>alert(1)</script>",
		"<img src=x onerror=alert(2)>",
		"<a href=\"javascript:alert(3)\">click</a>",
		"[click](javascript:alert(4))",
		"<iframe src=\"https://evil.example\"></iframe>",
		"<svg onload=alert(5)></svg>",
		"\"><script>alert(6)</script>",
		"<style>body{display:none}</style>",
		"<object data=x></object><embed src=x>",
		"<a href=\"https://ok.example\" onclick=\"alert(7)\">ok</a>",
		"<form action=https://evil.example><input name=x></form>",
		"<meta http-equiv=refresh content=\"0;url=https://evil.example\">",
		"![x](https://evil.example/track.png)",
		NULL
	};
	g_autoptr(Reply) timeline = NULL;
	g_autoptr(GRegex) tag = NULL;
	g_autoptr(GMatchInfo) match = NULL;
	g_autofree gchar *room = NULL;
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	room = pair("room", "!weekend:lattice.demo");
	for (i = 0; corpus[i] != NULL; i++)
	{
		g_autofree gchar *text = pair("body", corpus[i]);
		g_autofree gchar *form = g_strconcat(room, "&", text, NULL);
		g_autoptr(Reply) r = post_csrf("/send", form);

		g_assert_cmpuint(r->status, ==, 200);
	}
	timeline = request("GET", "/timeline?room=%21weekend%3Alattice.demo", NULL, TRUE, NULL);
	g_assert_cmpuint(timeline->status, ==, 200);

	/* every real tag in the answer: none dangerous, no handler, no script URL */
	tag = g_regex_new("<\\s*([a-zA-Z0-9]+)([^>]*)>", 0, 0, NULL);
	g_regex_match(tag, timeline->body, 0, &match);
	while (g_match_info_matches(match))
	{
		g_autofree gchar *name = g_match_info_fetch(match, 1);
		g_autofree gchar *attrs = g_match_info_fetch(match, 2);
		g_autofree gchar *lower = g_ascii_strdown(attrs, -1);

		g_assert_true(g_ascii_strcasecmp(name, "script") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "iframe") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "svg") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "style") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "object") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "embed") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "meta") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "img") != 0);
		g_assert_true(g_ascii_strcasecmp(name, "input") != 0);
		g_assert_null(strstr(lower, "javascript:"));
		g_assert_null(strstr(lower, " onerror"));
		g_assert_null(strstr(lower, " onload"));
		g_assert_null(strstr(lower, " onclick"));
		g_assert_null(strstr(lower, " style="));
		g_assert_null(strstr(lower, "evil.example"));
		g_match_info_next(match, NULL);
	}
	/* the text is still there, escaped */
	g_assert_nonnull(strstr(timeline->body, "&lt;script&gt;"));
}

/* An oversized or chunked body is refused (413), and nothing is sent. */
static void
test_size_limit(void)
{
	g_autofree gchar *big = NULL;
	g_autofree gchar *form = NULL;
	g_autoptr(Reply) r = NULL;
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(GBytes) answer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;

	REQUIRE_SERVER();
	ensure_session();
	/* web.max_request_kb is 16 in this test's config */
	big = g_strnfill(64 * 1024, 'a');
	form = g_strconcat("room=%21weekend%3Alattice.demo&body=", big, NULL);
	r = post_csrf("/send", form);
	g_assert_cmpuint(r->status, ==, 413);

	/* a chunked body (no declared length) is refused too */
	url = g_strconcat(server.origin, "/send", NULL);
	msg = soup_message_new("POST", url);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "Cookie", server.cookie);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "X-CSRF-Token", server.csrf);
	stream = g_memory_input_stream_new_from_data(g_strdup(form), (gssize)strlen(form), g_free);
	soup_message_set_request_body(msg, "application/x-www-form-urlencoded", stream, -1);
	answer = soup_session_send_and_read(server.session, msg, NULL, &error);
	if (error == NULL)
		g_assert_cmpuint(soup_message_get_status(msg), ==, 413);
	else
		/* the server closed the connection instead of reading it: also a refusal */
		g_clear_error(&error);

	/* the oversized text never reached the room */
	{
		g_autoptr(Reply) timeline = request("GET", "/timeline?room=%21weekend%3Alattice.demo", NULL, TRUE, NULL);

		g_assert_null(strstr(timeline->body, "aaaaaaaaaaaaaaaa"));
	}
}

/* The strict headers on every kind of answer. */
static void
test_security_headers(void)
{
	static const gchar *const paths[] = { "/", "/static/htmx.min.js", "/theme.css", "/rooms", "/nowhere", NULL };
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	for (i = 0; paths[i] != NULL; i++)
	{
		g_autoptr(Reply) r = request("GET", paths[i], NULL, i % 2 == 0, NULL);
		const gchar *csp = soup_message_headers_get_one(r->headers, "Content-Security-Policy");

		g_assert_nonnull(csp);
		g_assert_nonnull(strstr(csp, "script-src 'self'"));
		g_assert_nonnull(strstr(csp, "default-src 'none'"));
		g_assert_null(strstr(csp, "unsafe-inline"));
		g_assert_null(strstr(csp, "unsafe-eval"));
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "X-Content-Type-Options"), ==, "nosniff");
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "Cache-Control"), ==, "no-store");
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "X-Frame-Options"), ==, "DENY");
	}
	/* the theme comes from the library's palette */
	{
		g_autoptr(Reply) css = request("GET", "/theme.css", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(css->body, "--window-bg-color: #"));
		g_assert_nonnull(strstr(css->body, "--accent-color: #"));
	}
	/* htmx is served from here */
	{
		g_autoptr(Reply) js = request("GET", "/static/htmx.min.js", NULL, FALSE, NULL);

		g_assert_cmpuint(js->status, ==, 200);
		g_assert_nonnull(strstr(js->body, "version:\"2.0.4\""));
	}
}

/*
 * Media: an image event gives an inline preview and its original (magic
 * bytes, not the event's claim, decide what is an image); a file is a
 * download with a header-safe name; the route takes no mxc address,
 * only an event of a room the account holds; and no session, no media.
 */
static void
test_media(void)
{
	static const gchar dev[] = "room=%21lattice-dev%3Alattice.demo";
	g_autoptr(Reply) timeline = NULL;

	REQUIRE_SERVER();
	ensure_session();

	/* the timeline links the preview and the download */
	timeline = request("GET", "/timeline?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);
	g_assert_cmpuint(timeline->status, ==, 200);
	g_assert_nonnull(strstr(timeline->body, "/media?room=%21lattice-dev%3Alattice.demo&amp;event=%24dev-09&amp;thumb=1"));
	g_assert_nonnull(strstr(timeline->body, "media-image"));
	g_assert_nonnull(strstr(timeline->body, "/media?room=%21lattice-dev%3Alattice.demo&amp;event=%24dev-12"));
	g_assert_nonnull(strstr(timeline->body, "rel=\"noopener noreferrer\""));

	/* the image, as a thumbnail and as the original */
	if (lattice_media_can_decode())
	{
		static const gchar *const suffixes[] = { "&thumb=1", "", NULL };
		guint i;

		for (i = 0; suffixes[i] != NULL; i++)
		{
			g_autofree gchar *path = g_strdup_printf("/media?%s&event=%%24dev-09%s", dev, suffixes[i]);
			g_autoptr(Reply) r = request("GET", path, NULL, TRUE, NULL);

			g_assert_cmpuint(r->status, ==, 200);
			g_assert_cmpstr(soup_message_headers_get_content_type(r->headers, NULL), ==, "image/png");
			g_assert_true(g_str_has_prefix(r->body, "\x89PNG"));
			g_assert_cmpstr(soup_message_headers_get_one(r->headers, "Content-Disposition"), ==, "inline");
			g_assert_cmpstr(soup_message_headers_get_one(r->headers, "X-Content-Type-Options"), ==, "nosniff");
			g_assert_cmpstr(soup_message_headers_get_one(r->headers, "Cache-Control"), ==, "no-store");
		}
	}

	/* a file: never inline, a name with nothing that could break a header */
	{
		g_autofree gchar *path = g_strdup_printf("/media?%s&event=%%24dev-12", dev);
		g_autoptr(Reply) r = request("GET", path, NULL, TRUE, NULL);
		const gchar *disposition;

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_cmpstr(soup_message_headers_get_content_type(r->headers, NULL), ==, "application/octet-stream");
		disposition = soup_message_headers_get_one(r->headers, "Content-Disposition");
		g_assert_nonnull(disposition);
		g_assert_true(g_str_has_prefix(disposition, "attachment; filename=\"lattice-0.2.0.tar.xz\""));
		g_assert_true(g_str_has_prefix(r->body, "\xfd" "7zXZ"));
	}

	/* a custom emoji inside a message: the mxc source becomes a same-origin
	 * URL, served only for a source that is in that event's HTML */
	{
		g_autofree gchar *lattice_emote = g_uri_escape_string(DEMO_EMOTE_LATTICE, NULL, FALSE);
		g_autofree gchar *link = g_strdup_printf("/media?room=%%21lattice-dev%%3Alattice.demo&amp;event=%%24dev-16"
		                                         "&amp;inline=%s", lattice_emote);
		g_autofree gchar *path = g_strdup_printf("/media?%s&event=%%24dev-16&inline=%s", dev, lattice_emote);
		g_autofree gchar *elsewhere = g_strdup_printf("/media?%s&event=%%24dev-09&inline=%s", dev, lattice_emote);
		g_autofree gchar *avatar = g_strdup_printf("/media?%s&event=%%24dev-16&inline=%s", dev,
		                                           "mxc%3A%2F%2Flattice.demo%2Favatar-alice");

		g_assert_nonnull(strstr(timeline->body, link));
		g_assert_null(strstr(timeline->body, "src=\"mxc://"));
		if (lattice_media_can_decode())
		{
			g_autoptr(Reply) r = request("GET", path, NULL, TRUE, NULL);

			g_assert_cmpuint(r->status, ==, 200);
			g_assert_cmpstr(soup_message_headers_get_content_type(r->headers, NULL), ==, "image/png");
		}
		{
			g_autoptr(Reply) r1 = request("GET", elsewhere, NULL, TRUE, NULL);
			g_autoptr(Reply) r2 = request("GET", avatar, NULL, TRUE, NULL);

			/* the emoji is not in $dev-09; the avatar is in no message */
			g_assert_cmpuint(r1->status, ==, 404);
			g_assert_cmpuint(r2->status, ==, 404);
		}
	}

	/* refused: a thumbnail of a file, an event the room does not have, an
	 * event of another room, a room the account does not hold, a control
	 * character, and no event at all */
	{
		static const gchar *const refused[] = {
			"/media?room=%21lattice-dev%3Alattice.demo&event=%24dev-12&thumb=1",
			"/media?room=%21lattice-dev%3Alattice.demo&event=%24nowhere",
			"/media?room=%21weekend%3Alattice.demo&event=%24dev-09",
			"/media?room=%21nowhere%3Aevil.example&event=%24dev-09",
			"/media?room=%21lattice-dev%3Alattice.demo&event=%24dev-09%0A",
			"/media?room=%21lattice-dev%3Alattice.demo&mxc=mxc%3A%2F%2Flattice.demo%2Ftimeline-redesign",
			NULL
		};
		guint i;

		for (i = 0; refused[i] != NULL; i++)
		{
			g_autoptr(Reply) r = request("GET", refused[i], NULL, TRUE, NULL);

			g_assert_cmpuint(r->status, ==, 404);
		}
	}

	/* no session, no media */
	{
		g_autofree gchar *path = g_strdup_printf("/media?%s&event=%%24dev-09&thumb=1", dev);
		g_autoptr(Reply) r = request("GET", path, NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, !=, 200);
		g_assert_false(g_str_has_prefix(r->body, "\x89PNG"));
	}
}

/*
 * Security & Privacy: the sidebar announces the waiting request; the
 * pane walks it through accept, emoji and match; one of our sessions
 * can be verified; a step without a verification or an unknown action
 * is refused; nothing on the page is a recovery secret; POSTs need the
 * CSRF token.
 */
static void
test_security(void)
{
	REQUIRE_SERVER();
	ensure_session();

	/* the sidebar's notice and link */
	{
		g_autoptr(Reply) rooms = request("GET", "/rooms", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(rooms->body, "Verify Alice Chen"));
		g_assert_nonnull(strstr(rooms->body, "hx-get=\"/security\""));
	}

	/* the pane: summary, fingerprint, the request, our sessions */
	{
		g_autoptr(Reply) pane = request("GET", "/security", NULL, TRUE, NULL);

		g_assert_cmpuint(pane->status, ==, 200);
		g_assert_nonnull(strstr(pane->body, "Security &amp; Privacy"));
		g_assert_nonnull(strstr(pane->body, "Alice Chen wants to verify you"));
		g_assert_nonnull(strstr(pane->body, "Sessions (3)"));
		g_assert_nonnull(strstr(pane->body, "LAPTOPOLD"));
		g_assert_null(strstr(pane->body, "recovery key:"));
	}

	/* without the CSRF token a step is refused and nothing moves */
	{
		g_autoptr(Reply) r = request("POST", "/verification", "action=accept", TRUE, NULL);
		g_autoptr(Reply) pane = request("GET", "/security?part=1", NULL, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
		g_assert_nonnull(strstr(pane->body, "wants to verify you"));
	}

	/* accept, compare emoji, they match */
	{
		g_autoptr(Reply) a = post_csrf("/verification", "action=accept");
		g_autoptr(Reply) b = NULL;
		g_autoptr(Reply) c = NULL;
		g_autoptr(Reply) bad = NULL;

		g_assert_cmpuint(a->status, ==, 200);
		g_assert_nonnull(strstr(a->body, "Compare emoji"));
		b = post_csrf("/verification", "action=sas");
		g_assert_nonnull(strstr(b->body, "sas-emoji"));
		g_assert_nonnull(strstr(b->body, "They match"));
		bad = post_csrf("/verification", "action=launch-missiles");
		g_assert_cmpuint(bad->status, ==, 404);
		c = post_csrf("/verification", "action=match");
		g_assert_nonnull(strstr(c->body, "Verified"));
		g_assert_nonnull(strstr(c->body, "Close"));
	}
	{
		g_autoptr(Reply) closed = post_csrf("/verification", "action=close");
		g_autoptr(Reply) again = post_csrf("/verification", "action=accept");

		g_assert_null(strstr(closed->body, "Verify Alice Chen"));
		/* nothing to act on any more */
		g_assert_cmpuint(again->status, ==, 404);
	}

	/* one of our sessions; then cancel it */
	{
		g_autoptr(Reply) v = post_csrf("/verify", "device=LAPTOPOLD");
		g_autoptr(Reply) bad = post_csrf("/verify", "device=");
		g_autoptr(Reply) cancel = NULL;

		g_assert_cmpuint(v->status, ==, 200);
		g_assert_nonnull(strstr(v->body, "They match"));
		g_assert_cmpuint(bad->status, ==, 404);
		cancel = post_csrf("/verification", "action=cancel");
		g_assert_nonnull(strstr(cancel->body, "Close"));
	}
}

/*
 * Polls: the answers are buttons that post /vote with the poll and the
 * answer, the results are <progress> bars (no inline style), a vote moves
 * the selection, an unknown answer changes nothing, and someone else's
 * poll offers no "End poll".
 */
static void
test_polls(void)
{
	static const gchar room[] = "room=%21lattice-dev%3Alattice.demo";

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) timeline = request("GET", "/timeline?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(timeline->body, "Which code name for the 0.7 release?"));
		g_assert_nonnull(strstr(timeline->body, "hx-post=\"/vote\""));
		g_assert_nonnull(strstr(timeline->body, "&quot;event&quot;:&quot;$dev-poll&quot;"));
		g_assert_nonnull(strstr(timeline->body, "<progress"));
		g_assert_null(strstr(timeline->body, "style="));
		g_assert_null(strstr(timeline->body, "End poll"));
	}
	{
		g_autofree gchar *vote = g_strdup_printf("%s&event=%%24dev-poll&key=a2", room);
		g_autofree gchar *bogus = g_strdup_printf("%s&event=%%24dev-poll&key=nope", room);
		g_autofree gchar *not_a_poll = g_strdup_printf("%s&event=%%24dev-09&key=a1", room);
		g_autoptr(Reply) r = post_csrf("/vote", vote);
		g_autoptr(Reply) r2 = NULL;
		g_autoptr(Reply) r3 = NULL;
		g_autoptr(Reply) end = NULL;
		const gchar *kestrel;

		g_assert_cmpuint(r->status, ==, 200);
		kestrel = strstr(r->body, "Kestrel");
		g_assert_nonnull(kestrel);
		/* the pressed answer is Kestrel's: aria-pressed comes before its label */
		g_assert_nonnull(g_strrstr_len(r->body, kestrel - r->body, "aria-pressed=\"true\""));
		r2 = post_csrf("/vote", bogus);
		g_assert_cmpuint(r2->status, ==, 200);
		g_assert_nonnull(strstr(r2->body, "Kestrel"));
		r3 = post_csrf("/vote", not_a_poll);
		g_assert_cmpuint(r3->status, ==, 200);
		end = post_csrf("/endpoll", vote);
		g_assert_cmpuint(end->status, ==, 200);
		g_assert_null(strstr(end->body, "ended"));
	}
	/* no CSRF token, no vote */
	{
		g_autofree gchar *vote = g_strdup_printf("%s&event=%%24dev-poll&key=a1", room);
		g_autoptr(Reply) r = request("POST", "/vote", vote, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
	}
}

/*
 * Threads: the room header links the list; the list opens a thread; the
 * thread pane's composer names its root (#thread-id) and a reply sent
 * from it lands in the thread; a root summary links the thread; bad
 * roots are refused.
 */
static void
test_threads(void)
{
	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) chat = request("GET", "/chat?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);
		g_autoptr(Reply) list = request("GET", "/threads?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(chat->body, "hx-get=\"/threads?room=%21lattice-dev%3Alattice.demo\""));
		g_assert_nonnull(strstr(chat->body, "/thread?room=%21lattice-dev%3Alattice.demo&amp;root=%24dev-11"));
		g_assert_cmpuint(list->status, ==, 200);
		g_assert_nonnull(strstr(list->body, "Threads in Lattice Dev"));
		g_assert_nonnull(strstr(list->body, "/thread?room=%21lattice-dev%3Alattice.demo&amp;root=%24dev-11"));
	}
	{
		g_autoptr(Reply) pane = request("GET", "/thread?room=%21lattice-dev%3Alattice.demo&root=%24dev-11", NULL, TRUE,
		                                NULL);
		g_autoptr(Reply) sent = NULL;
		g_autoptr(Reply) thread_rows = NULL;

		g_assert_cmpuint(pane->status, ==, 200);
		g_assert_nonnull(strstr(pane->body, "Thread in Lattice Dev"));
		g_assert_nonnull(strstr(pane->body, "id=\"thread-id\""));
		g_assert_nonnull(strstr(pane->body, "Reply in thread"));
		g_assert_nonnull(strstr(pane->body, "Back to the room"));
		sent = post_csrf("/send", "room=%21lattice-dev%3Alattice.demo&thread=%24dev-11&body=from+the+thread+test");
		g_assert_cmpuint(sent->status, ==, 200);
		thread_rows = request("GET", "/timeline?room=%21lattice-dev%3Alattice.demo&thread=%24dev-11", NULL, TRUE,
		                      NULL);
		g_assert_nonnull(strstr(thread_rows->body, "from the thread test"));
		g_assert_nonnull(strstr(thread_rows->body, "&amp;thread=%24dev-11"));
	}
	/* refused: no root, not an event id, a room the account does not hold */
	{
		static const gchar *const refused[] = {
			"/thread?room=%21lattice-dev%3Alattice.demo",
			"/thread?room=%21lattice-dev%3Alattice.demo&root=nope",
			"/thread?room=%21nowhere%3Aevil.example&root=%24dev-11",
			"/threads?room=%21nowhere%3Aevil.example",
			NULL
		};
		guint i;

		for (i = 0; refused[i] != NULL; i++)
		{
			g_autoptr(Reply) r = request("GET", refused[i], NULL, TRUE, NULL);

			g_assert_cmpuint(r->status, ==, 404);
		}
	}
}

/*
 * Composer completion: the composer asks /complete as it types; a
 * mention, a command and an emoji are offered by the library; applying
 * one returns the composer with the library's text and the cursor after
 * it, counted in characters (an emoji before the trigger counts once);
 * nothing outside a trigger is offered; a position past the list, junk,
 * another room and a missing token are refused.
 */
static void
test_completion(void)
{
	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) chat = request("GET", "/chat?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(chat->body, "hx-get=\"/complete\""));
		g_assert_nonnull(strstr(chat->body, "id=\"completion\""));
	}
	{
		g_autoptr(Reply) mention = request("GET", "/complete?room=%21lattice-dev%3Alattice.demo&body=thanks+%40al&cursor=10",
		                                   NULL, TRUE, NULL);
		g_autoptr(Reply) command = request("GET", "/complete?room=%21lattice-dev%3Alattice.demo&body=%2Fme&cursor=3",
		                                   NULL, TRUE, NULL);
		g_autoptr(Reply) plain = request("GET", "/complete?room=%21lattice-dev%3Alattice.demo&body=hello&cursor=5",
		                                 NULL, TRUE, NULL);
		g_autoptr(Reply) elsewhere = request("GET", "/complete?room=%21nowhere%3Aevil.example&body=%40al", NULL, TRUE,
		                                     NULL);

		g_assert_cmpuint(mention->status, ==, 200);
		g_assert_nonnull(strstr(mention->body, "Alice Chen"));
		g_assert_nonnull(strstr(mention->body, "hx-post=\"/complete/apply\""));
		g_assert_nonnull(strstr(command->body, "/me"));
		g_assert_null(strstr(plain->body, "suggestion"));
		g_assert_cmpuint(elsewhere->status, ==, 404);
	}
	/* apply: the library's text, the cursor in characters */
	{
		/* "🎉 :thumbsu" + " and more", the cursor after "thumbsu" (10 characters) */
		g_autoptr(Reply) r = post_csrf("/complete/apply",
		                               "room=%21lattice-dev%3Alattice.demo&key=0&cursor=10"
		                               "&body=%F0%9F%8E%89+%3Athumbsu+and+more");
		g_autoptr(Reply) m = post_csrf("/complete/apply",
		                               "room=%21lattice-dev%3Alattice.demo&key=0&cursor=10&body=thanks+%40al");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "\xf0\x9f\x8e\x89 \xf0\x9f\x91\x8d"));
		g_assert_nonnull(strstr(r->body, "and more"));
		g_assert_nonnull(strstr(r->body, "data-cursor=\"4\""));
		g_assert_nonnull(strstr(m->body, "thanks @alice:lattice.demo"));
	}
	/* refused or harmless */
	{
		g_autoptr(Reply) past = post_csrf("/complete/apply",
		                                  "room=%21lattice-dev%3Alattice.demo&key=7&cursor=10&body=thanks+%40al");
		g_autoptr(Reply) junk = post_csrf("/complete/apply",
		                                  "room=%21lattice-dev%3Alattice.demo&key=-1&cursor=10&body=thanks+%40al");
		g_autoptr(Reply) huge = post_csrf("/complete/apply",
		                                  "room=%21lattice-dev%3Alattice.demo&key=0&cursor=99999&body=thanks+%40al");
		g_autoptr(Reply) no_csrf = request("POST", "/complete/apply",
		                                   "room=%21lattice-dev%3Alattice.demo&key=0&cursor=10&body=thanks+%40al", TRUE,
		                                   NULL);

		/* a position past the list: the text comes back unchanged */
		g_assert_cmpuint(past->status, ==, 200);
		g_assert_nonnull(strstr(past->body, "thanks @al<"));
		g_assert_cmpuint(junk->status, ==, 404);
		/* a cursor past the end is the end */
		g_assert_nonnull(strstr(huge->body, "thanks @alice:lattice.demo"));
		g_assert_cmpuint(no_csrf->status, ==, 403);
	}
}

/*
 * Room settings: the header links them; the pane shows the room as the
 * library has it, with forms for what the account may change and
 * confirmations before encryption and leaving; a change is the
 * library's (the demo saves a notification level and refuses room
 * changes with its message); junk values, unknown actions, other rooms
 * and a missing token are refused.
 */
static void
test_room_settings(void)
{
	static const gchar room[] = "room=%21lattice-dev%3Alattice.demo";

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) chat = request("GET", "/chat?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);
		g_autoptr(Reply) pane = request("GET", "/room-settings?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(chat->body, "hx-get=\"/room-settings?room=%21lattice-dev%3Alattice.demo\""));
		g_assert_cmpuint(pane->status, ==, 200);
		g_assert_nonnull(strstr(pane->body, "Settings: Lattice Dev"));
		g_assert_nonnull(strstr(pane->body, "#lattice-dev:lattice.demo"));
		g_assert_nonnull(strstr(pane->body, "Members (6)"));
		g_assert_nonnull(strstr(pane->body, "hx-post=\"/room/notify\""));
		g_assert_nonnull(strstr(pane->body, "hx-confirm=\"Leave this room?"));
		g_assert_nonnull(strstr(pane->body, "it cannot be turned off"));
	}
	{
		g_autofree gchar *mute = g_strdup_printf("%s&value=mute", room);
		g_autofree gchar *topic = g_strdup_printf("%s&value=a+new+topic", room);
		g_autoptr(Reply) a = post_csrf("/room/notify", mute);
		g_autoptr(Reply) b = post_csrf("/room/topic", topic);

		g_assert_cmpuint(a->status, ==, 200);
		g_assert_nonnull(strstr(a->body, "Notifications saved."));
		/* the <option> for mute carries "selected", whatever the attribute order */
		{
			const gchar *at = strstr(a->body, "value=\"mute\"");
			const gchar *open;
			const gchar *close;
			g_autofree gchar *tag = NULL;

			g_assert_nonnull(at);
			open = g_strrstr_len(a->body, at - a->body, "<option");
			close = strchr(at, '>');
			g_assert_nonnull(open);
			g_assert_nonnull(close);
			tag = g_strndup(open, (gsize)(close - open));
			g_assert_nonnull(strstr(tag, "selected"));
		}
		/* the demo refuses room changes: the library's message, no crash */
		g_assert_cmpuint(b->status, ==, 200);
		g_assert_nonnull(strstr(b->body, "demo"));
	}
	{
		g_autofree gchar *bad_level = g_strdup_printf("%s&value=loud", room);
		g_autofree gchar *bad_rule = g_strdup_printf("%s&value=restricted", room);
		g_autoptr(Reply) r1 = post_csrf("/room/notify", bad_level);
		g_autoptr(Reply) r2 = post_csrf("/room/join-rule", bad_rule);
		g_autoptr(Reply) r3 = post_csrf("/room/name", "room=%21nowhere%3Aevil.example&value=x");
		g_autoptr(Reply) r4 = post_csrf("/room/name", room);
		g_autoptr(Reply) r5 = request("POST", "/room/leave", room, TRUE, NULL);
		g_autoptr(Reply) r6 = request("GET", "/room-settings?room=%21nowhere%3Aevil.example", NULL, TRUE, NULL);

		g_assert_cmpuint(r1->status, ==, 404);
		g_assert_cmpuint(r2->status, ==, 404);
		g_assert_cmpuint(r3->status, ==, 404);
		g_assert_cmpuint(r4->status, ==, 404);
		g_assert_cmpuint(r5->status, ==, 403);
		g_assert_cmpuint(r6->status, ==, 404);
	}
	/* back to the default for the cases after this one */
	{
		g_autofree gchar *level = g_strdup_printf("%s&value=default", room);
		g_autoptr(Reply) r = post_csrf("/room/notify", level);

		g_assert_cmpuint(r->status, ==, 200);
	}
}

/* Logging out ends the session. */
static void
test_logout(void)
{
	g_autoptr(Reply) out = NULL;
	g_autoptr(Reply) after = NULL;

	REQUIRE_SERVER();
	ensure_session();
	out = post_csrf("/logout", "");
	g_assert_cmpuint(out->status, ==, 200);
	g_assert_nonnull(strstr(soup_message_headers_get_one(out->headers, "Set-Cookie"), "Max-Age=0"));
	after = request("GET", "/rooms", NULL, TRUE, NULL);
	g_assert_cmpuint(after->status, ==, 401);
	g_clear_pointer(&server.cookie, g_free);
	g_clear_pointer(&server.csrf, g_free);
}

/*
 * The room list in groups: a heading per group ("▾ Favourites"); POST
 * /groups/toggle collapses one (its rooms leave the list, its heading
 * says how many it holds) and expands it again; a group that is not one
 * is a 404, and without the CSRF token it is refused.
 */
static void
test_room_groups(void)
{
	g_autoptr(Reply) list = request("GET", "/rooms", NULL, TRUE, NULL);
	g_autofree gchar *form = pair("key", "m.lowpriority");

	g_assert_cmpuint(list->status, ==, 200);
	g_assert_nonnull(strstr(list->body, "\xe2\x96\xbe Favourites"));
	g_assert_nonnull(strstr(list->body, "Release notes"));
	{
		g_autoptr(Reply) folded = post_csrf("/groups/toggle", form);

		g_assert_cmpuint(folded->status, ==, 200);
		g_assert_nonnull(strstr(folded->body, "\xe2\x96\xb8 Low priority \xc2\xb7 1"));
		g_assert_null(strstr(folded->body, "Release notes"));
	}
	{
		g_autoptr(Reply) open = post_csrf("/groups/toggle", form);

		g_assert_nonnull(strstr(open->body, "\xe2\x96\xbe Low priority"));
		g_assert_nonnull(strstr(open->body, "Release notes"));
	}
	{
		g_autoptr(Reply) junk = post_csrf("/groups/toggle", "key=%3Cscript%3E");
		g_autoptr(Reply) no_token = request("POST", "/groups/toggle", form, TRUE, NULL);

		g_assert_cmpuint(junk->status, ==, 404);
		g_assert_cmpuint(no_token->status, ==, 403);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	gint status;

	g_test_init(&argc, &argv, NULL);
#ifdef LATTICE_TEST_WEB
	if (!start_server())
		g_error("the web frontend did not print its address");
#endif
	g_test_add_func("/web/auth-required", test_auth_required);
	g_test_add_func("/web/wrong-token", test_wrong_token);
	g_test_add_func("/web/session-cookie", test_session_cookie);
	g_test_add_func("/web/csrf", test_csrf);
	g_test_add_func("/web/host-check", test_host_check);
	g_test_add_func("/web/send-roundtrip", test_send_roundtrip);
	g_test_add_func("/web/sanitized-output", test_sanitized_output);
	g_test_add_func("/web/size-limit", test_size_limit);
	g_test_add_func("/web/security-headers", test_security_headers);
	g_test_add_func("/web/media", test_media);
	g_test_add_func("/web/security", test_security);
	g_test_add_func("/web/polls", test_polls);
	g_test_add_func("/web/threads", test_threads);
	g_test_add_func("/web/completion", test_completion);
	g_test_add_func("/web/room-settings", test_room_settings);
	g_test_add_func("/web/room-groups", test_room_groups);
	g_test_add_func("/web/logout", test_logout);
	status = g_test_run();
	stop_server();
	return status;
}
