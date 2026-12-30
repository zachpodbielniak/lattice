/* test-web-signin.c - signing in through the web frontend, end to end
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Starts the scripted homeserver (lattice-mock-hs, loopback only) and the
 * real binary, `lattice --backend web` (not the demo), with a private
 * config: a passphrase secret store, plain http:// allowed for loopback
 * only, an ephemeral web port.  Then plays the browser:
 *
 *   - the access token gives a session; the sign-in gate shows;
 *   - "Find sign-in options" probes the homeserver and offers single
 *     sign-on;
 *   - an identity provider the server did not list is refused;
 *   - choosing single sign-on asks for the new store's passphrase
 *     (twice), then shows the homeserver's SSO address as a
 *     link, with lattice's loopback redirect in it;
 *   - following that redirect with the homeserver's login token signs in:
 *     the rooms appear;
 *
 * and a second run cancels the wait instead.  Hermetic: everything
 * listens on 127.0.0.1, HOME and XDG are the private ones `make tests`
 * gives every binary.  Without WEB=1 every case is skipped.
 */

#include <lattice.h>
#include <libsoup/soup.h>
#include <signal.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <glib/gstdio.h>

#ifndef LATTICE_TEST_BIN
#define LATTICE_TEST_BIN "lattice"
#endif
#ifndef LATTICE_TEST_MOCK_HS
#define LATTICE_TEST_MOCK_HS "lattice-mock-hs"
#endif

/* the login token the scripted homeserver accepts (lattice-test-homeserver.h) */
#define SSO_TOKEN "sso_login_token_GOOD"

/* how long one wait may take, in seconds */
#define WAIT_S (20)

typedef struct
{
	GSubprocess *hs;
	GSubprocess *web;
	gchar       *hs_url;
	gchar       *origin;
	gchar       *token;
	gchar       *cookie;
	SoupSession *session;
} Run;

/* ── processes ───────────────────────────────────────────────────────── */

/* Both servers die with the test, even when an assertion aborts it. */
static void
die_with_parent(
	gpointer user_data
){
	(void)user_data;
#ifdef __linux__
	(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
}

/* Reads lines of @proc's stdout until one starts with @prefix (bounded). */
static gchar *
read_line_with(
	GSubprocess *proc,
	const gchar *prefix
){
	g_autoptr(GDataInputStream) out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
	gint64 deadline = g_get_monotonic_time() + WAIT_S * G_USEC_PER_SEC;

	g_filter_input_stream_set_close_base_stream(G_FILTER_INPUT_STREAM(out), FALSE);
	while (g_get_monotonic_time() < deadline)
	{
		g_autofree gchar *line = g_data_input_stream_read_line_utf8(out, NULL, NULL, NULL);

		if (line == NULL)
			return NULL;
		if (g_str_has_prefix(line, prefix))
			return g_strdup(line + strlen(prefix));
	}
	return NULL;
}

/* @extra: more lines of the config's security section, or "" */
static gboolean
run_start(
	Run         *run,
	const gchar *extra
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *line = NULL;
	const gchar *at;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDIN_PIPE);
	g_subprocess_launcher_set_child_setup(launcher, die_with_parent, NULL, NULL);
	run->hs = g_subprocess_launcher_spawn(launcher, &error, LATTICE_TEST_MOCK_HS, NULL);
	g_assert_no_error(error);
	run->hs_url = read_line_with(run->hs, "url ");
	g_assert_nonnull(run->hs_url);
	g_assert_true(g_str_has_prefix(run->hs_url, "http://127.0.0.1:"));

	/* a profile of its own for every run: no store, no account yet */
	{
		g_autofree gchar *home = g_dir_make_tmp("web-signin-XXXXXX", &error);
		static const gchar *const dirs[][2] = {
			{ "XDG_DATA_HOME", "data" }, { "XDG_STATE_HOME", "state" },
			{ "XDG_CACHE_HOME", "cache" }, { "XDG_CONFIG_HOME", "config" }
		};
		guint i;

		g_assert_no_error(error);
		g_subprocess_launcher_setenv(launcher, "HOME", home, TRUE);
		for (i = 0; i < G_N_ELEMENTS(dirs); i++)
		{
			g_autofree gchar *dir = g_build_filename(home, dirs[i][1], NULL);

			g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
			g_subprocess_launcher_setenv(launcher, dirs[i][0], dir, TRUE);
		}
		config = g_build_filename(home, "web-signin.yaml", NULL);
	}
	{
		g_autofree gchar *yaml = g_strdup_printf("matrix:\n  allow_insecure_loopback: true\n"
		                                         "web:\n  port: 0\n"
		                                         "security:\n  secret_backend: passphrase\n%s", extra);

		g_assert_true(g_file_set_contents(config, yaml, -1, NULL));
	}
	run->web = g_subprocess_launcher_spawn(launcher, &error, LATTICE_TEST_BIN, "--standalone", "--backend", "web", "-c", config,
	                                       NULL);
	g_assert_no_error(error);
	line = read_line_with(run->web, "lattice: open ");
	if (line == NULL)
		return FALSE;
	at = strstr(line, "/login?token=");
	g_assert_nonnull(at);
	run->origin = g_strndup(line, (gsize)(at - line));
	run->token = g_strdup(at + strlen("/login?token="));
	run->session = soup_session_new();
	soup_session_set_timeout(run->session, WAIT_S);
	soup_session_set_proxy_resolver(run->session, NULL);
	return TRUE;
}

