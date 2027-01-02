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
 *     only magic-checked images are shown inline;
 *   - the panes GTK has: the dashboard and room info (every widget kind,
 *     charts as the library's SVG), the query pane and quick search, the
 *     AI pane (the double confirmation, the streamed answer), message
 *     actions, pins, uploads, polls and export: each needs the session,
 *     CSRF and our Origin, and hostile text comes back escaped.
 *
 * Hermetic: the server binds loopback only, the demo account never
 * leaves the machine, HOME and XDG are the private ones `make tests`
 * gives every binary.  Without WEB=1 every case is skipped.
 */

#include <lattice.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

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

/* web.max_upload_mb of the next server started */
static guint server_upload_mb = 1;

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
#ifdef __linux__
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
}

/* The server's runtime directory, where an upload waits in a private file. */
static gchar *
runtime_dir(void)
{
	return g_build_filename(g_get_tmp_dir(), "web-test-run", NULL);
}

/* which of the demo's pickers is open from the start ("1", "cards") */
static const gchar *demo_picker = "1";

/* Reads the printed address and token (bounded: 20 s); @extra is more
 * config (YAML sections the base config does not have), or NULL. */
static gboolean
start_server(
	const gchar *extra
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *runtime = NULL;
	g_autoptr(GDataInputStream) out = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	gint64 deadline;

	config = g_build_filename(g_get_tmp_dir(), "web-test.yaml", NULL);
	/* AI on, every provider remote (Claude), summaries allowed in encrypted
	 * rooms too: the confirmation steps; the echo backend answers (the
	 * demo only), so nothing leaves the machine */
	text = g_strdup_printf("web:\n  port: 0\n  max_request_kb: 16\n  max_upload_mb: %u\n"
	                       "ai:\n  enabled: true\n"
	                       "  unencrypted:\n    provider: claude\n"
	                       "  encrypted:\n    provider: claude\n"
	                       "  features:\n    summarize:\n      encrypted: true\n", server_upload_mb);
	g_assert_true(g_file_set_contents(config, text, -1, NULL));
	if (extra != NULL)
	{
		g_autofree gchar *base = NULL;
		g_autofree gchar *joined = NULL;

		g_assert_true(g_file_get_contents(config, &base, NULL, NULL));
		joined = g_strconcat(base, extra, NULL);
		g_assert_true(g_file_set_contents(config, joined, -1, NULL));
	}
	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDIN_PIPE);
	g_subprocess_launcher_set_child_setup(launcher, die_with_parent, NULL, NULL);
	/* its own runtime directory: assert_file_sent() reads what an upload left there */
	runtime = runtime_dir();
	g_assert_cmpint(g_mkdir_with_parents(runtime, 0700), ==, 0);
	g_subprocess_launcher_setenv(launcher, "XDG_RUNTIME_DIR", runtime, TRUE);
	/* the demo's Alice asks to verify us at start (/web/security) */
	g_subprocess_launcher_setenv(launcher, "LATTICE_WEB_VERIFY_REQUEST", "1", TRUE);
	/* the demo's media picker is open from the start (/web/picker) */
	g_subprocess_launcher_setenv(launcher, "LATTICE_WEB_DEMO_PICKER", demo_picker, TRUE);
	/* the AI pane's answers come from the echo backend, never a model */
	g_subprocess_launcher_setenv(launcher, "LATTICE_AI_SMOKE_ECHO", "1", TRUE);
	/* slow enough (6 pieces, 1.2 s) that /web/ai-stop can press Stop mid-answer */
	g_subprocess_launcher_setenv(launcher, "LATTICE_AI_SMOKE_ECHO_DELAY_MS", "200", TRUE);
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
	g_clear_pointer(&server.origin, g_free);
	g_clear_pointer(&server.token, g_free);
	g_clear_pointer(&server.cookie, g_free);
	g_clear_pointer(&server.csrf, g_free);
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
		g_autofree gchar *image = g_strconcat(room, "&event=%24x&key=mxc%3A%2F%2Fbad", NULL);
		g_autoptr(Reply) r = post_csrf("/react", bogus);
		g_autoptr(Reply) malformed = post_csrf("/react", image);

		g_assert_cmpuint(r->status, ==, 404);
		g_assert_cmpuint(malformed->status, ==, 404);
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
		/* a member's picture, from lattice itself, and no other */
		if (g_ascii_strcasecmp(name, "img") == 0)
		{
			g_assert_nonnull(strstr(lower, " src=\"/avatar?room="));
			g_assert_null(strstr(lower, "srcset"));
		}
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
	/* ui.code_style: the theme's look is the default */
	{
		g_autoptr(Reply) css = request("GET", "/theme.css", NULL, TRUE, NULL);

		g_assert_nonnull(strstr(css->body, lattice_code_style_get_web_css(LATTICE_CODE_STYLE_THEME)));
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

	/*
	 * an animated GIF under ui.gif_autoplay: always (the default): the
	 * preview is the original (a server thumbnail would be a still), which
	 * the browser plays; it is served inline only because its bytes are a
	 * GIF, with the same headers as any image
	 */
	{
		static const gchar alice[] = "room=%21dm-alice%3Alattice.demo";
		g_autoptr(Reply) dm = request("GET", "/timeline?room=%21dm-alice%3Alattice.demo", NULL, TRUE, NULL);
		g_autofree gchar *path = g_strdup_printf("/media?%s&event=%%24a-4g", alice);
		g_autoptr(Reply) r = NULL;

		g_assert_cmpuint(dm->status, ==, 200);
		g_assert_nonnull(strstr(dm->body, "src=\"/media?room=%21dm-alice%3Alattice.demo&amp;event=%24a-4g\""));
		g_assert_null(strstr(dm->body, "event=%24a-4g&amp;thumb=1"));
		r = request("GET", path, NULL, TRUE, NULL);
		g_assert_cmpuint(r->status, ==, 200);
		g_assert_cmpstr(soup_message_headers_get_content_type(r->headers, NULL), ==, "image/gif");
		g_assert_true(g_str_has_prefix(r->body, "GIF89a"));
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "Content-Disposition"), ==, "inline");
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "X-Content-Type-Options"), ==, "nosniff");
		g_assert_cmpstr(soup_message_headers_get_one(r->headers, "Cache-Control"), ==, "no-store");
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

/* The form of a step (@action) of the verification the pane shows now,
 * or, with @off, of another one. */