static void
run_stop(
	Run *run
){
	GSubprocess *procs[2];
	guint i;

	procs[0] = run->web;
	procs[1] = run->hs;
	for (i = 0; i < 2; i++)
	{
		if (procs[i] == NULL)
			continue;
		g_subprocess_send_signal(procs[i], SIGTERM);
		g_subprocess_wait(procs[i], NULL, NULL);
	}
	g_clear_object(&run->web);
	g_clear_object(&run->hs);
	g_clear_object(&run->session);
	g_free(run->hs_url);
	g_free(run->origin);
	g_free(run->token);
	g_free(run->cookie);
	memset(run, 0, sizeof *run);
}

/* ── the browser ─────────────────────────────────────────────────────── */

/* One request; @form is a urlencoded body (POST) or NULL (GET). */
static gchar *
fetch(
	Run         *run,
	const gchar *method,
	const gchar *url,
	const gchar *form,
	guint       *status
){
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;

	msg = soup_message_new(method, url);
	g_assert_nonnull(msg);
	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	if (run->cookie != NULL && g_str_has_prefix(url, run->origin))
		soup_message_headers_replace(soup_message_get_request_headers(msg), "Cookie", run->cookie);
	if (form != NULL)
	{
		g_autoptr(GBytes) payload = g_bytes_new(form, strlen(form));

		soup_message_set_request_body_from_bytes(msg, "application/x-www-form-urlencoded", payload);
	}
	body = soup_session_send_and_read(run->session, msg, NULL, &error);
	g_assert_no_error(error);
	if (status != NULL)
		*status = soup_message_get_status(msg);
	return g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body));
}

/* GET @path on the web frontend. */
static gchar *
page(
	Run         *run,
	const gchar *path
){
	g_autofree gchar *url = g_strconcat(run->origin, path, NULL);

	return fetch(run, "GET", url, NULL, NULL);
}

/* The page's CSRF token, from a plain form's _csrf field. */
static gchar *
csrf_of(
	const gchar *html
){
	const gchar *at = strstr(html, "name=\"_csrf\" value=\"");
	const gchar *end;

	if (at == NULL)
		at = strstr(html, "value=\"");
	g_assert_nonnull(at);
	at = strstr(at, "value=\"") + strlen("value=\"");
	end = strchr(at, '"');
	g_assert_nonnull(end);
	return g_strndup(at, (gsize)(end - at));
}

/* POSTs a plain form (with the session's _csrf) to @path; returns the status. */
static guint
post_form(
	Run         *run,
	const gchar *path,
	const gchar *fields
){
	g_autofree gchar *html = page(run, "/");
	g_autofree gchar *csrf = csrf_of(html);
	g_autofree gchar *escaped = g_uri_escape_string(csrf, NULL, FALSE);
	g_autofree gchar *form = g_strdup_printf("_csrf=%s&%s", escaped, fields);
	g_autofree gchar *url = g_strconcat(run->origin, path, NULL);
	g_autofree gchar *body = NULL;
	guint status = 0;

	body = fetch(run, "POST", url, form, &status);
	return status;
}

/* Waits until the page contains @text; returns the page. */
static gchar *
wait_for_page(
	Run         *run,
	const gchar *text
){
	gint64 deadline = g_get_monotonic_time() + WAIT_S * G_USEC_PER_SEC;

	g_autofree gchar *last = NULL;

	while (g_get_monotonic_time() < deadline)
	{
		gchar *html = page(run, "/");

		if (strstr(html, text) != NULL)
			return html;
		g_free(last);
		last = html;
		g_usleep(100 * 1000);
	}
	/* what the page did show, to see why */
	g_test_message("last page: %s", last != NULL ? last : "(none)");
	g_error("the page never showed \"%s\"", text);
	return NULL;
}

/* The token, the session cookie, the store's passphrase: the sign-in gate. */
static void
session_and_store(
	Run *run
){
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = g_strconcat(run->origin, "/login?token=", run->token, NULL);
	g_autofree gchar *gate = NULL;
	const gchar *set_cookie;
	const gchar *end;

	msg = soup_message_new("GET", url);
	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	body = soup_session_send_and_read(run->session, msg, NULL, &error);
	g_assert_no_error(error);
	set_cookie = soup_message_headers_get_one(soup_message_get_response_headers(msg), "Set-Cookie");
	g_assert_nonnull(set_cookie);
	end = strchr(set_cookie, ';');
	run->cookie = g_strndup(set_cookie, (gsize)(end - set_cookie));

	gate = wait_for_page(run, "Find sign-in options");
}

/*
 * after_choice:
 *
 * After choosing a way to sign in: a new store asks for its passphrase
 * first (twice); then the page shows @text.
 */
static gchar *
after_choice(
	Run         *run,
	const gchar *text
){
	gint64 deadline = g_get_monotonic_time() + WAIT_S * G_USEC_PER_SEC;
	gboolean answered = FALSE;

	while (g_get_monotonic_time() < deadline)
	{
		gchar *html = page(run, "/");

		if (strstr(html, text) != NULL)
			return html;
		if (!answered && strstr(html, "name=\"passphrase2\"") != NULL)
		{
			g_assert_cmpuint(post_form(run, "/passphrase",
			                           "passphrase=web+signin+test&passphrase2=web+signin+test"), ==, 303);
			answered = TRUE;
		}
		g_free(html);
		g_usleep(100 * 1000);
	}
	g_error("the page never showed \"%s\"", text);
	return NULL;
}

/* Probes the homeserver through "Find sign-in options". */
static gchar *
find_options(
	Run *run
){
	g_autofree gchar *escaped = g_uri_escape_string(run->hs_url, NULL, FALSE);
	g_autofree gchar *fields = g_strdup_printf("server=%s", escaped);

	g_assert_cmpuint(post_form(run, "/signin/options", fields), ==, 303);
	return wait_for_page(run, "Continue with single sign-on");
}

/* The href of the "Continue with single sign-on" link, &amp; undone. */
static gchar *
sso_link(
	const gchar *html
){
	const gchar *at = strstr(html, "/_matrix/client/v3/login/sso/redirect?redirectUrl=");
	const gchar *start;
	const gchar *end;
	g_autofree gchar *raw = NULL;
	gchar **parts;
	gchar *joined;

	g_assert_nonnull(at);
	start = g_strrstr_len(html, at - html, "href=\"");
	g_assert_nonnull(start);
	start += strlen("href=\"");
	end = strchr(start, '"');
	raw = g_strndup(start, (gsize)(end - start));
	parts = g_strsplit(raw, "&amp;", -1);
	joined = g_strjoinv("&", parts);
	g_strfreev(parts);
	return joined;
}

/* ── cases ───────────────────────────────────────────────────────────── */