static gchar *
verification_step(
	const gchar *action,
	guint        off
){
	g_autoptr(Reply) pane = request("GET", "/security?part=1", NULL, TRUE, NULL);
	const gchar *at = strstr(pane->body, "&quot;n&quot;:&quot;");

	g_assert_nonnull(at);
	return g_strdup_printf("action=%s&n=%" G_GUINT64_FORMAT, action,
	                       g_ascii_strtoull(at + strlen("&quot;n&quot;:&quot;"), NULL, 10) + off);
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

	/* the popup is on the page, wherever it is; "Not now" to another
	 * request leaves it, and opening the pane puts it away */
	{
		g_autoptr(Reply) page = request("GET", "/", NULL, TRUE, NULL);
		g_autoptr(Reply) other = post_csrf("/verify/later", "n=4000");

		g_assert_nonnull(strstr(page->body, "Show request"));
		g_assert_nonnull(strstr(other->body, "Show request"));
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
	{
		g_autoptr(Reply) ask = request("GET", "/verify/ask", NULL, TRUE, NULL);

		g_assert_cmpuint(ask->status, ==, 200);
		g_assert_null(strstr(ask->body, "Show request"));
	}

	/* without the CSRF token a step is refused and nothing moves */
	{
		g_autoptr(Reply) r = request("POST", "/verification", "action=accept", TRUE, NULL);
		g_autoptr(Reply) pane = request("GET", "/security?part=1", NULL, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
		g_assert_nonnull(strstr(pane->body, "wants to verify you"));
	}

	/* a step names the verification its button was drawn for: without the
	 * name, or with another's, nothing moves */
	{
		g_autofree gchar *other = verification_step("accept", 1);
		g_autoptr(Reply) unnamed = post_csrf("/verification", "action=accept");
		g_autoptr(Reply) stale = post_csrf("/verification", other);

		g_assert_nonnull(strstr(unnamed->body, "wants to verify you"));
		g_assert_nonnull(strstr(stale->body, "wants to verify you"));
	}

	/* accept, compare emoji, they match */
	{
		g_autofree gchar *accept = verification_step("accept", 0);
		g_autofree gchar *sas = verification_step("sas", 0);
		g_autofree gchar *junk = verification_step("launch-missiles", 0);
		g_autofree gchar *match = verification_step("match", 0);
		g_autoptr(Reply) a = post_csrf("/verification", accept);
		g_autoptr(Reply) b = NULL;
		g_autoptr(Reply) c = NULL;
		g_autoptr(Reply) bad = NULL;

		g_assert_cmpuint(a->status, ==, 200);
		g_assert_nonnull(strstr(a->body, "Compare emoji"));
		b = post_csrf("/verification", sas);
		g_assert_nonnull(strstr(b->body, "sas-emoji"));
		g_assert_nonnull(strstr(b->body, "They match"));
		bad = post_csrf("/verification", junk);
		g_assert_cmpuint(bad->status, ==, 404);
		c = post_csrf("/verification", match);
		g_assert_nonnull(strstr(c->body, "Verified"));
		g_assert_nonnull(strstr(c->body, "Close"));
	}
	{
		g_autofree gchar *close = verification_step("close", 0);
		g_autoptr(Reply) closed = post_csrf("/verification", close);
		g_autoptr(Reply) again = post_csrf("/verification", close);

		g_assert_null(strstr(closed->body, "Verify Alice Chen"));
		/* nothing to act on any more */
		g_assert_cmpuint(again->status, ==, 404);
	}

	/* one of our sessions; then cancel it */
	{
		g_autoptr(Reply) v = post_csrf("/verify", "device=LAPTOPOLD");
		g_autoptr(Reply) bad = post_csrf("/verify", "device=");
		g_autoptr(Reply) cancel = NULL;
		g_autofree gchar *step = NULL;

		g_assert_cmpuint(v->status, ==, 200);
		g_assert_nonnull(strstr(v->body, "They match"));
		g_assert_cmpuint(bad->status, ==, 404);
		step = verification_step("cancel", 0);
		cancel = post_csrf("/verification", step);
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
		/* /threads shows the same, in the chat's place */
		{
			g_autoptr(Reply) typed = post_csrf("/send", "room=%21lattice-dev%3Alattice.demo&body=%2Fthreads");

			g_assert_cmpuint(typed->status, ==, 200);
			g_assert_nonnull(strstr(typed->body, "Threads in Lattice Dev"));
			g_assert_cmpstr(soup_message_headers_get_one(typed->headers, "HX-Retarget"), ==, "#chat");
		}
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


/* ── the panes added for parity with GTK ─────────────────────────────── */

/* A GET with the session, as htmx sends it. */
static Reply *
get(
	const gchar *path
){
	const gchar *headers[] = { "HX-Request", "true", NULL };

	return request("GET", path, NULL, TRUE, headers);
}

/*
 * wait_for:
 *
 * GETs @path until its body holds @needle (20 s at most, a short sleep
 * between tries: the work runs in the server), and returns that body.
 */
static gchar *
wait_for(
	const gchar *path,
	const gchar *needle
){
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline)
	{
		g_autoptr(Reply) r = get(path);

		if (r->status == 200 && strstr(r->body, needle) != NULL)
			return g_strdup(r->body);
		g_usleep(100 * 1000);
	}
	g_error("%s never showed %s", path, needle);
	return NULL;
}

/* The first event id in @room's timeline (data-event="$..."). */
static gchar *
first_event(
	const gchar *room_query
){
	g_autofree gchar *path = g_strdup_printf("/timeline?%s", room_query);
	g_autoptr(Reply) r = get(path);
	const gchar *at = strstr(r->body, "data-event=\"$");
	const gchar *end;

	g_assert_nonnull(at);
	at += strlen("data-event=\"");
	end = strchr(at, '"');
	g_assert_nonnull(end);
	return g_strndup(at, (gsize)(end - at));
}

/* What a hostile string must never produce in a page. */
static void
assert_inert(
	const gchar *body
){
	static const gchar *const live[] = { "<script>alert", "<img src=x onerror", "onerror=alert(1)>", "<svg onload",
	                                     "href=\"javascript:", "src=\"javascript:", NULL };
	guint i;

	for (i = 0; live[i] != NULL; i++)
	{
		if (strstr(body, live[i]) != NULL)
			g_error("a page holds %s", live[i]);
	}
}

/* Every new pane needs the session; every new POST the CSRF token and our Origin. */
static void
test_panes_guarded(void)
{
	static const gchar *const pages[] = { "/dashboard", "/room/info?room=%21weekend%3Alattice.demo", "/query",
	                                      "/query/quick?q=hike", "/ai", "/pins?room=%21weekend%3Alattice.demo",
	                                      "/message?room=%21weekend%3Alattice.demo&event=%24w-1",
	                                      "/copy?room=%21weekend%3Alattice.demo&event=%24w-1&format=plain",
	                                      "/source?room=%21weekend%3Alattice.demo&event=%24w-1",
	                                      "/forward?room=%21weekend%3Alattice.demo&event=%24w-1",
	                                      "/poll/new?room=%21weekend%3Alattice.demo",
	                                      "/export?room=%21weekend%3Alattice.demo", "/export/download?id=00",
	                                      "/held", "/gate", NULL };
	static const gchar *const posts[] = { "/dashboard/add", "/dashboard/move", "/dashboard/remove", "/dashboard/board",
	                                      "/room/info/add", "/room/info/remove", "/room/info/pin", "/widget/activate",
	                                      "/query/run", "/query/cancel", "/query/history", "/query/save",
	                                      "/query/pin", "/query/open", "/ai/run", "/ai/confirm", "/ai/stop",
	                                      "/ai/insert", "/pin", "/forward", "/report", "/remove", "/upload",
	                                      "/poll/create", "/export", "/retry-decrypt", "/query/folder",
	                                      "/send/anyway", "/held", "/retry", "/discard", "/identity", "/read", NULL };
	static const gchar form[] = "room=%21weekend%3Alattice.demo&event=%24w-1&q=hike&feature=summarize&step=0"
	                            "&answer=accept&name=x&board=home&type=matrix.inbox&question=q&answers=a%0Ab&format=org";
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	for (i = 0; pages[i] != NULL; i++)
	{
		g_autoptr(Reply) r = request("GET", pages[i], NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_null(strstr(r->body, "Weekend"));
	}
	for (i = 0; posts[i] != NULL; i++)
	{
		const gchar *evil[] = { "X-CSRF-Token", server.csrf, "Origin", "http://evil.example", NULL };
		const gchar *cross[] = { "X-CSRF-Token", server.csrf, "Sec-Fetch-Site", "cross-site", NULL };
		const gchar *csrf_only[] = { "X-CSRF-Token", server.csrf, NULL };
		g_autoptr(Reply) no_session = request("POST", posts[i], form, FALSE, csrf_only);
		g_autoptr(Reply) no_token = request("POST", posts[i], form, TRUE, NULL);
		g_autoptr(Reply) bad_origin = request("POST", posts[i], form, TRUE, evil);
		g_autoptr(Reply) cross_site = request("POST", posts[i], form, TRUE, cross);

		g_assert_cmpuint(no_session->status, ==, 401);
		g_assert_cmpuint(no_token->status, ==, 403);
		g_assert_cmpuint(bad_origin->status, ==, 403);
		g_assert_cmpuint(cross_site->status, ==, 403);
	}
	/* ids from nowhere are refused, never acted on */
	{
		g_autoptr(Reply) a = get("/room/info?room=%21nowhere%3Aevil.example");
		g_autoptr(Reply) b = get("/message?room=%21weekend%3Alattice.demo&event=%24nothing");
		g_autoptr(Reply) c = get("/copy?room=%21weekend%3Alattice.demo&event=%24w-1&format=rtf");
		g_autoptr(Reply) d = post_csrf("/query/open", "room=%21nowhere%3Aevil.example&event=%24x");
		g_autoptr(Reply) e = post_csrf("/widget/activate", "scope=board&id=home&widget=inbox&what=item&key=99999");

		g_assert_cmpuint(a->status, ==, 404);
		g_assert_cmpuint(b->status, ==, 404);
		g_assert_cmpuint(c->status, ==, 404);
		g_assert_cmpuint(d->status, ==, 404);
		g_assert_cmpuint(e->status, ==, 404);
	}
}

/* The dashboard: boards, widgets, add, move, remove, a widget's action, room info. */
static void
test_dashboard(void)
{
	g_autofree gchar *board = NULL;
	g_autofree gchar *vals = NULL;

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) r = get("/dashboard");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "id=\"dashboard\""));
		g_assert_nonnull(strstr(r->body, "widget-grid"));
		g_assert_nonnull(strstr(r->body, "Unread rooms"));
		g_assert_nonnull(strstr(r->body, "hx-post=\"/dashboard/add\""));
		g_assert_null(strstr(r->body, " style="));
	}
	/* the shown widgets load and refresh: the unread list fills in */
	board = wait_for("/dashboard?board=home&part=1", "widget-act");
	/* a hostile board name comes back as text */
	{
		g_autoptr(Reply) r = post_csrf("/dashboard/board", "name=%3Cscript%3Ealert(1)%3C%2Fscript%3E");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "&lt;script&gt;alert(1)&lt;/script&gt;"));
		assert_inert(r->body);
	}
	{
		g_autoptr(Reply) back = get("/dashboard?board=home");

		g_assert_cmpuint(back->status, ==, 200);
	}
	/* add, move, remove */
	{
		g_autoptr(Reply) add = post_csrf("/dashboard/add", "board=home&type=matrix.inbox");
		g_autoptr(Reply) bad = post_csrf("/dashboard/add", "board=home&type=no.such.type");
		g_autoptr(Reply) move = post_csrf("/dashboard/move", "board=home&widget=inbox&dx=1&dy=0");
		g_autoptr(Reply) far = post_csrf("/dashboard/move", "board=home&widget=inbox&dx=5&dy=0");
		g_autoptr(Reply) gone = post_csrf("/dashboard/remove", "board=home&widget=no-such-widget");

		g_assert_cmpuint(add->status, ==, 200);
		g_assert_nonnull(strstr(add->body, "Widget added."));
		g_assert_cmpuint(bad->status, ==, 200);
		g_assert_null(strstr(bad->body, "Widget added."));
		g_assert_cmpuint(move->status, ==, 200);
		g_assert_cmpuint(far->status, ==, 404);
		g_assert_cmpuint(gone->status, ==, 404);
	}
	/* an item's action, found again on the server by position: a room opens */
	{
		const gchar *at = strstr(board, "hx-post=\"/widget/activate\"");
		const gchar *v;
		const gchar *end;
		g_autoptr(GString) form = g_string_new(NULL);
		g_autoptr(Reply) r = NULL;

		g_assert_nonnull(at);
		/* the button's hx-vals, from its own tag */
		v = g_strrstr_len(board, at - board, "<button");
		g_assert_nonnull(v);
		v = strstr(v, "hx-vals=\"");
		g_assert_nonnull(v);
		v += strlen("hx-vals=\"");
		end = strchr(v, '"');
		vals = g_strndup(v, (gsize)(end - v));
		{
			g_autoptr(JsonParser) parser = json_parser_new();
			JsonObject *object;
			GList *members;
			GList *l;
			g_autoptr(GString) unescaped = g_string_new(vals);

			g_string_replace(unescaped, "&quot;", "\"", 0);
			g_assert_true(json_parser_load_from_data(parser, unescaped->str, -1, NULL));
			object = json_node_get_object(json_parser_get_root(parser));
			members = json_object_get_members(object);
			for (l = members; l != NULL; l = l->next)
			{
				g_autofree gchar *escaped = g_uri_escape_string(json_object_get_string_member(object, l->data), NULL,
				                                                FALSE);

				g_string_append_printf(form, "%s%s=%s", form->len > 0 ? "&" : "", (const gchar *)l->data, escaped);
			}
			g_list_free(members);
		}
		r = post_csrf("/widget/activate", form->str);
		g_assert_cmpuint(r->status, ==, 200);
		g_assert_true(strstr(r->body, "id=\"chat\"") != NULL);
	}
	/* room info: the facts, the entries as panes, the widgets with Add */
	{
		g_autoptr(Reply) r = get("/room/info?room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) add = post_csrf("/room/info/add", "room=%21weekend%3Alattice.demo&type=matrix.files");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "About Weekend plans"));
		g_assert_nonnull(strstr(r->body, "hx-get=\"/threads?room=%21weekend%3Alattice.demo\""));
		g_assert_nonnull(strstr(r->body, "hx-get=\"/pins?room=%21weekend%3Alattice.demo\""));
		g_assert_nonnull(strstr(r->body, "hx-post=\"/room/info/add\""));
		g_assert_cmpuint(add->status, ==, 200);
	}
}

/* The query pane: run, a table and an SVG chart with escaped labels, open a row; quick search. */
static void
test_query(void)
{
	static const gchar hostile[] = "qmark <img src=x onerror=alert(1)><script>alert(1)</script>";
	/* messages | filter contains(body, "qmark", TRUE) | summarize n = count(), by: {body} | chart bar, x: body, y: n */
	static const gchar chart_query[] =
		"q=messages%20%7C%20filter%20contains%28body%2C%20%22qmark%22%2C%20TRUE%29%20%7C%20summarize%20n%20%3D%20"
		"count%28%29%2C%20by%3A%20%7Bbody%7D%20%7C%20chart%20bar%2C%20x%3A%20body%2C%20y%3A%20n";
	g_autofree gchar *escaped = g_uri_escape_string(hostile, NULL, FALSE);
	g_autofree gchar *send = NULL;
	g_autofree gchar *result = NULL;

	REQUIRE_SERVER();
	ensure_session();
	send = g_strdup_printf("room=%%21weekend%%3Alattice.demo&body=%s", escaped);
	{
		g_autoptr(Reply) r = post_csrf("/send", send);

		g_assert_cmpuint(r->status, ==, 200);
	}
	{
		g_autoptr(Reply) page = get("/query");
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

		g_assert_cmpuint(page->status, ==, 200);
		g_assert_nonnull(strstr(page->body, "id=\"query-form\""));
		/* the message reaches the search index on its own thread: run until it is there */
		while (result == NULL || strstr(result, "qmark") == NULL)
		{
			g_autoptr(Reply) run = post_csrf("/query/run", chart_query);

			g_assert_cmpuint(run->status, ==, 200);
			g_free(result);
			result = wait_for("/query?part=1", "data-state=\"done\"");
			g_assert_true(g_get_monotonic_time() < deadline);
			if (strstr(result, "qmark") == NULL)
				g_usleep(200 * 1000);
		}
	}
	/* the chart is the library's SVG; the hostile label is text in it */
	g_assert_nonnull(strstr(result, "<svg xmlns=\"http://www.w3.org/2000/svg\" class=\"widget-chart bar\""));
	g_assert_nonnull(strstr(result, "qmark &lt;img"));
	assert_inert(result);
	g_assert_null(strstr(result, " style="));
	/* quick search: the hostile message, escaped, with Open */
	{
		g_autofree gchar *quick = wait_for("/query/quick?q=qmark", "quick-list");

		g_assert_nonnull(strstr(quick, "qmark &lt;img src=x onerror=alert(1)&gt;"));
		g_assert_nonnull(strstr(quick, "hx-post=\"/query/open\""));
		assert_inert(quick);
	}
	{
		g_autoptr(Reply) empty = get("/query/quick?q=");
		g_autoptr(Reply) bad = post_csrf("/query/run", "q=messages+%7C+%7C+nonsense+(");

		g_assert_cmpuint(empty->status, ==, 200);
		g_assert_null(strstr(empty->body, "quick-list"));
		g_assert_cmpuint(bad->status, ==, 200);
	}
	{
		g_autofree gchar *failed = wait_for("/query?part=1", "data-state=\"error\"");

		g_assert_nonnull(strstr(failed, "query-error"));
	}
	/* a result row opens the room at its message */
	{
		g_autoptr(Reply) open = post_csrf("/query/open", "room=%21weekend%3Alattice.demo&event=%24w-1");

		g_assert_cmpuint(open->status, ==, 200);
		g_assert_nonnull(strstr(open->body, "data-focus=\"$w-1\""));
		g_assert_nonnull(strstr(open->body, "data-event=\"$w-1\""));
	}
	/* save and pin need a name */
	{
		g_autoptr(Reply) save = post_csrf("/query/save", "q=messages&name=");
		g_autoptr(Reply) pin = post_csrf("/query/pin", "q=messages+%7C+limit+5&name=Latest");

		g_assert_nonnull(strstr(save->body, "Give it a name first."));
		g_assert_nonnull(strstr(pin->body, "Pinned to the dashboard."));
	}
	/* a smart folder: saved from the editor (checked by the library),
	 * listed in the room list as a link, opened (its query run) */
	{
		g_autoptr(Reply) bad = post_csrf("/query/folder", "q=rooms&name=Rooms");
		g_autoptr(Reply) saved = post_csrf("/query/folder", "q=messages+%7C+filter+contains%28body%2C+%22trail%22%29"
		                                                   "&name=Hikes");
		g_autoptr(Reply) rooms = get("/rooms");
		g_autoptr(Reply) missing = get("/query?folder=nope");
		g_autofree gchar *opened = NULL;

		g_assert_cmpuint(bad->status, ==, 200);
		g_assert_null(strstr(bad->body, "Saved as a smart folder"));
		g_assert_cmpuint(saved->status, ==, 200);
		g_assert_nonnull(strstr(saved->body, "Saved as a smart folder"));
		g_assert_nonnull(strstr(rooms->body, "hx-get=\"/query?folder=hikes\""));
		g_assert_cmpuint(missing->status, ==, 404);
		{
			g_autoptr(Reply) open = get("/query?folder=hikes");

			g_assert_cmpuint(open->status, ==, 200);
			g_assert_nonnull(strstr(open->body, "contains(body, &quot;trail&quot;)"));
		}
		/* the run's rows, in the result part */
		opened = wait_for("/query?part=1", "The trail, from last year");
	}
}