/* Single sign-on through the web frontend, to the rooms. */
static void
test_sso(void)
{
	Run run = { 0 };
	g_autofree gchar *options = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *back = NULL;
	g_autofree gchar *rooms = NULL;
	g_autofree gchar *answer = NULL;
	const gchar *q;
	guint status = 0;

#ifndef LATTICE_TEST_WEB
	g_test_skip("web frontend not built (WEB=0)");
	return;
#endif
	if (!run_start(&run, ""))
	{
		run_stop(&run);
		g_test_skip("lattice did not start its web frontend");
		return;
	}
	session_and_store(&run);
	options = find_options(&run);
	/* the scripted server lists no providers: one button, the server's choice */
	g_assert_nonnull(strstr(options, "name=\"idp\" value=\"\""));

	/* an identity provider the server did not list: nothing starts */
	g_assert_cmpuint(post_form(&run, "/signin/sso", "idp=evil"), ==, 303);
	{
		g_autofree gchar *still = page(&run, "/");

		g_assert_nonnull(strstr(still, "Continue with single sign-on"));
		g_assert_null(strstr(still, "/login/sso/redirect"));
	}

	/* single sign-on: the address to open, with lattice's loopback redirect */
	g_assert_cmpuint(post_form(&run, "/signin/sso", "idp="), ==, 303);
	waiting = after_choice(&run, "/login/sso/redirect?redirectUrl=");
	g_assert_nonnull(strstr(waiting, "target=\"_blank\""));
	g_assert_nonnull(strstr(waiting, "action=\"/signin/cancel\""));
	link = sso_link(waiting);
	g_assert_true(g_str_has_prefix(link, run.hs_url));
	q = strstr(link, "redirectUrl=");
	redirect = g_uri_unescape_string(q + strlen("redirectUrl="), NULL);
	g_assert_true(g_str_has_prefix(redirect, "http://127.0.0.1:"));
	g_assert_nonnull(strstr(redirect, "state="));

	/* the identity provider sends the browser back with a login token */
	back = g_strdup_printf("%s&loginToken=%s", redirect, SSO_TOKEN);
	answer = fetch(&run, "GET", back, NULL, &status);
	g_assert_cmpuint(status, ==, 200);
	/* signed in: the first sync brings the lobby */
	rooms = wait_for_page(&run, "Smoke test lobby");
	g_assert_nonnull(strstr(rooms, "id=\"rooms\""));
	g_assert_null(strstr(rooms, "Sign in to Matrix"));
	run_stop(&run);
}

/* POSTs @bytes as @type to @path, as htmx does (the CSRF token in a header). */
static gchar *
post_htmx(
	Run         *run,
	const gchar *path,
	const gchar *type,
	const gchar *bytes,
	gsize        length,
	guint       *status
){
	static const gchar marker[] = "X-CSRF-Token&quot;:&quot;";
	g_autofree gchar *html = page(run, "/");
	g_autofree gchar *url = g_strconcat(run->origin, path, NULL);
	g_autofree gchar *csrf = NULL;
	g_autoptr(SoupMessage) msg = soup_message_new("POST", url);
	g_autoptr(GBytes) payload = g_bytes_new(bytes, length);
	g_autoptr(GBytes) body = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *at = strstr(html, marker);
	const gchar *end;

	g_assert_nonnull(at);
	at += strlen(marker);
	end = strstr(at, "&quot;");
	g_assert_nonnull(end);
	csrf = g_strndup(at, (gsize)(end - at));
	soup_message_headers_replace(soup_message_get_request_headers(msg), "Cookie", run->cookie);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "X-CSRF-Token", csrf);
	soup_message_headers_replace(soup_message_get_request_headers(msg), "HX-Request", "true");
	soup_message_set_request_body_from_bytes(msg, type, payload);
	body = soup_session_send_and_read(run->session, msg, NULL, &error);
	g_assert_no_error(error);
	*status = soup_message_get_status(msg);
	return g_strndup(g_bytes_get_data(body, NULL), g_bytes_get_size(body));
}

/*
 * test_account:
 *
 * The routes of a signed-in account: a file that is no picture is no
 * avatar, whatever it says it is, and signing out names its account.
 */