/* AI: a remote provider asks once; an encrypted room twice, in order; the answer streams in as text. */
static void
test_ai(void)
{
	g_autofree gchar *event = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *done = NULL;

	REQUIRE_SERVER();
	ensure_session();
	if (!lattice_ai_is_supported())
	{
		g_autoptr(Reply) r = get("/ai");

		g_assert_cmpuint(r->status, ==, 200);
		g_test_skip("built without AI");
		return;
	}
	/* the encrypted DM with Alice: two steps, the second the loud one */
	event = first_event("room=%21dm-alice%3Alattice.demo");
	{
		g_autofree gchar *escaped = g_uri_escape_string(event, NULL, FALSE);

		form = g_strdup_printf("feature=summarize&room=%%21dm-alice%%3Alattice.demo&event=%s", escaped);
	}
	{
		g_autoptr(Reply) r = post_csrf("/ai/run", form);

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "data-state=\"confirm\""));
		g_assert_nonnull(strstr(r->body, "Step 1 of 2"));
		g_assert_null(strstr(r->body, "ai-answer"));
	}
	/* skipping to the second step is refused, and changes nothing */
	{
		g_autoptr(Reply) skip = post_csrf("/ai/confirm", "step=1&answer=accept");
		g_autoptr(Reply) still = get("/ai?part=1");

		g_assert_cmpuint(skip->status, ==, 404);
		g_assert_nonnull(strstr(still->body, "Step 1 of 2"));
	}
	/* cancel at any step: nothing sent */
	{
		g_autoptr(Reply) first = post_csrf("/ai/confirm", "step=0&answer=accept");
		g_autoptr(Reply) cancel = NULL;

		g_assert_nonnull(strstr(first->body, "Step 2 of 2"));
		g_assert_nonnull(strstr(first->body, "ARE YOU REALLY SURE!?"));
		cancel = post_csrf("/ai/confirm", "step=1&answer=cancel");
		g_assert_nonnull(strstr(cancel->body, "Nothing was sent."));
		g_assert_null(strstr(cancel->body, "Echo backend"));
	}
	/* both steps: the agreement is kept and the answer comes */
	{
		g_autoptr(Reply) again = post_csrf("/ai/run", form);
		g_autoptr(Reply) a = post_csrf("/ai/confirm", "step=0&answer=accept");
		g_autoptr(Reply) b = post_csrf("/ai/confirm", "step=1&answer=accept");

		g_assert_nonnull(strstr(again->body, "Step 1 of 2"));
		g_assert_nonnull(strstr(a->body, "Step 2 of 2"));
		g_assert_cmpuint(b->status, ==, 200);
		g_assert_null(strstr(b->body, "data-state=\"confirm\""));
	}
	done = wait_for("/ai?part=1", "data-state=\"done\"");
	/* the answer is text: its apostrophe escaped, inside the <pre> */
	g_assert_nonnull(strstr(done, "<pre id=\"ai-answer\""));
	g_assert_nonnull(strstr(done, "Echo backend"));
	g_assert_nonnull(strstr(done, "data-copy=\"ai-answer\""));
	g_assert_nonnull(strstr(done, "hx-post=\"/ai/insert\""));
	assert_inert(done);
	/* agreed once: the same request runs without asking */
	{
		g_autoptr(Reply) r = post_csrf("/ai/run", form);

		g_assert_null(strstr(r->body, "data-state=\"confirm\""));
	}
	g_free(wait_for("/ai?part=1", "data-state=\"done\""));
	/* insert puts the answer in the composer, sends nothing */
	{
		g_autoptr(Reply) r = post_csrf("/ai/insert", "room=%21dm-alice%3Alattice.demo");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "id=\"composer-text\""));
		g_assert_nonnull(strstr(r->body, "Echo backend"));
	}
	/* features the browser does not offer, and unknown ones */
	{
		g_autoptr(Reply) a = post_csrf("/ai/run", "feature=describe_image&room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) b = post_csrf("/ai/run", "feature=call_notes&room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) c = post_csrf("/ai/run", "feature=%3Cscript%3E");

		g_assert_cmpuint(a->status, ==, 404);
		g_assert_cmpuint(b->status, ==, 404);
		g_assert_cmpuint(c->status, ==, 404);
	}
	/* a feature the policy refuses: the library's reason, nothing asked */
	{
		g_autoptr(Reply) r = post_csrf("/ai/run", "feature=summarize_range&room=%21dm-alice%3Alattice.demo&since=1d");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_null(strstr(r->body, "data-state=\"confirm\""));
		g_assert_null(strstr(r->body, "Echo backend"));
	}
}

/* A message's page, copy as, source, forward, pin, remove, report. */
static void
test_message_actions(void)
{
	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) r = get("/message?room=%21weekend%3Alattice.demo&event=%24w-1");
		g_autoptr(Reply) chat = get("/chat?room=%21weekend%3Alattice.demo");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, "Reply in thread"));
		g_assert_nonnull(strstr(r->body, "Copy as Markdown"));
		g_assert_nonnull(strstr(r->body, "View source"));
		g_assert_nonnull(strstr(r->body, "hx-post=\"/report\""));
		g_assert_nonnull(strstr(chat->body, "hx-get=\"/message?room=%21weekend%3Alattice.demo&amp;event=%24w-1\""));
		g_assert_nonnull(strstr(chat->body, "hx-post=\"/upload\""));
		g_assert_nonnull(strstr(chat->body, "hx-encoding=\"multipart/form-data\""));
	}
	/* an undecryptable message offers Retry decryption (the demo has no
	 * account, so there is nothing to ask); a readable one does not; the
	 * room list shows the demo's direct chats' presence */
	{
		g_autoptr(Reply) utd = get("/message?room=%21dm-bob%3Alattice.demo&event=%24b-3");
		g_autoptr(Reply) plain = get("/message?room=%21weekend%3Alattice.demo&event=%24w-1");
		g_autoptr(Reply) retry = post_csrf("/retry-decrypt", "room=%21dm-bob%3Alattice.demo&event=%24b-3");
		g_autoptr(Reply) wrong = post_csrf("/retry-decrypt", "room=%21weekend%3Alattice.demo&event=%24w-1");
		g_autoptr(Reply) rooms = get("/rooms");

		g_assert_cmpuint(utd->status, ==, 200);
		g_assert_nonnull(strstr(utd->body, "hx-post=\"/retry-decrypt\""));
		g_assert_null(strstr(plain->body, "/retry-decrypt"));
		g_assert_cmpuint(retry->status, ==, 200);
		g_assert_nonnull(strstr(retry->body, "Nothing to retry"));
		g_assert_cmpuint(wrong->status, ==, 404);
		g_assert_cmpuint(rooms->status, ==, 200);
		g_assert_nonnull(strstr(rooms->body, "class=\"presence online\""));
		g_assert_nonnull(strstr(rooms->body, "title=\"Online \xc2\xb7 Out on the trail\""));
		g_assert_nonnull(strstr(rooms->body, "class=\"presence away\""));
	}
	{
		g_autoptr(Reply) md = get("/copy?room=%21weekend%3Alattice.demo&event=%24w-1&format=markdown");
		g_autoptr(Reply) src = get("/source?room=%21weekend%3Alattice.demo&event=%24w-1");

		g_assert_cmpuint(md->status, ==, 200);
		g_assert_nonnull(strstr(md->body, "Hiking Saturday?"));
		g_assert_nonnull(strstr(md->body, "readonly"));
		g_assert_cmpuint(src->status, ==, 200);
		g_assert_nonnull(strstr(src->body, "<pre class=\"source\""));
	}
	/* hostile text in copy and source pages stays text */
	{
		g_autoptr(Reply) sent = post_csrf("/send", "room=%21weekend%3Alattice.demo&body=cmark+%3Cscript%3Ealert(1)"
		                                         "%3C%2Fscript%3E");
		g_autofree gchar *timeline = wait_for("/timeline?room=%21weekend%3Alattice.demo", "cmark");

		g_assert_cmpuint(sent->status, ==, 200);
		assert_inert(timeline);
	}
	{
		g_autoptr(Reply) picker = get("/forward?room=%21weekend%3Alattice.demo&event=%24w-1");
		g_autoptr(Reply) to_self = post_csrf("/forward", "room=%21weekend%3Alattice.demo&event=%24w-1&key="
		                                                 "%21weekend%3Alattice.demo");
		g_autoptr(Reply) to_other = post_csrf("/forward", "room=%21weekend%3Alattice.demo&event=%24w-1&key="
		                                                  "%21lattice-dev%3Alattice.demo");

		g_assert_cmpuint(picker->status, ==, 200);
		g_assert_nonnull(strstr(picker->body, "hx-post=\"/forward\""));
		g_assert_cmpuint(to_self->status, ==, 404);
		g_assert_cmpuint(to_other->status, ==, 200);
	}
	{
		g_autoptr(Reply) pin = post_csrf("/pin", "room=%21weekend%3Alattice.demo&event=%24w-1&key=1");
		g_autoptr(Reply) bad = post_csrf("/pin", "room=%21weekend%3Alattice.demo&event=%24w-1&key=2");
		g_autoptr(Reply) pins = get("/pins?room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) report = post_csrf("/report", "room=%21weekend%3Alattice.demo&event=%24w-1&reason=spam");

		g_assert_cmpuint(pin->status, ==, 200);
		g_assert_cmpuint(bad->status, ==, 404);
		g_assert_cmpuint(pins->status, ==, 200);
		g_assert_nonnull(strstr(pins->body, "id=\"pins\""));
		g_assert_cmpuint(report->status, ==, 200);
	}
	{
		g_autofree gchar *own = NULL;
		g_autoptr(GString) form = g_string_new(NULL);
		g_autoptr(Reply) removed = NULL;

		/* an own message the server knows by id (a local echo has none yet) */
		{
			gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
			g_autofree gchar *id = NULL;

			while (id == NULL)
			{
				const gchar *p;

				g_free(own);
				own = wait_for("/timeline?room=%21weekend%3Alattice.demo", "msg own");
				for (p = strstr(own, "<li"); p != NULL; p = strstr(p + 1, "<li"))
				{
					const gchar *close = strchr(p, '>');
					g_autofree gchar *tag = g_strndup(p, close != NULL ? (gsize)(close - p) : 0);
					const gchar *ev = strstr(tag, "data-event=\"$");

					if (strstr(tag, "msg own") != NULL && ev != NULL)
					{
						ev += strlen("data-event=\"");
						g_free(id);
						id = g_strndup(ev, strcspn(ev, "\""));
					}
				}
				g_assert_true(g_get_monotonic_time() < deadline);
				if (id == NULL)
					g_usleep(200 * 1000);
			}
			{
				g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);

				g_string_printf(form, "room=%%21weekend%%3Alattice.demo&event=%s&reason=oops", escaped);
			}
		}
		removed = post_csrf("/remove", form->str);
		g_assert_cmpuint(removed->status, ==, 200);
	}
}

/* the room upload() sends to */
static const gchar *upload_room = "!weekend:lattice.demo";

/* POST a multipart body (a file and fields) with the session and token. */
static guint
upload(
	const gchar  *filename,
	GBytes       *bytes,
	gboolean      with_header,
	const gchar  *csrf_field,
	gchar       **body
){
	g_autoptr(SoupMultipart) multipart = soup_multipart_new(SOUP_FORM_MIME_TYPE_MULTIPART);
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) answer = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = g_strconcat(server.origin, "/upload", NULL);

	soup_multipart_append_form_string(multipart, "room", upload_room);
	soup_multipart_append_form_string(multipart, "caption", "a caption");
	if (csrf_field != NULL)
		soup_multipart_append_form_string(multipart, "_csrf", csrf_field);
	if (bytes != NULL)
		soup_multipart_append_form_file(multipart, "file", filename, "application/octet-stream", bytes);
	msg = soup_message_new_from_multipart(url, multipart);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "Cookie", server.cookie);
	if (with_header)
		soup_message_headers_replace(soup_message_get_request_headers(msg), "X-CSRF-Token", server.csrf);
	answer = soup_session_send_and_read(server.session, msg, NULL, &error);
	if (error != NULL)
		return 0;   /* the server closed the connection: a refusal */
	if (body != NULL)
		*body = g_strndup(g_bytes_get_data(answer, NULL), g_bytes_get_size(answer));
	return soup_message_get_status(msg);
}

/*
 * assert_file_sent:
 *
 * The file @name the server handed to the library holds exactly @expected:
 * the timeline shows only the name, and once a copy of the wrong memory
 * went out under the right name and size.
 */
static void
assert_file_sent(
	const gchar *name,
	GBytes      *expected
){
	g_autofree gchar *runtime = runtime_dir();
	g_autoptr(GDir) dir = g_dir_open(runtime, 0, NULL);
	const gchar *entry;
	guint found = 0;

	g_assert_nonnull(dir);
	while ((entry = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(runtime, entry, name, NULL);
		g_autofree gchar *data = NULL;
		gsize length = 0;

		if (!g_str_has_prefix(entry, "lattice-upload-") || !g_file_get_contents(path, &data, &length, NULL))
			continue;
		g_assert_cmpmem(data, length, g_bytes_get_data(expected, NULL), g_bytes_get_size(expected));
		found++;
	}
	g_assert_cmpuint(found, ==, 1);
}

/* Uploads: larger than web.max_request_kb only on /upload, bounded by web.max_upload_mb. */
static void
test_upload(void)
{
	g_autofree gchar *data = g_strnfill(20 * 1024, 'u');
	g_autoptr(GBytes) twenty = g_bytes_new(data, strlen(data));
	g_autofree gchar *body = NULL;
	guint status;

	REQUIRE_SERVER();
	ensure_session();
	/* 20 KiB: over max_request_kb (16), under max_upload_mb (1) */
	status = upload("notes.txt", twenty, TRUE, NULL, &body);
	g_assert_cmpuint(status, ==, 200);
	g_assert_nonnull(strstr(body, "id=\"upload-notice\""));
	{
		g_autofree gchar *timeline = wait_for("/timeline?room=%21weekend%3Alattice.demo", "notes.txt");

		g_assert_nonnull(timeline);
	}
	assert_file_sent("notes.txt", twenty);
	/* every byte value, NUL first: a file is not text */
	{
		guint8 all[256];
		g_autoptr(GBytes) binary = NULL;
		guint i;

		for (i = 0; i < G_N_ELEMENTS(all); i++)
			all[i] = (guint8)i;
		binary = g_bytes_new(all, sizeof(all));
		g_assert_cmpuint(upload("all.bin", binary, TRUE, NULL, NULL), ==, 200);
		assert_file_sent("all.bin", binary);
	}
	/* the same size anywhere else is refused before it is read */
	{
		g_autofree gchar *form = g_strconcat("room=%21weekend%3Alattice.demo&body=", data, NULL);
		g_autoptr(Reply) r = post_csrf("/send", form);

		g_assert_cmpuint(r->status, ==, 413);
	}
	/* over web.max_upload_mb: refused (413, or the connection closed) */
	{
		g_autofree gchar *huge = g_strnfill(2 * 1024 * 1024, 'h');
		g_autoptr(GBytes) bytes = g_bytes_new_take(g_steal_pointer(&huge), 2 * 1024 * 1024);

		status = upload("huge.bin", bytes, TRUE, NULL, NULL);
		g_assert_true(status == 413 || status == 0);
	}
	/* a path in the name is dropped; the CSRF token may be a multipart field */
	{
		g_autofree gchar *answer = NULL;

		status = upload("../../etc/evil.txt", twenty, FALSE, server.csrf, &answer);
		g_assert_cmpuint(status, ==, 200);
		g_free(wait_for("/timeline?room=%21weekend%3Alattice.demo", "evil.txt"));
		assert_file_sent("evil.txt", twenty);
		{
			g_autoptr(Reply) t = get("/timeline?room=%21weekend%3Alattice.demo");

			g_assert_null(strstr(t->body, "../"));
		}
	}
	/* no token, a wrong one, no file, not multipart */
	g_assert_cmpuint(upload("x.txt", twenty, FALSE, NULL, NULL), ==, 403);
	g_assert_cmpuint(upload("x.txt", twenty, FALSE, "0000", NULL), ==, 403);
	{
		g_autofree gchar *answer = NULL;

		g_assert_cmpuint(upload(NULL, NULL, TRUE, NULL, &answer), ==, 200);
		g_assert_nonnull(strstr(answer, "Choose a file to send."));
	}
	{
		g_autoptr(Reply) r = post_csrf("/upload", "room=%21weekend%3Alattice.demo");

		g_assert_cmpuint(r->status, ==, 404);
	}
}

/*
 * raw_refused:
 *
 * POSTs to @path (a path, or a whole URI) by hand: the head (a length of
 * @declared, sent as it is even when negative, or chunked when 0; with
 * @cookie, if not NULL, and the CSRF token when that is the session's own)
 * and 32 KiB of the body, which is then left unfinished.
 * The refusal (@status) has to come all the same: a server that reads
 * the whole body first says nothing yet.  With @flood the client goes on
 * sending, and the server has to stop taking it; without, everything up to
 * the close is read, and it has to be one answer.
 */
static void
raw_refused(
	const gchar *path,
	gint64       declared,
	const gchar *cookie,
	gboolean     flood,
	guint        status
){
	g_autoptr(GUri) uri = g_uri_parse(server.origin, G_URI_FLAGS_NONE, NULL);
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) conn = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) head = g_string_new(NULL);
	g_autofree gchar *block = g_strnfill(32 * 1024, 'a');
	g_autofree gchar *line = g_strdup_printf("HTTP/1.1 %u ", status);
	gchar answer[2048];
	gsize got = 0;
	gsize sent;
	GOutputStream *out;
	GInputStream *in;

	g_test_message("%u: %s, %" G_GINT64_FORMAT " bytes declared (0: chunked), cookie: %.80s", status, path, declared,
	               cookie != NULL ? cookie : "none");
	g_socket_client_set_enable_proxy(client, FALSE);
	g_socket_client_set_timeout(client, 10);
	conn = g_socket_client_connect_to_host(client, "127.0.0.1", (guint16)g_uri_get_port(uri), NULL, &error);
	g_assert_no_error(error);
	out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
	in = g_io_stream_get_input_stream(G_IO_STREAM(conn));

	g_string_append_printf(head, "POST %s HTTP/1.1\r\nHost: %s:%d\r\n", path, g_uri_get_host(uri),
	                       g_uri_get_port(uri));
	if (cookie != NULL)
		g_string_append_printf(head, "Cookie: %s\r\n", cookie);
	if (g_strcmp0(cookie, server.cookie) == 0 && cookie != NULL)
		g_string_append_printf(head, "X-CSRF-Token: %s\r\n", server.csrf);
	if (declared != 0)
		g_string_append_printf(head, "Content-Length: %" G_GINT64_FORMAT "\r\n\r\n", declared);
	else
		g_string_append(head, "Transfer-Encoding: chunked\r\n\r\n8000\r\n");
	g_string_append_len(head, block, 32 * 1024);
	if (declared == 0)
		g_string_append(head, "\r\n");
	g_assert_true(g_output_stream_write_all(out, head->str, head->len, NULL, NULL, &error));
	g_assert_no_error(error);

	/* the whole answer, up to the text after the headers */
	answer[0] = '\0';
	while (got < sizeof answer - 1 && strstr(answer, "\r\n\r\nrequest too large") == NULL &&
	       strstr(answer, "\r\n\r\nPayload too large") == NULL &&
	       strstr(answer, "\r\n\r\nno session") == NULL)
	{
		gssize n = g_input_stream_read(in, answer + got, sizeof answer - 1 - got, NULL, &error);

		g_assert_no_error(error);
		if (n <= 0)
			break;
		got += (gsize)n;
		answer[got] = '\0';
	}
	g_assert_true(g_str_has_prefix(answer, line));
	if (status == 401)
	{
		g_assert_nonnull(strstr(answer, "\r\nContent-Length: 10\r\n"));
		g_assert_nonnull(strstr(answer, "\r\nConnection: close\r\n"));
		g_assert_nonnull(strstr(answer, "\r\n\r\nno session"));
	}
	/* lattice's own refusal carries the headers every answer does */
	if (strstr(answer, "Payload too large") == NULL)
		g_assert_nonnull(strstr(answer, "\r\nX-Frame-Options: DENY\r\n"));

	if (!flood)
	{
		/* to the end of the connection (closed, or reset): no second answer */
		while (got < sizeof answer - 1)
		{
			gssize n = g_input_stream_read(in, answer + got, sizeof answer - 1 - got, NULL, &error);

			if (n <= 0)
				break;
			got += (gsize)n;
			answer[got] = '\0';
		}
		g_assert_false(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT));
		g_assert_null(strstr(answer + 1, "HTTP/1.1 "));
		return;
	}
	/* 32 MiB more: the connection is closed long before that is taken */
	for (sent = 0; sent < 1024; sent++)
	{
		if (declared == 0 && !g_output_stream_write_all(out, "8000\r\n", 6, NULL, NULL, NULL))
			break;
		if (!g_output_stream_write_all(out, block, 32 * 1024, NULL, NULL, NULL))
			break;
		if (declared == 0 && !g_output_stream_write_all(out, "\r\n", 2, NULL, NULL, NULL))
			break;
	}
	g_assert_cmpuint(sent, <, 1024);
}

/*
 * A body over its route's limit, or chunked, is refused and no longer
 * read, signed in or not.  web.max_request_kb is 16 and /upload takes
 * 1 MiB and its framing here: 768 KiB on /send is over the route's limit
 * and under htmx-glib's cap (lattice refuses), 32 MiB is over both, so
 * htmx-glib has taken the connection when lattice's handler runs.  A
 * body /upload would take, but larger than web.max_request_kb, is not read
 * without a session: 401.
 */