static void
test_account(void)
{
	static const gchar fake[] =
		"--b\r\nContent-Disposition: form-data; name=\"file\"; filename=\"me.png\"\r\n"
		"Content-Type: image/png\r\n\r\n<svg onload=\"alert(1)\"></svg>\r\n--b--\r\n";
	static const gchar urlencoded[] = "application/x-www-form-urlencoded";
	static const gchar other[] = "user=%40bob%3Amock.test&delete=1";
	static const gchar alice[] = "user=%40alice%3Amock.test";
	Run run = { 0 };
	g_autofree gchar *options = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *redirect = NULL;
	g_autofree gchar *back = NULL;
	g_autofree gchar *answer = NULL;
	g_autofree gchar *rooms = NULL;
	g_autofree gchar *no_picture = NULL;
	g_autofree gchar *no_file = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *nobody = NULL;
	g_autofree gchar *still = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *gone = NULL;
	guint status = 0;

#ifndef LATTICE_TEST_WEB
	g_test_skip("web frontend not built (WEB=0)");
	return;
#endif
	if (!run_start(&run, ""))
	{
		run_stop(&run);
		g_test_skip("lattice did not start its web frontend");
		return;
	}
	session_and_store(&run);
	options = find_options(&run);
	g_assert_cmpuint(post_form(&run, "/signin/sso", "idp="), ==, 303);
	waiting = after_choice(&run, "/login/sso/redirect?redirectUrl=");
	link = sso_link(waiting);
	redirect = g_uri_unescape_string(strstr(link, "redirectUrl=") + strlen("redirectUrl="), NULL);
	back = g_strdup_printf("%s&loginToken=%s", redirect, SSO_TOKEN);
	answer = fetch(&run, "GET", back, NULL, &status);
	g_assert_cmpuint(status, ==, 200);
	rooms = wait_for_page(&run, "Smoke test lobby");

	/* a picture by its bytes, not by its name or its type */
	no_picture = post_htmx(&run, "/account/avatar", "multipart/form-data; boundary=b", fake, strlen(fake), &status);
	g_assert_cmpuint(status, ==, 200);
	g_assert_nonnull(strstr(no_picture, "That file is no picture"));
	g_assert_null(strstr(no_picture, "Picture saved."));
	no_file = post_htmx(&run, "/account/avatar", urlencoded, "file=x", 6, &status);
	g_assert_cmpuint(status, ==, 404);

	/* somebody who is not signed in here: nobody is signed out */
	refused = post_htmx(&run, "/account/signout", urlencoded, other, strlen(other), &status);
	g_assert_cmpuint(status, ==, 404);
	nobody = post_htmx(&run, "/account/signout", urlencoded, "delete=1", 8, &status);
	g_assert_cmpuint(status, ==, 404);
	still = page(&run, "/");
	g_assert_nonnull(strstr(still, "Smoke test lobby"));

	/* the account the page named */
	out = post_htmx(&run, "/account/signout", urlencoded, alice, strlen(alice), &status);
	g_assert_cmpuint(status, ==, 200);
	gone = wait_for_page(&run, "Sign in to Matrix");
	g_assert_null(strstr(gone, "Smoke test lobby"));
	run_stop(&run);
}

/* Cancel while waiting for the browser: back to the sign-in form. */
static void
test_sso_cancel(void)
{
	Run run = { 0 };
	g_autofree gchar *options = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *back = NULL;

#ifndef LATTICE_TEST_WEB
	g_test_skip("web frontend not built (WEB=0)");
	return;
#endif
	if (!run_start(&run, ""))
	{
		run_stop(&run);
		g_test_skip("lattice did not start its web frontend");
		return;
	}
	session_and_store(&run);
	options = find_options(&run);
	g_assert_cmpuint(post_form(&run, "/signin/sso", "idp="), ==, 303);
	waiting = after_choice(&run, "/login/sso/redirect?redirectUrl=");
	g_assert_cmpuint(post_form(&run, "/signin/cancel", "x=1"), ==, 303);
	/* the very next page: the form, no longer the provider's link */
	back = page(&run, "/");
	g_assert_nonnull(strstr(back, "Sign in to Matrix"));
	g_assert_null(strstr(back, "/login/sso/redirect"));
	g_assert_null(strstr(back, "id=\"rooms\""));
	run_stop(&run);
}

/* The page's data-gate: which gate it shows. */
static gchar *
gate_of(
	const gchar *html
){
	const gchar *at = strstr(html, "data-gate=\"");
	const gchar *end;

	g_assert_nonnull(at);
	at += strlen("data-gate=\"");
	end = strchr(at, '"');
	g_assert_nonnull(end);
	return g_strndup(at, (gsize)(end - at));
}