static void
test_refused_bodies(void)
{
	g_autofree gchar *forged = NULL;
	g_autofree gchar *malformed = NULL;
	g_autofree gchar *huge = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *filler = NULL;
	const gchar *cookies[6];
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	/* over a limit, or chunked: 413, signed in or not */
	for (i = 0; i < 2; i++)
	{
		const gchar *cookie = i == 1 ? server.cookie : NULL;

		raw_refused("/send", 768 * 1024, cookie, FALSE, 413);
		raw_refused("/send", 32 * 1024 * 1024, cookie, FALSE, 413);
		raw_refused("/upload", 32 * 1024 * 1024, cookie, FALSE, 413);
		raw_refused("/send", 32 * 1024 * 1024, cookie, TRUE, 413);
		raw_refused("/upload", 32 * 1024 * 1024, cookie, TRUE, 413);
		raw_refused("/send", 0, cookie, TRUE, 413);
		raw_refused("/upload", 0, cookie, TRUE, 413);
	}

	/* within /upload's limit, but nobody signed in: 401, body not read */
	name = g_strndup(server.cookie, (gsize)(strchr(server.cookie, '=') - server.cookie));
	filler = g_strnfill(64, 'f');
	forged = g_strconcat(name, "=", filler, NULL);
	malformed = g_strconcat(name, "=x", NULL);
	/* the real session, in a header too long to be looked at */
	g_clear_pointer(&filler, g_free);
	filler = g_strnfill(4096, 'a');
	huge = g_strconcat(server.cookie, "; a=", filler, NULL);
	cookies[0] = NULL;
	cookies[1] = forged;
	cookies[2] = malformed;
	cookies[3] = "nonsense";
	cookies[4] = "";
	cookies[5] = huge;
	for (i = 0; i < G_N_ELEMENTS(cookies); i++)
	{
		raw_refused("/upload", 768 * 1024, cookies[i], FALSE, 401);
		raw_refused("/upload", 1024 * 1024, cookies[i], TRUE, 401);
	}
	/*
	 * The same whatever the request URI, and for a negative length; these
	 * have a status before lattice or htmx-glib see them.  Signed out.
	 */
	{
		static const gchar *const schemes[] = { "https", "ftp" };
		static const gchar *const paths[] = { "/send", "/upload" };
		const gchar *authority = strstr(server.origin, "://");
		guint k;

		g_assert_nonnull(authority);
		for (i = 0; i < G_N_ELEMENTS(schemes); i++)
		{
			for (k = 0; k < G_N_ELEMENTS(paths); k++)
			{
				g_autofree gchar *target = g_strconcat(schemes[i], authority, paths[k], NULL);
				/* between the two limits: /upload asks for a session */
				guint status = k == 0 ? 413 : 401;

				raw_refused(target, 32 * 1024 * 1024, NULL, FALSE, 413);
				raw_refused(target, 32 * 1024 * 1024, NULL, TRUE, 413);
				raw_refused(target, -1, NULL, FALSE, 413);
				raw_refused(target, -1, NULL, TRUE, 413);
				raw_refused(target, 768 * 1024, NULL, FALSE, status);
				raw_refused(target, 1024 * 1024, NULL, TRUE, status);
			}
		}
		for (k = 0; k < G_N_ELEMENTS(paths); k++)
		{
			raw_refused(paths[k], -1, NULL, FALSE, 413);
			raw_refused(paths[k], -1, NULL, TRUE, 413);
			raw_refused(paths[k], G_MININT64, NULL, FALSE, 413);
		}
	}
	/* the server is still there */
	{
		g_autoptr(Reply) r = request("GET", "/", NULL, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 200);
	}
}

/* web.max_upload_mb over 64 MiB is honoured, and still a limit. */
static void
test_upload_over_64_mib(void)
{
	g_autofree gchar *data = NULL;
	g_autofree gchar *body = NULL;
	g_autoptr(GBytes) bytes = NULL;
	gsize size = 64 * 1024 * 1024 + 1;

	REQUIRE_SERVER();
	stop_server();
	server_upload_mb = 66;
	g_assert_true(start_server(NULL));
	server_upload_mb = 1;
	ensure_session();

	/* over the configured limit */
	raw_refused("/upload", 67 * 1024 * 1024, server.cookie, FALSE, 413);

	data = g_malloc(size);
	memset(data, 'u', size);
	bytes = g_bytes_new_static(data, size);
	g_assert_cmpuint(upload("large.bin", bytes, TRUE, NULL, &body), ==, 200);
	g_assert_nonnull(strstr(body, "id=\"upload-notice\""));
	g_free(wait_for("/timeline?room=%21weekend%3Alattice.demo", "large.bin"));
	assert_file_sent("large.bin", bytes);
}

/*
 * test_upload_keeps_text:
 *
 * What comes back after a file holds the line under the form, the
 * timeline and the reply banner, never the composer: a message may be
 * half written while a large file is on its way.
 */
static void
test_upload_keeps_text(void)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static("a file", 6);
	g_autofree gchar *sent = NULL;
	g_autofree gchar *refused = NULL;

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) chat = get("/chat?room=%21weekend%3Alattice.demo");

		g_assert_nonnull(strstr(chat->body, "hx-target=\"#upload-notice\""));
		g_assert_nonnull(strstr(chat->body, "id=\"upload-notice\""));
		g_assert_nonnull(strstr(chat->body, "id=\"composer-mode\""));
	}
	g_assert_cmpuint(upload("kept.txt", bytes, TRUE, NULL, &sent), ==, 200);
	g_assert_cmpuint(upload(NULL, NULL, TRUE, NULL, &refused), ==, 200);
	g_assert_null(strstr(sent, "id=\"composer-text\""));
	g_assert_null(strstr(sent, "id=\"composer\""));
	g_assert_nonnull(strstr(sent, "id=\"timeline\""));
	g_assert_nonnull(strstr(sent, "id=\"composer-mode\""));
	g_assert_null(strstr(refused, "id=\"composer-text\""));
	g_assert_nonnull(strstr(refused, "Choose a file to send."));
}

/* ── "send anyway" ───────────────────────────────────────────────────── */

#define BOB_ROOM "room=%21dm-bob%3Alattice.demo"

/* The number of the question in @html (NULL when it asks nothing). */
static gchar *
nonce_of(
	const gchar *html
){
	const gchar *at = strstr(html, "&quot;nonce&quot;:&quot;");
	const gchar *end;

	if (at == NULL)
		return NULL;
	at += strlen("&quot;nonce&quot;:&quot;");
	end = strstr(at, "&quot;");
	g_assert_nonnull(end);
	return g_strndup(at, (gsize)(end - at));
}

/* Sends "body=@body" to Bob's room, which has an unverified session; the
 * question's number. */
static gchar *
ask_text(
	const gchar *body
){
	g_autofree gchar *form = g_strconcat(BOB_ROOM "&body=", body, NULL);
	g_autoptr(Reply) r = post_csrf("/send", form);
	gchar *nonce = nonce_of(r->body);

	g_assert_cmpuint(r->status, ==, 200);
	g_assert_nonnull(strstr(r->body, "Send anyway"));
	g_assert_nonnull(strstr(r->body, "hx-post=\"/send/anyway\""));
	/* the text stays in the box */
	g_assert_nonnull(strstr(r->body, body));
	g_assert_nonnull(nonce);
	return nonce;
}

/* POST /send/anyway with @nonce and @fields; what comes back must say that
 * nothing was sent, and Bob's room must not hold @text. */
static void
refuse_anyway(
	const gchar *nonce,
	const gchar *fields,
	const gchar *text
){
	g_autofree gchar *form = g_strdup_printf("nonce=%s&%s", nonce, fields);
	g_autoptr(Reply) r = post_csrf("/send/anyway", form);
	g_autoptr(Reply) timeline = get("/timeline?" BOB_ROOM);

	g_assert_cmpuint(r->status, ==, 200);
	g_assert_nonnull(strstr(r->body, "Nothing was sent"));
	g_assert_null(strstr(timeline->body, text));
}

/*
 * test_send_anyway:
 *
 * A room with an unverified session: the refusal is a question with
 * "Send anyway", which sends what was refused and only that: bound to the
 * text, the room and the browser session, and good for one use.  The
 * same for a poll and a file, whose copies wait on the server.
 */
static void
test_send_anyway(void)
{
	REQUIRE_SERVER();
	ensure_session();
	/* the CSRF token as ever, and the number is spent by a wrong try */
	{
		g_autofree gchar *nonce = ask_text("anyway-room");
		g_autofree gchar *form = g_strconcat("nonce=", nonce, "&" BOB_ROOM "&from=composer", NULL);
		g_autoptr(Reply) no_token = request("POST", "/send/anyway", form, TRUE, NULL);

		g_assert_cmpuint(no_token->status, ==, 403);
		/* another room */
		refuse_anyway(nonce, "room=%21weekend%3Alattice.demo&from=composer", "anyway-room");
		refuse_anyway(nonce, BOB_ROOM "&from=composer", "anyway-room");
	}
	/* a number nobody was given */
	refuse_anyway("00000000000000000000000000000000", BOB_ROOM "&from=composer", "anyway-room");
	/* the text in the box is another one by now: it is kept, not sent */
	{
		g_autofree gchar *nonce = ask_text("anyway-first");
		g_autofree gchar *form = g_strconcat("nonce=", nonce, "&" BOB_ROOM "&from=composer&body=anyway-other", NULL);
		g_autoptr(Reply) r = post_csrf("/send/anyway", form);
		g_autoptr(Reply) timeline = get("/timeline?" BOB_ROOM);

		g_assert_nonnull(strstr(r->body, "Nothing was sent"));
		g_assert_nonnull(strstr(r->body, "anyway-other"));
		g_assert_null(strstr(timeline->body, "anyway-first"));
		g_assert_null(strstr(timeline->body, "anyway-other"));
	}
}

/*
 * test_send_anyway_agreed:
 *
 * Another browser session cannot use a question's number; the one that
 * was asked can, once.  A refused poll keeps what was typed.  (The room
 * agrees from here on: this runs after /web/send-anyway.)
 */
static void
test_send_anyway_agreed(void)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static("for bob", 7);
	g_autofree gchar *file = NULL;
	g_autofree gchar *file_nonce = NULL;
	g_autofree gchar *other_nonce = NULL;
	g_autofree gchar *nonce = NULL;

	REQUIRE_SERVER();
	ensure_session();
	/* another session, with its own cookie and token */
	{
		g_autofree gchar *asked = ask_text("anyway-session");
		g_autofree gchar *cookie = g_steal_pointer(&server.cookie);
		g_autofree gchar *csrf = g_steal_pointer(&server.csrf);

		ensure_session();
		g_assert_cmpstr(server.cookie, !=, cookie);
		refuse_anyway(asked, BOB_ROOM "&from=composer", "anyway-session");
		g_free(server.cookie);
		g_free(server.csrf);
		server.cookie = g_steal_pointer(&cookie);
		server.csrf = g_steal_pointer(&csrf);
	}
	/* a refused poll (one answer): the form comes back as it was filled in */
	{
		g_autoptr(Reply) r = post_csrf("/poll/create", BOB_ROOM "&question=Anyway-poll&answers=Only-one"
		                                               "&kind=undisclosed&max=2");

		g_assert_nonnull(strstr(r->body, "value=\"Anyway-poll\""));
		g_assert_nonnull(strstr(r->body, "Only-one"));
		g_assert_nonnull(strstr(r->body, "selected=\"selected\""));
		g_assert_nonnull(strstr(r->body, "value=\"2\""));
	}
	/* a message waits, and a file */
	other_nonce = ask_text("anyway-other-question");
	upload_room = "!dm-bob:lattice.demo";
	g_assert_cmpuint(upload("anyway-file.txt", bytes, TRUE, NULL, &file), ==, 200);
	upload_room = "!weekend:lattice.demo";
	file_nonce = nonce_of(file);
	g_assert_nonnull(file_nonce);
	g_assert_nonnull(strstr(file, "id=\"upload-notice\""));
	g_assert_null(strstr(file, "id=\"composer-text\""));

	/* the file, as it was asked about */
	{
		g_autofree gchar *form = g_strconcat("nonce=", file_nonce, "&" BOB_ROOM "&from=upload", NULL);
		g_autoptr(Reply) r = post_csrf("/send/anyway", form);

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_null(strstr(r->body, "Nothing was sent"));
		g_free(wait_for("/timeline?" BOB_ROOM, "anyway-file.txt"));
		assert_file_sent("anyway-file.txt", bytes);
		refuse_anyway(file_nonce, BOB_ROOM "&from=upload", "no-such-text");
	}
	/* agreeing closed the other question: it is asked anew, or not at all */
	refuse_anyway(other_nonce, BOB_ROOM "&from=composer", "anyway-other-question");
	{
		g_autoptr(Reply) r = post_csrf("/send", BOB_ROOM "&body=anyway-after");

		nonce = nonce_of(r->body);
		g_assert_null(nonce);
		g_free(wait_for("/timeline?" BOB_ROOM, "anyway-after"));
	}
}

/* A new identity: the member list says so, "I understand" is guarded. */
static void
test_identity(void)
{
	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) page = get("/room-settings?" BOB_ROOM);
		g_autoptr(Reply) other = post_csrf("/identity", BOB_ROOM "&user=%40nobody%3Alattice.demo");
		g_autoptr(Reply) no_user = post_csrf("/identity", BOB_ROOM);
		g_autoptr(Reply) no_room = post_csrf("/identity", "room=%21nowhere%3Aevil.example&user=%40bob%3Alattice.demo");

		g_assert_nonnull(strstr(page->body, "identity changed"));
		g_assert_nonnull(strstr(other->body, "Their identity did not change."));
		g_assert_cmpuint(no_user->status, ==, 404);
		g_assert_cmpuint(no_room->status, ==, 404);
	}
}

/* Whether the room list shows a badge on @name's row. */
static gboolean
has_badge(
	const gchar *name
){
	g_autoptr(Reply) rooms = get("/rooms");
	const gchar *at = strstr(rooms->body, name);
	const gchar *end;

	g_assert_nonnull(at);
	end = strstr(at, "</li>");
	g_assert_nonnull(end);
	return g_strstr_len(at, end - at, "class=\"badge") != NULL;
}

/*
 * test_read:
 *
 * Fetching the timeline reads nothing (a page in a background tab does
 * that too); POST /read, which the script sends when the newest message
 * is on a visible page, does.
 */
static void
test_read(void)
{
	REQUIRE_SERVER();
	ensure_session();
	g_assert_true(has_badge("Matrix HQ"));
	{
		g_autoptr(Reply) rows = get("/timeline?room=%21hq%3Amatrix.org");

		g_assert_cmpuint(rows->status, ==, 200);
		g_assert_true(has_badge("Matrix HQ"));
	}
	{
		g_autoptr(Reply) none = post_csrf("/read", "room=%21nowhere%3Aevil.example");
		g_autoptr(Reply) r = post_csrf("/read", "room=%21hq%3Amatrix.org");

		g_assert_cmpuint(none->status, ==, 404);
		g_assert_cmpuint(r->status, ==, 200);
		g_assert_false(has_badge("Matrix HQ"));
	}
}

/*
 * test_open_old_message:
 *
 * A search result older than the newest 200 rows: the pane shows the
 * messages around it, stays there when it refreshes, and links to the
 * newest ones.
 */
static void
test_open_old_message(void)
{
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	for (i = 0; i < 205; i++)
	{
		g_autofree gchar *form = g_strdup_printf("room=%%21weekend%%3Alattice.demo&body=filler-%u", i);
		g_autoptr(Reply) r = post_csrf("/send", form);

		g_assert_cmpuint(r->status, ==, 200);
	}
	{
		g_autoptr(Reply) newest = get("/timeline?room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) opened = post_csrf("/query/open", "room=%21weekend%3Alattice.demo&event=%24w-1");
		g_autoptr(Reply) refreshed = get("/timeline?room=%21weekend%3Alattice.demo&at=%24w-1");

		g_assert_null(strstr(newest->body, "data-event=\"$w-1\""));
		g_assert_null(strstr(newest->body, "data-window"));
		g_assert_nonnull(strstr(newest->body, "filler-204"));
		g_assert_nonnull(strstr(opened->body, "data-event=\"$w-1\""));
		g_assert_nonnull(strstr(opened->body, "data-window=\"1\""));
		g_assert_nonnull(strstr(opened->body, "To the newest messages"));
		g_assert_nonnull(strstr(opened->body, "&amp;at="));
		g_assert_nonnull(strstr(refreshed->body, "data-event=\"$w-1\""));
		g_assert_null(strstr(refreshed->body, "filler-204"));
	}
}

/*
 * test_edit_comes_back:
 *
 * An edit left by going to another room: the banner is still there when
 * the room is opened again, and so is the message's text (an empty box
 * would replace the message with whatever is typed next).
 */
static void
test_edit_comes_back(void)
{
	g_autofree gchar *own = NULL;
	g_autofree gchar *event = NULL;
	g_autofree gchar *form = NULL;
	const gchar *at;
	const gchar *end;

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) r = post_csrf("/send", "room=%21weekend%3Alattice.demo&body=edit-me-later");
	}
	/* confirmed by the demo's server: it has an event id, and Edit */
	{
		gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

		while (event == NULL && g_get_monotonic_time() < until)
		{
			g_autofree gchar *row = NULL;
			const gchar *text;

			g_free(own);
			own = wait_for("/timeline?room=%21weekend%3Alattice.demo", "edit-me-later");
			/* this message's row only: while it is on its way it has no
			 * event id, and the nearest one belongs to a message before it */
			text = strstr(own, "edit-me-later");
			at = g_strrstr_len(own, text - own, "<li ");
			end = strstr(text, "</li>");
			g_assert_nonnull(at);
			g_assert_nonnull(end);
			row = g_strndup(at, (gsize)(end - at));
			at = strstr(row, "data-event=\"");
			if (at == NULL || strstr(at, "/edit") == NULL)
			{
				g_usleep(100 * 1000);
				continue;
			}
			at += strlen("data-event=\"");
			end = strchr(at, '"');
			g_assert_nonnull(end);
			event = g_strndup(at, (gsize)(end - at));
		}
	}
	g_assert_nonnull(event);
	{
		g_autofree gchar *field = pair("event", event);
		g_autoptr(Reply) edit = NULL;
		g_autoptr(Reply) other = NULL;
		g_autoptr(Reply) back = NULL;
		g_autoptr(Reply) cancel = NULL;

		form = g_strconcat("room=%21weekend%3Alattice.demo&", field, NULL);
		edit = post_csrf("/edit", form);
		g_assert_nonnull(strstr(edit->body, "Editing"));
		other = get("/chat?room=%21dm-alice%3Alattice.demo");
		g_assert_null(strstr(other->body, "Editing"));
		back = get("/chat?room=%21weekend%3Alattice.demo");
		at = strstr(back->body, "id=\"composer\"");
		g_assert_nonnull(at);
		/* in the box: the room list after it shows the text as well */
		end = strstr(at, "</textarea>");
		g_assert_nonnull(end);
		g_assert_nonnull(g_strstr_len(at, end - at, "Editing"));
		g_assert_nonnull(g_strstr_len(at, end - at, "edit-me-later"));
		cancel = post_csrf("/cancel", "room=%21weekend%3Alattice.demo");
		g_assert_null(strstr(cancel->body, "edit-me-later"));
	}
}

/* Polls are created by the library; export of an encrypted room needs the agreement; a download is once. */
static void
test_polls_and_export(void)
{
	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) page = get("/poll/new?room=%21weekend%3Alattice.demo");
		g_autoptr(Reply) made = post_csrf("/poll/create", "room=%21weekend%3Alattice.demo&question=Lunch%3F"
		                                                  "&answers=Pizza%0ASushi%0A%0A&kind=disclosed&max=1");
		g_autoptr(Reply) one = post_csrf("/poll/create", "room=%21weekend%3Alattice.demo&question=Q&answers=only");
		g_autoptr(Reply) bad = post_csrf("/poll/create", "room=%21weekend%3Alattice.demo&question=Q&answers=a%0Ab"
		                                                 "&max=99");

		g_assert_cmpuint(page->status, ==, 200);
		g_assert_nonnull(strstr(made->body, "Poll created."));
		g_assert_null(strstr(one->body, "Poll created."));
		g_assert_nonnull(strstr(bad->body, "Pick between 1 and 20"));
	}
	/* the encrypted DM: refused without the agreement */
	{
		g_autoptr(Reply) page = get("/export?room=%21dm-alice%3Alattice.demo");
		g_autoptr(Reply) refused = post_csrf("/export", "room=%21dm-alice%3Alattice.demo&format=org");
		g_autoptr(Reply) agreed = post_csrf("/export", "room=%21dm-alice%3Alattice.demo&format=org&confirmed=1");
		const gchar *at;
		const gchar *end;
		g_autofree gchar *link = NULL;

		g_assert_nonnull(strstr(page->body, "name=\"confirmed\""));
		g_assert_nonnull(strstr(refused->body, "Tick the box first"));
		g_assert_null(strstr(refused->body, "/export/download"));
		g_assert_cmpuint(agreed->status, ==, 200);
		at = strstr(agreed->body, "href=\"/export/download?id=");
		g_assert_nonnull(at);
		at += strlen("href=\"");
		end = strchr(at, '"');
		link = g_strndup(at, (gsize)(end - at));
		{
			g_autoptr(Reply) file = request("GET", link, NULL, TRUE, NULL);
			g_autoptr(Reply) twice = request("GET", link, NULL, TRUE, NULL);
			const gchar *disposition = soup_message_headers_get_one(file->headers, "Content-Disposition");

			g_assert_cmpuint(file->status, ==, 200);
			g_assert_cmpstr(soup_message_headers_get_content_type(file->headers, NULL), ==,
			                "application/octet-stream");
			g_assert_nonnull(disposition);
			g_assert_true(g_str_has_prefix(disposition, "attachment;"));
			g_assert_nonnull(strstr(file->body, "#+title:"));
			g_assert_cmpuint(twice->status, ==, 404);
		}
	}
	{
		g_autoptr(Reply) r = post_csrf("/export", "room=%21weekend%3Alattice.demo&format=pdf");

		g_assert_cmpuint(r->status, ==, 404);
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
	g_autoptr(Reply) gate = request("GET", "/gate", NULL, TRUE, NULL);

	/* the page is not behind a gate, and says so to its script */
	g_assert_cmpstr(gate->body, ==, "open");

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

/* ── the event stream ────────────────────────────────────────────────── */

typedef struct
{
	GMutex   lock;
	GString *seen;     /* what /events sent so far */
	gboolean stop;
	gchar   *cookie;
	gchar   *url;
} EventReader;

/* reads /events on its own session until told to stop (or 20 s) */
static gpointer
event_reader_run(
	gpointer data
){
	EventReader *r = data;
	g_autoptr(SoupSession) session = soup_session_new();
	g_autoptr(SoupMessage) msg = soup_message_new("GET", r->url);
	g_autoptr(GInputStream) stream = NULL;
	gint64 until = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	gchar buffer[4096];

	soup_message_headers_replace(soup_message_get_request_headers(msg), "Cookie", r->cookie);
	soup_session_set_timeout(session, 2);
	stream = soup_session_send(session, msg, NULL, NULL);
	while (stream != NULL && g_get_monotonic_time() < until)
	{
		gssize n;

		g_mutex_lock(&r->lock);
		if (r->stop)
		{
			g_mutex_unlock(&r->lock);
			break;
		}
		g_mutex_unlock(&r->lock);
		n = g_input_stream_read(stream, buffer, sizeof(buffer), NULL, NULL);
		if (n == 0)
			break;
		if (n < 0)
			continue;
		g_mutex_lock(&r->lock);
		g_string_append_len(r->seen, buffer, n);
		g_mutex_unlock(&r->lock);
	}
	return NULL;
}

/* whether /events has sent @needle yet (polls for up to 10 s) */
static gboolean
event_reader_wait(
	EventReader *r,
	const gchar *needle
){
	gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < until)
	{
		gboolean found;

		g_mutex_lock(&r->lock);
		found = strstr(r->seen->str, needle) != NULL;
		g_mutex_unlock(&r->lock);
		if (found)
			return TRUE;
		g_usleep(20 * 1000);
	}
	return FALSE;
}

/*
 * test_ai_stream:
 *
 * The AI pane is live over server-sent events: an answer being written
 * arrives as "ai-delta" events carrying its text, and "ai" when the
 * pane's state changes.  (The summary was agreed to in /web/ai.)
 */