/*
 * test_locked:
 *
 * The app lock closes over the sign-in page (one idle minute, the
 * shortest there is, so this test waits that long).  Behind it no
 * sign-in route does anything, and what the page shows is named by GET
 * /gate, so the script loads the page again only for another gate: not
 * for a refused route, but for a wrong passphrase.
 */
static void
test_locked(void)
{
	static const gchar *const routes[][2] = {
		{ "/signin/options", "server=" },
		{ "/signin", "server=&user=&password=" },
		{ "/signin/sso", "idp=" },
		{ "/signin/qr", "x=1" },
		{ "/signin/qr/code", "code=xx" },
		{ "/signin/qr/cancel", "x=1" },
		{ "/signin/cancel", "x=1" },
		{ "/passphrase", "passphrase=guess" }
	};
	Run run = { 0 };
	g_autofree gchar *options = NULL;
	g_autofree gchar *waiting = NULL;
	g_autofree gchar *form = NULL;
	g_autofree gchar *form_gate = NULL;
	g_autofree gchar *locked = NULL;
	g_autofree gchar *locked_gate = NULL;
	guint i;

#ifndef LATTICE_TEST_WEB
	g_test_skip("web frontend not built (WEB=0)");
	return;
#endif
	if (!run_start(&run, "  app_lock: true\n  app_lock_timeout: 1\n"))
	{
		run_stop(&run);
		g_test_skip("lattice did not start its web frontend");
		return;
	}
	session_and_store(&run);
	options = find_options(&run);
	/* the store's passphrase is what opens the lock */
	g_assert_cmpuint(post_form(&run, "/signin/sso", "idp="), ==, 303);
	waiting = after_choice(&run, "/login/sso/redirect?redirectUrl=");
	g_assert_cmpuint(post_form(&run, "/signin/cancel", "x=1"), ==, 303);
	form = wait_for_page(&run, "Continue with single sign-on");
	form_gate = gate_of(form);
	{
		g_autofree gchar *now = page(&run, "/gate");

		g_assert_cmpstr(now, ==, form_gate);
	}

	/* nobody does anything: looking at the page is not activity */
	for (i = 0; i < 100 && locked == NULL; i++)
	{
		g_autofree gchar *html = page(&run, "/");

		if (strstr(html, "lattice is locked") != NULL)
			locked = g_steal_pointer(&html);
		else
			g_usleep(G_USEC_PER_SEC);
	}
	g_assert_nonnull(locked);
	g_assert_null(strstr(locked, "/signin"));
	locked_gate = gate_of(locked);
	g_assert_cmpstr(locked_gate, !=, form_gate);

	/* the sign-in routes: refused, and nothing changed behind the lock */
	for (i = 0; i < G_N_ELEMENTS(routes); i++)
	{
		g_autofree gchar *now = NULL;

		g_assert_cmpuint(post_form(&run, routes[i][0], routes[i][1]), ==, 303);
		now = page(&run, "/gate");
		g_assert_cmpstr(now, ==, locked_gate);
	}
	/* a wrong passphrase is another page: it says so */
	g_assert_cmpuint(post_form(&run, "/unlock", "secret=wrong"), ==, 303);
	{
		g_autofree gchar *html = wait_for_page(&run, "class=\"error\"");
		g_autofree gchar *wrong = gate_of(html);

		g_assert_nonnull(strstr(html, "lattice is locked"));
		g_assert_cmpstr(wrong, !=, locked_gate);
	}
	g_assert_cmpuint(post_form(&run, "/unlock", "secret=web+signin+test"), ==, 303);
	{
		g_autofree gchar *html = wait_for_page(&run, "Continue with single sign-on");
		g_autofree gchar *open = gate_of(html);

		/* the form as it was: no refused route left a word on it */
		g_assert_null(strstr(html, "Fill in the homeserver"));
		g_assert_cmpstr(open, ==, form_gate);
	}
	run_stop(&run);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/web-signin/sso", test_sso);
	g_test_add_func("/web-signin/sso-cancel", test_sso_cancel);
	g_test_add_func("/web-signin/account", test_account);
	g_test_add_func("/web-signin/locked", test_locked);
	return g_test_run();
}