static void
test_ai_stream(void)
{
	EventReader reader = { 0 };
	g_autofree gchar *event = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *form = NULL;
	GThread *thread;

	REQUIRE_SERVER();
	ensure_session();
	if (!lattice_ai_is_supported())
	{
		g_test_skip("built without AI (AI=0)");
		return;
	}
	g_mutex_init(&reader.lock);
	reader.seen = g_string_new(NULL);
	reader.cookie = g_strdup(server.cookie);
	reader.url = g_strconcat(server.origin, "/events", NULL);
	thread = g_thread_new("events", event_reader_run, &reader);
	/* the stream is open before anything happens; it starts with the gate */
	g_usleep(300 * 1000);
	g_assert_true(event_reader_wait(&reader, "event: gate"));

	event = first_event("room=%21dm-alice%3Alattice.demo");
	escaped = g_uri_escape_string(event, NULL, FALSE);
	form = g_strdup_printf("feature=summarize&room=%%21dm-alice%%3Alattice.demo&event=%s", escaped);
	{
		g_autoptr(Reply) r = post_csrf("/ai/run", form);

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_null(strstr(r->body, "data-state=\"confirm\""));
	}
	g_assert_true(event_reader_wait(&reader, "event: ai-delta"));
	g_assert_true(event_reader_wait(&reader, "Echo"));
	g_assert_true(event_reader_wait(&reader, "event: ai\n"));
	g_free(wait_for("/ai?part=1", "data-state=\"done\""));

	g_mutex_lock(&reader.lock);
	reader.stop = TRUE;
	g_mutex_unlock(&reader.lock);
	g_thread_join(thread);
	g_string_free(reader.seen, TRUE);
	g_free(reader.cookie);
	g_free(reader.url);
	g_mutex_clear(&reader.lock);
}

/*
 * test_ai_stop:
 *
 * Stop mid-answer: the request is cancelled (the whole answer never
 * arrives), the pane says "Stopped." and offers no Stop any more.
 * (The summary was agreed to in /web/ai.)
 */
static void
test_ai_stop(void)
{
	g_autofree gchar *event = NULL;
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *form = NULL;

	REQUIRE_SERVER();
	ensure_session();
	if (!lattice_ai_is_supported())
	{
		g_test_skip("built without AI (AI=0)");
		return;
	}
	event = first_event("room=%21dm-alice%3Alattice.demo");
	escaped = g_uri_escape_string(event, NULL, FALSE);
	form = g_strdup_printf("feature=summarize&room=%%21dm-alice%%3Alattice.demo&event=%s", escaped);
	{
		g_autoptr(Reply) run = post_csrf("/ai/run", form);
		g_autoptr(Reply) stop = NULL;
		g_autoptr(Reply) after = NULL;

		g_assert_cmpuint(run->status, ==, 200);
		g_assert_nonnull(strstr(run->body, "data-state=\"running\""));
		g_assert_nonnull(strstr(run->body, "hx-post=\"/ai/stop\""));
		stop = post_csrf("/ai/stop", "");
		g_assert_cmpuint(stop->status, ==, 200);
		g_assert_nonnull(strstr(stop->body, "Stopped."));
		g_assert_null(strstr(stop->body, "hx-post=\"/ai/stop\""));
		g_assert_null(strstr(stop->body, "data-state=\"running\""));
		/* well past the 1.2 s the whole answer takes: it never came */
		g_usleep(1600 * 1000);
		after = get("/ai?part=1");
		g_assert_nonnull(strstr(after->body, "Stopped."));
		g_assert_null(strstr(after->body, "Nothing was sent anywhere."));
	}
	/* Stop with nothing running changes nothing */
	{
		g_autoptr(Reply) idle = post_csrf("/ai/stop", "");

		g_assert_cmpuint(idle->status, ==, 200);
	}
}

/*
 * test_query_history_cancel:
 *
 * The query pane's ↑ Older / ↓ Newer walk the pane's history (two runs:
 * back to the first, forward to the second), an unknown direction is
 * refused, and Cancel leaves the pane not running.
 */
static void
test_query_history_cancel(void)
{
	gint tries;
	gboolean found;

	REQUIRE_SERVER();
	ensure_session();
	{
		g_autoptr(Reply) a = post_csrf("/query/run", "q=rooms%20%7C%20limit%201");
		g_autofree gchar *da = wait_for("/query?part=1", "data-state=\"done\"");
		g_autoptr(Reply) b = post_csrf("/query/run", "q=members%20%7C%20limit%202");
		g_autofree gchar *db = wait_for("/query?part=1", "data-state=\"done\"");

		g_assert_cmpuint(a->status, ==, 200);
		g_assert_cmpuint(b->status, ==, 200);
	}
	/* older, until the first run's text is in the editor */
	found = FALSE;
	for (tries = 0; tries < 4 && !found; tries++)
	{
		g_autoptr(Reply) prev = post_csrf("/query/history", "dir=prev");

		g_assert_cmpuint(prev->status, ==, 200);
		found = strstr(prev->body, "rooms | limit 1") != NULL;
	}
	g_assert_true(found);
	/* newer, back to the second */
	found = FALSE;
	for (tries = 0; tries < 4 && !found; tries++)
	{
		g_autoptr(Reply) next = post_csrf("/query/history", "dir=next");

		g_assert_cmpuint(next->status, ==, 200);
		found = strstr(next->body, "members | limit 2") != NULL;
	}
	g_assert_true(found);
	{
		g_autoptr(Reply) bad = post_csrf("/query/history", "dir=sideways");

		g_assert_cmpuint(bad->status, ==, 404);
	}
	/* Cancel: the result part, not running */
	{
		g_autoptr(Reply) run = post_csrf("/query/run", "q=messages%20%7C%20limit%2050");
		g_autoptr(Reply) cancel = post_csrf("/query/cancel", "");

		g_assert_cmpuint(run->status, ==, 200);
		g_assert_cmpuint(cancel->status, ==, 200);
		g_assert_nonnull(strstr(cancel->body, "id=\"query-result\""));
		g_assert_null(strstr(cancel->body, "data-state=\"running\""));
	}
}

/*
 * A plugin's media picker (the demo's, open from the start): the pane
 * needs the session; its previews come same-origin through the library,
 * as checked images with the usual headers; ids and positions it does
 * not have are 404s; sending needs the CSRF token and lands the GIF in
 * the room.
 */
static void
test_picker(void)
{
	g_autoptr(Reply) gated = NULL;
	g_autoptr(Reply) pane = NULL;
	g_autoptr(Reply) preview = NULL;
	g_autoptr(Reply) forged = NULL;
	g_autoptr(Reply) sent = NULL;
	g_autoptr(Reply) timeline = NULL;
	static const gchar *const missing[] = {
		"/picker/preview?id=pick-nope&group=GifSnap&i=0",
		"/picker/preview?id=pick-demo&group=GifSnap&i=999",
		"/picker/preview?id=pick-demo&group=Nope&i=0",
		"/picker/preview?id=pick-demo&group=GifSnap&i=-1",
		"/picker/preview?id=pick-demo&group=GifSnap",
	};
	guint i;

	REQUIRE_SERVER();
	gated = request("GET", "/picker", NULL, FALSE, NULL);
	g_assert_cmpuint(gated->status, !=, 200);
	ensure_session();

	pane = request("GET", "/picker", NULL, TRUE, NULL);
	g_assert_cmpuint(pane->status, ==, 200);
	g_assert_nonnull(strstr(pane->body, "picker-grid"));
	g_assert_nonnull(strstr(pane->body, "Lattice drift"));
	g_assert_nonnull(strstr(pane->body, "src=\"/picker/preview?id=pick-demo&amp;group=GifSnap&amp;i=0\""));
	g_assert_null(strstr(pane->body, "http://"));
	g_assert_null(strstr(pane->body, "https://"));

	{
		preview = request("GET", "/picker/preview?id=pick-demo&group=GifSnap&i=0", NULL, TRUE, NULL);
		g_assert_cmpuint(preview->status, ==, 200);
		g_assert_cmpstr(soup_message_headers_get_content_type(preview->headers, NULL), ==, "image/gif");
		g_assert_true(g_str_has_prefix(preview->body, "GIF89a"));
		g_assert_cmpstr(soup_message_headers_get_one(preview->headers, "Content-Disposition"), ==, "inline");
		g_assert_cmpstr(soup_message_headers_get_one(preview->headers, "X-Content-Type-Options"), ==, "nosniff");
		g_assert_cmpstr(soup_message_headers_get_one(preview->headers, "Cache-Control"), ==, "no-store");
	}
	for (i = 0; i < G_N_ELEMENTS(missing); i++)
	{
		g_autoptr(Reply) r = request("GET", missing[i], NULL, TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 404);
	}

	/* without the CSRF token: refused */
	forged = request("POST", "/picker/choose", "id=pick-demo&group=GifSnap&i=0", TRUE, NULL);
	g_assert_cmpuint(forged->status, ==, 403);

	sent = post_csrf("/picker/choose", "id=pick-demo&group=GifSnap&i=0");
	g_assert_cmpuint(sent->status, ==, 200);
	timeline = request("GET", "/timeline?room=%21lattice-dev%3Alattice.demo", NULL, TRUE, NULL);
	g_assert_nonnull(strstr(timeline->body, "lattice-drift.gif"));

	/* closed once sent */
	{
		g_autoptr(Reply) after = request("GET", "/picker/preview?id=pick-demo&group=GifSnap&i=0", NULL, TRUE, NULL);

		g_assert_cmpuint(after->status, ==, 404);
	}
}

/*
 * ui.gif_autoplay other than always, ui.animations off, or a GIF over
 * media.auto_download_max_mb: the page shows the still thumbnail (the
 * browser has no hover or click mode of ours) and links the original.
 * Each case restarts the server with its config; this runs last.
 */
static void
test_gif_autoplay_modes(void)
{
	static const gchar *const configs[] = {
		"ui:\n  gif_autoplay: click\n",
		"ui:\n  gif_autoplay: hover\n",
		"ui:\n  gif_autoplay: never\n",
		"ui:\n  animations: false\n",
		"media:\n  auto_download_max_mb: 0\n",
	};
	guint i;

	REQUIRE_SERVER();
	for (i = 0; i < G_N_ELEMENTS(configs); i++)
	{
		g_autoptr(Reply) dm = NULL;

		stop_server();
		g_assert_true(start_server(configs[i]));
		ensure_session();
		dm = request("GET", "/timeline?room=%21dm-alice%3Alattice.demo", NULL, TRUE, NULL);
		g_assert_cmpuint(dm->status, ==, 200);
		g_assert_nonnull(strstr(dm->body, "event=%24a-4g&amp;thumb=1"));
		/* the link to the original stays */
		g_assert_nonnull(strstr(dm->body, "href=\"/media?room=%21dm-alice%3Alattice.demo&amp;event=%24a-4g\""));
	}
}

/* ui.code_style: theme.css carries the library's rules for the look;
 * `plain` is the stylesheet's own and adds none.
 * Restarts the server with its config; runs with the last. */
static void
test_code_style(void)
{
	g_autoptr(Reply) css = NULL;

	REQUIRE_SERVER();
	stop_server();
	g_assert_true(start_server("ui:\n  code_style: plain\n"));
	ensure_session();
	css = request("GET", "/theme.css", NULL, TRUE, NULL);
	g_assert_cmpuint(css->status, ==, 200);
	g_assert_null(strstr(css->body, ".content code"));
}

/* How often @needle is in @text. */
static guint
count_of(
	const gchar *text,
	const gchar *needle
){
	guint n = 0;

	while ((text = strstr(text, needle)) != NULL)
	{
		n++;
		text += strlen(needle);
	}
	return n;
}

/*
 * The demo's cards (films to ask for): their words and a button per action,
 * none on one that has nothing to do; an action needs the CSRF token and
 * must still be the one the button said; the card then says how it went.
 * Restarts the server; runs with the last.
 */
static void
test_picker_cards(void)
{
	static const gchar ask[] = "id=pick-cards&group=Movies&i=0&action=0&name=Request";
	g_autoptr(Reply) pane = NULL;
	g_autoptr(Reply) forged = NULL;
	g_autoptr(Reply) other = NULL;
	g_autoptr(Reply) done = NULL;
	g_autoptr(Reply) again = NULL;
	g_autoptr(Reply) shows = NULL;

	REQUIRE_SERVER();
	stop_server();
	demo_picker = "cards";
	g_assert_true(start_server(NULL));
	demo_picker = "1";
	ensure_session();
	pane = request("GET", "/picker", NULL, TRUE, NULL);
	g_assert_cmpuint(pane->status, ==, 200);
	g_assert_nonnull(strstr(pane->body, "The Lattice"));
	g_assert_nonnull(strstr(pane->body, "a map that nobody drew"));
	g_assert_nonnull(strstr(pane->body, "src=\"/picker/preview?id=pick-cards&amp;group=Movies&amp;i=0\""));
	/* four films, two of them there or asked for */
	g_assert_cmpuint(count_of(pane->body, "hx-post=\"/picker/act\""), ==, 2);
	g_assert_null(strstr(pane->body, "/picker/choose"));

	forged = request("POST", "/picker/act", ask, TRUE, NULL);
	g_assert_cmpuint(forged->status, ==, 403);
	other = post_csrf("/picker/act", "id=pick-cards&group=Movies&i=0&action=0&name=Delete");
	g_assert_cmpuint(other->status, ==, 200);
	g_assert_cmpuint(count_of(other->body, "hx-post=\"/picker/act\""), ==, 2);
	done = post_csrf("/picker/act", ask);
	g_assert_cmpuint(done->status, ==, 200);
	g_assert_cmpuint(count_of(done->body, "hx-post=\"/picker/act\""), ==, 1);
	again = post_csrf("/picker/act", ask);
	g_assert_cmpuint(count_of(again->body, "hx-post=\"/picker/act\""), ==, 1);

	shows = request("GET", "/picker?group=Shows", NULL, TRUE, NULL);
	g_assert_nonnull(strstr(shows->body, "Latest season"));
}

/*
 * A poll and a forward into a room with an unverified session: each asks,
 * and "Send anyway" sends it once.  Agreeing lasts, so each starts the
 * server anew; these run last.
 */
static void
test_send_anyway_poll(void)
{
	REQUIRE_SERVER();
	stop_server();
	g_assert_true(start_server(NULL));
	ensure_session();
	{
		g_autoptr(Reply) asked = post_csrf("/poll/create", BOB_ROOM "&question=Anyway-dinner&answers=Steak%0AEggs"
		                                                   "&kind=disclosed&max=1");
		g_autofree gchar *nonce = nonce_of(asked->body);
		g_autofree gchar *form = g_strconcat("nonce=", nonce, "&" BOB_ROOM "&from=page", NULL);
		g_autoptr(Reply) before = get("/timeline?" BOB_ROOM);
		g_autoptr(Reply) sent = NULL;
		g_autoptr(Reply) again = NULL;
		g_autofree gchar *timeline = NULL;

		g_assert_nonnull(nonce);
		/* the form is still filled in */
		g_assert_nonnull(strstr(asked->body, "value=\"Anyway-dinner\""));
		g_assert_null(strstr(before->body, "Anyway-dinner"));
		sent = post_csrf("/send/anyway", form);
		g_assert_nonnull(strstr(sent->body, "Poll created."));
		again = post_csrf("/send/anyway", form);
		g_assert_nonnull(strstr(again->body, "Nothing was sent"));
		timeline = wait_for("/timeline?" BOB_ROOM, "Anyway-dinner");
		g_assert_cmpuint(count_of(timeline, "class=\"poll\""), ==,
		                 count_of(before->body, "class=\"poll\"") + 1);
	}
}

static void
test_send_anyway_forward(void)
{
	static const gchar fields[] = "room=%21lattice-dev%3Alattice.demo&event=%24dev-02&key=%21dm-bob%3Alattice.demo";

	REQUIRE_SERVER();
	stop_server();
	g_assert_true(start_server(NULL));
	ensure_session();
	{
		g_autoptr(Reply) asked = post_csrf("/forward", fields);
		g_autofree gchar *nonce = nonce_of(asked->body);
		g_autofree gchar *form = g_strconcat("nonce=", nonce, "&" BOB_ROOM "&from=page", NULL);
		g_autoptr(Reply) before = get("/timeline?" BOB_ROOM);
		g_autoptr(Reply) sent = NULL;
		g_autoptr(Reply) again = NULL;

		g_assert_nonnull(nonce);
		/* not the question about a room without encryption */
		g_assert_null(strstr(asked->body, "Forward anyway"));
		g_assert_null(strstr(before->body, "Reviews welcome"));
		sent = post_csrf("/send/anyway", form);
		g_assert_nonnull(strstr(sent->body, "Forwarded to "));
		again = post_csrf("/send/anyway", form);
		g_assert_nonnull(strstr(again->body, "Nothing was sent"));
		g_free(wait_for("/timeline?" BOB_ROOM, "Reviews welcome"));
	}
}

/* Whether the settings page shows the switch of @key as on. */
static gboolean
switch_on(
	const gchar *key
){
	g_autoptr(Reply) r = get("/account?page=settings");
	g_autofree gchar *field = g_strdup_printf("value=\"%s\"", key);
	g_autofree gchar *form = NULL;
	const gchar *at = strstr(r->body, field);
	const gchar *end;

	g_assert_cmpuint(r->status, ==, 200);
	g_assert_nonnull(at);
	end = strstr(at, "</form>");
	g_assert_nonnull(end);
	form = g_strndup(at, (gsize)(end - at));
	return strstr(form, "checked=\"checked\"") != NULL;
}

/* POST /account/set: only the switches of its table, and a question before
 * one that gives up a protection. */
static void
test_account_set(void)
{
	static const gchar question[] = "Give up this protection?";

	REQUIRE_SERVER();
	ensure_session();

	/* not without the CSRF token */
	{
		g_autoptr(Reply) r = request("POST", "/account/set", "key=media.strip_metadata&sure=1", TRUE, NULL);

		g_assert_cmpuint(r->status, ==, 403);
	}
	g_assert_true(switch_on("media.strip_metadata"));
	/* off gives up a protection: asked, and not changed yet */
	{
		g_autoptr(Reply) r = post_csrf("/account/set", "key=media.strip_metadata");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_nonnull(strstr(r->body, question));
		g_assert_true(switch_on("media.strip_metadata"));
	}
	/* "Leave it" */
	{
		g_autoptr(Reply) r = post_csrf("/account/set", "x=1");

		g_assert_cmpuint(r->status, ==, 200);
		g_assert_null(strstr(r->body, question));
		g_assert_true(switch_on("media.strip_metadata"));
	}
	/* "Change it"; on again is stricter and asks nothing */
	{
		g_autoptr(Reply) off = post_csrf("/account/set", "key=media.strip_metadata&sure=1");
		g_autoptr(Reply) on = NULL;

		g_assert_cmpuint(off->status, ==, 200);
		g_assert_false(switch_on("media.strip_metadata"));
		on = post_csrf("/account/set", "key=media.strip_metadata&on=1");
		g_assert_cmpuint(on->status, ==, 200);
		g_assert_null(strstr(on->body, question));
		g_assert_true(switch_on("media.strip_metadata"));
	}
	/* what the page's buttons send: "0" is off, not just something */
	{
		g_autoptr(Reply) asked = post_csrf("/account/set", "key=media.strip_metadata&on=0");
		g_autoptr(Reply) off = NULL;
		g_autoptr(Reply) on = NULL;

		g_assert_nonnull(strstr(asked->body, question));
		g_assert_true(switch_on("media.strip_metadata"));
		off = post_csrf("/account/set", "key=media.strip_metadata&on=0&sure=1");
		g_assert_cmpuint(off->status, ==, 200);
		g_assert_false(switch_on("media.strip_metadata"));
		on = post_csrf("/account/set", "key=media.strip_metadata&on=1");
		g_assert_cmpuint(on->status, ==, 200);
		g_assert_true(switch_on("media.strip_metadata"));
	}
	/* an option that is not in the table, whatever comes with it */
	{
		static const gchar *const refused[] = {
			"key=matrix.allow_insecure_loopback&on=1&sure=1",
			"key=security.secret_backend&on=1&sure=1",
			"key=web.port&on=1&sure=1",
			"key=nowhere&on=1&sure=1",
			"key=&on=1&sure=1",
		};
		guint i;

		for (i = 0; i < G_N_ELEMENTS(refused); i++)
		{
			g_autoptr(Reply) r = post_csrf("/account/set", refused[i]);

			g_assert_cmpuint(r->status, ==, 404);
		}
	}
}

/* GET /avatar and /account/avatar: a picture the library knows, by room and
 * event; and the routes of the device's key, where there is none. */
static void
test_avatar(void)
{
	static const gchar *const refused[] = {
		"/avatar",
		"/avatar?room=%21nowhere%3Aevil.example",
		"/avatar?room=%21lattice-dev%3Alattice.demo&event=%24nowhere",
		"/avatar?room=%21lattice-dev%3Alattice.demo&event=%24dev-09%0A",
		"/avatar?room=%21nowhere%3Aevil.example&event=%24dev-09",
		"/avatar?mxc=mxc%3A%2F%2Flattice.demo%2Favatar-alice",
	};
	guint i;

	REQUIRE_SERVER();
	ensure_session();
	for (i = 0; i < G_N_ELEMENTS(refused); i++)
	{
		g_autoptr(Reply) r = get(refused[i]);

		g_assert_cmpuint(r->status, ==, 404);
	}
	/* no session, no picture */
	{
		g_autoptr(Reply) r = request("GET", "/avatar?room=%21lattice-dev%3Alattice.demo", NULL, FALSE, NULL);
		g_autoptr(Reply) own = request("GET", "/account/avatar", NULL, FALSE, NULL);

		g_assert_cmpuint(r->status, ==, 401);
		g_assert_cmpuint(own->status, ==, 401);
	}
	/* only iOS has a key for lattice */
	{
		g_autoptr(Reply) forged = request("POST", "/device/ask", "key=off", TRUE, NULL);
		g_autoptr(Reply) ask = post_csrf("/device/ask", "key=off");
		g_autoptr(Reply) unlock = post_csrf("/device/unlock", "x=1");

		g_assert_cmpuint(forged->status, ==, 403);
		g_assert_cmpuint(ask->status, ==, 404);
		g_assert_cmpuint(unlock->status, ==, 404);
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
	if (!start_server(NULL))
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
	g_test_add_func("/web/account-set", test_account_set);
	g_test_add_func("/web/avatar", test_avatar);
	g_test_add_func("/web/security", test_security);
	g_test_add_func("/web/polls", test_polls);
	g_test_add_func("/web/threads", test_threads);
	g_test_add_func("/web/completion", test_completion);
	g_test_add_func("/web/room-settings", test_room_settings);
	g_test_add_func("/web/room-groups", test_room_groups);
	g_test_add_func("/web/panes-guarded", test_panes_guarded);
	g_test_add_func("/web/dashboard", test_dashboard);
	g_test_add_func("/web/query", test_query);
	g_test_add_func("/web/query-history-cancel", test_query_history_cancel);
	g_test_add_func("/web/ai", test_ai);
	g_test_add_func("/web/ai-stream", test_ai_stream);
	g_test_add_func("/web/ai-stop", test_ai_stop);
	g_test_add_func("/web/message-actions", test_message_actions);
	g_test_add_func("/web/upload", test_upload);
	g_test_add_func("/web/upload-keeps-text", test_upload_keeps_text);
	g_test_add_func("/web/refused-bodies", test_refused_bodies);
	g_test_add_func("/web/send-anyway", test_send_anyway);
	g_test_add_func("/web/send-anyway-agreed", test_send_anyway_agreed);
	g_test_add_func("/web/identity", test_identity);
	g_test_add_func("/web/read", test_read);
	g_test_add_func("/web/edit-comes-back", test_edit_comes_back);
	g_test_add_func("/web/open-old-message", test_open_old_message);
	g_test_add_func("/web/polls-and-export", test_polls_and_export);
	g_test_add_func("/web/picker", test_picker);
	g_test_add_func("/web/logout", test_logout);
	g_test_add_func("/web/gif-autoplay-modes", test_gif_autoplay_modes);
	g_test_add_func("/web/code-style", test_code_style);
	g_test_add_func("/web/picker-cards", test_picker_cards);
	g_test_add_func("/web/send-anyway-poll", test_send_anyway_poll);
	g_test_add_func("/web/send-anyway-forward", test_send_anyway_forward);
	g_test_add_func("/web/upload-over-64-mib", test_upload_over_64_mib);
	status = g_test_run();
	stop_server();
	return status;
}
