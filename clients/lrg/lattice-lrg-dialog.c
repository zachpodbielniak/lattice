/* lattice-lrg-dialog.c - pages over the window: sign-in, lock, questions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One page at a time, in the middle of the window, over a veil that keeps
 * the pointer from everything behind it.  The page is rebuilt when it is
 * opened and thrown away when it closes, so no field outlives its page.
 *
 * Secrets: password, PIN and passphrase fields are masked, their text is
 * overwritten as soon as it is handed over (lattice_lrg_lattice_lrg_take_secret()), and none is
 * ever shown, logged or kept.
 *
 * Locked, the lock page is all there is: the shell hides every panel, the
 * pictures are dropped, and only the scene moves behind the page.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define PAGE_PAD (26.0f)
#define ROW_GAP  (12.0f)

enum
{
	HIT_YES = 1,
	HIT_NO,
	HIT_METHOD_PASSWORD,
	HIT_METHOD_SSO,
	HIT_METHOD_OIDC,
	HIT_METHOD_QR
};

typedef enum
{
	LOGIN_SERVER,
	LOGIN_PROBING,
	LOGIN_METHOD,
	LOGIN_PASSWORD,
	LOGIN_BROWSER,
	LOGIN_WORKING
} LoginStep;

/* The open page's state; there is one, kept on the page's view. */
typedef struct
{
	LrgPage           page;
	gchar            *title;
	gchar            *text;
	gchar            *yes;
	gchar            *error;
	LrgTextLayout    *layout;         /* the text, wrapped */
	LrgTextInput     *fields[2];
	guint             n_fields;
	LrgTextArea      *reader;
	LatticeLrgAnswer  answer;
	gpointer          answer_data;
	GDestroyNotify    answer_destroy; /* when it was not answered with yes */
	LatticeLrgForm   *about;          /* the form that asked, or NULL; counted */
	GTask            *task;           /* a passphrase being asked for */
	gboolean          create;
	gboolean          busy;
	gboolean          long_text;      /* it does not fit: the reader has it, to be scrolled */
	gchar            *late_error;     /* of a sign-in that ended while the page was put aside */
	gint              asked;          /* the button answered next, see ask() */

	LoginStep         step;
	LatticeHomeserver *server;
	LatticeAccount    *account;
	GCancellable      *cancel;
	gchar            *address;
	gchar            *user;           /* the name typed last, for another try */
	gchar            *uri;            /* the page the browser was given */
} Page;

static Page *
page_of(
	LatticeLrgBackend *self
){
	return self->page_view != NULL ? self->page_view->data : NULL;
}

/*
 * lattice_lrg_take_secret:
 *
 * The text of a field, whose own copy is overwritten and emptied.  Free
 * with lattice_secret_free().
 */
gchar *
lattice_lrg_take_secret(
	LrgTextInput *field
){
	const gchar *text = lrg_text_input_get_text(field);
	gchar *copy = g_strdup(text != NULL ? text : "");
	gsize n = strlen(copy);
	g_autofree gchar *blank = g_strnfill(n, 'x');
	volatile gchar *p = (volatile gchar *)text;
	gsize i;

	for (i = 0; i < n; i++)
		p[i] = 'x';
	lrg_text_input_set_text(field, blank);
	lrg_text_input_set_text(field, "");
	return copy;
}

/* An ordinary field's text without the space around it; never NULL. */
static gchar *
field_text(
	LrgTextInput *field
){
	const gchar *text = lrg_text_input_get_text(field);

	return g_strstrip(g_strdup(text != NULL ? text : ""));
}

static void
page_free(
	gpointer data
){
	Page *page = data;

	if (page->answer_destroy != NULL)
		page->answer_destroy(page->answer_data);
	if (page->about != NULL)
		lattice_lrg_form_unref(page->about);
	g_free(page->title);
	g_free(page->text);
	g_free(page->yes);
	g_free(page->error);
	g_free(page->uri);
	g_free(page->address);
	g_free(page->user);
	g_free(page->late_error);
	g_clear_object(&page->layout);
	if (page->task != NULL)
	{
		g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
		g_clear_object(&page->task);
	}
	if (page->cancel != NULL)
		g_cancellable_cancel(page->cancel);
	g_clear_object(&page->cancel);
	g_clear_object(&page->server);
	g_clear_object(&page->account);
	g_free(page);
}

/* ── the page as a widget ─────────────────────────────────────────────── */

static gboolean
is_wide(
	Page *page
){
	return page->page == LRG_PAGE_TEXT;
}

/* The buttons of a page that offers more than one way on. */
static guint
n_choices(
	Page *page
){
	if (page->page != LRG_PAGE_LOGIN || page->step != LOGIN_METHOD || page->server == NULL)
		return 0;
	return (lattice_homeserver_supports_password(page->server) ? 1 : 0) +
	       (lattice_homeserver_supports_sso(page->server) ? 1 : 0) +
	       (lattice_homeserver_supports_oidc(page->server) ? 1 : 0) +
	       (lattice_homeserver_supports_qr_login(page->server) ? 1 : 0);
}

/* Whether the sign-in page can be put away: somebody is signed in. */
static gboolean
can_leave(
	LatticeLrgBackend *self
){
	return lattice_lrg_accounts_signed_in(self) != NULL;
}

/* The height the text wants. */
static gfloat
text_wanted(
	Page   *page,
	gfloat  width
){
	gfloat h = 0.0f;

	if (page->layout == NULL)
		return 0.0f;
	lrg_text_layout_set_width(page->layout, width - PAGE_PAD * 2.0f);
	lrg_text_layout_get_size(page->layout, NULL, &h);
	return h + ROW_GAP;
}

/* The height it has over the entries: none when it is in the reader. */
static gfloat
text_height(
	Page   *page,
	gfloat  width
){
	return page->long_text ? 0.0f : text_wanted(page, width);
}


static gfloat
page_measure(
	LatticeLrgView *view,
	gfloat          width
){
	Page *page = view->data;
	/* as much as the text wants; page_layout() sees what there is */
	gfloat h = PAGE_PAD * 2.0f + 34.0f + text_wanted(page, width);

	h += (gfloat)page->n_fields * (40.0f + ROW_GAP);
	h += (gfloat)n_choices(page) * (40.0f + ROW_GAP);
	if (is_wide(page))
		h += (gfloat)view->lattice->height;     /* as tall as there is room for */
	if (page->error != NULL)
		h += 26.0f;
	return h + 48.0f;
}

static void
page_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	Page *page = view->data;
	gfloat y;
	guint i;

	/*
	 * A question longer than the window: a server list, all that a plugin
	 * asks for.  It is read to its end in the reader, over the buttons,
	 * never drawn across them.
	 */
	if (page->page == LRG_PAGE_CONFIRM && page->reader != NULL)
	{
		page->long_text = PAGE_PAD * 2.0f + 34.0f + text_wanted(page, width) + 48.0f > height + 1.0f;
		lrg_widget_set_visible(LRG_WIDGET(page->reader), page->long_text);
		/* the arrows read on */
		if (page->long_text && lrg_canvas_get_focused_widget(view->lattice->canvas) == NULL)
			lrg_canvas_set_focused_widget(view->lattice->canvas, LRG_WIDGET(page->reader));
	}
	y = PAGE_PAD + 34.0f + text_height(page, width);
	for (i = 0; i < page->n_fields; i++)
	{
		lrg_widget_allocate(LRG_WIDGET(page->fields[i]), PAGE_PAD, y, width - PAGE_PAD * 2.0f, 40.0f);
		y += 40.0f + ROW_GAP;
	}
	if (page->reader != NULL)
		lrg_widget_allocate(LRG_WIDGET(page->reader), PAGE_PAD, y, width - PAGE_PAD * 2.0f,
		                    MAX(40.0f, height - y - PAGE_PAD - 48.0f));
}

static const gchar *
yes_label(
	Page *page
){
	switch (page->page)
	{
	case LRG_PAGE_LOCK:
		return "Unlock";
	case LRG_PAGE_LOGIN:
		return page->step == LOGIN_SERVER ? "Continue" : page->step == LOGIN_PASSWORD ? "Sign in"
		       : page->step == LOGIN_BROWSER && page->uri != NULL ? "Open again" : NULL;
	case LRG_PAGE_TEXT:
		return "Close";
	case LRG_PAGE_PIN:
		return "Set PIN";
	default:
		return page->yes != NULL ? page->yes : "Continue";
	}
}

static const gchar *
no_label(
	LatticeLrgBackend *self,
	Page              *page
){
	GListModel *all;

	switch (page->page)
	{
	case LRG_PAGE_CONFIRM:
	case LRG_PAGE_PIN:
	case LRG_PAGE_PASSPHRASE:
		return "Cancel";
	case LRG_PAGE_LOGIN:
		if (page->step != LOGIN_SERVER)
			return "Back";
		if (can_leave(self))
			return "Cancel";
		/* rooms that are made up are for who has none: an account whose
		 * session ended is still that person's */
		all = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
		return all != NULL && g_list_model_get_n_items(all) > 0 ? NULL : "Demo";
	default:
		return NULL;
	}
}

static void
page_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	Page *page = view->data;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	gfloat at = y + PAGE_PAD + 34.0f;

	lattice_lrg_paint_sheet(self, list, x, y, width, height);
	lattice_lrg_paint_label(self, list, page->title, x + PAGE_PAD, y + PAGE_PAD - 4.0f, width - PAGE_PAD * 2.0f, 20.0f,
	                        LRG_FACE_BOLD, &fg);
	if (page->layout != NULL && !page->long_text)
	{
		lrg_text_layout_paint(page->layout, list, x + PAGE_PAD, at, &dim);
		at += text_height(page, width);
	}
	at += (gfloat)page->n_fields * (40.0f + ROW_GAP);
	if (n_choices(page) > 0)
	{
		static const struct { gint id; const gchar *label; } ways[] = {
			{ HIT_METHOD_PASSWORD, "With a password" }, { HIT_METHOD_SSO, "Single sign-on, in your browser" },
			{ HIT_METHOD_OIDC, "With your account page, in your browser" },
			{ HIT_METHOD_QR, "With a QR code, from another device" }
		};
		guint i;
		gboolean first = TRUE;

		for (i = 0; i < G_N_ELEMENTS(ways); i++)
		{
			gboolean offered = ways[i].id == HIT_METHOD_PASSWORD ? lattice_homeserver_supports_password(page->server)
			                   : ways[i].id == HIT_METHOD_SSO ? lattice_homeserver_supports_sso(page->server)
			                   : ways[i].id == HIT_METHOD_OIDC ? lattice_homeserver_supports_oidc(page->server)
			                   : lattice_homeserver_supports_qr_login(page->server);

			if (!offered)
				continue;
			lattice_lrg_paint_button(view, list, LRG_ICON_NONE, ways[i].label, x + PAGE_PAD, at, width - PAGE_PAD * 2.0f, 40.0f,
			                         first, ways[i].id);
			first = FALSE;
			at += 40.0f + ROW_GAP;
		}
	}
	if (page->error != NULL)
	{
		GrlColor bad = lattice_lrg_color(self->palette.error, 1.0);

		lattice_lrg_paint_label(self, list, page->error, x + PAGE_PAD, y + height - PAGE_PAD - 70.0f,
		                        width - PAGE_PAD * 2.0f, 13.0f, LRG_FACE_REGULAR, &bad);
	}
	{
		const gchar *yes = yes_label(page);
		const gchar *no = no_label(self, page);
		gfloat right = x + width - PAGE_PAD;
		gfloat top = y + height - PAGE_PAD - 38.0f;

		if (yes != NULL)
		{
			gfloat w = MAX(96.0f, lattice_lrg_label_width(self, yes, 13.0f, LRG_FACE_BOLD) + 36.0f);

			lattice_lrg_paint_button(view, list, LRG_ICON_NONE, page->busy ? "One moment" : yes, right - w, top, w, 38.0f, TRUE,
			                         HIT_YES);
			right -= w + 10.0f;
		}
		if (no != NULL)
		{
			lattice_lrg_paint_button(view, list, LRG_ICON_NONE, no, right - 90.0f, top, 90.0f, 38.0f, FALSE, HIT_NO);
			if (page->page == LRG_PAGE_LOGIN && page->step == LOGIN_SERVER && !can_leave(self))
				lattice_lrg_view_tip(view, "Try lattice with rooms that are made up, offline");
		}
	}
}

static void page_accept(LatticeLrgBackend *self, Page *page);
static void probe(LatticeLrgBackend *self, Page *page);
static void login_step(LatticeLrgBackend *self, LoginStep step);
static void login_browser(LatticeLrgBackend *self, Page *page, gboolean oidc);
static void login_qr(LatticeLrgBackend *self, Page *page);

/* Does what the page was last asked for, see ask(). */
static gboolean
on_asked(
	gpointer user_data
){
	LatticeLrgBackend *self = user_data;
	Page *page = page_of(self);
	gint id = page != NULL ? page->asked : 0;

	if (page != NULL)
		page->asked = 0;
	switch (id)
	{
	case HIT_YES:
		page_accept(self, page);
		break;
	case HIT_NO:
		if (page->page == LRG_PAGE_LOGIN && page->step != LOGIN_SERVER)
			login_step(self, LOGIN_SERVER);
		else
		{
			/* nobody is signed in: rooms to look at, without a server */
			if (page->page == LRG_PAGE_LOGIN && !can_leave(self))
			{
				if (no_label(self, page) == NULL)
					break;
				lattice_app_activate_demo(self->app);
				lattice_lrg_open_room(self, LATTICE_DEMO_ROOM_ID);
			}
			lattice_lrg_close_page(self);
		}
		break;
	case HIT_METHOD_PASSWORD:
		login_step(self, LOGIN_PASSWORD);
		break;
	case HIT_METHOD_SSO:
		login_browser(self, page, FALSE);
		break;
	case HIT_METHOD_OIDC:
		login_browser(self, page, TRUE);
		break;
	case HIT_METHOD_QR:
		login_qr(self, page);
		break;
	default:
		break;
	}
	return G_SOURCE_REMOVE;
}

/*
 * ask:
 *
 * A button or Enter: answered from the main loop, not here.  Most answers
 * remove the page or its entries, and the canvas is still handing the
 * event to one of them.
 */
static void
ask(
	LatticeLrgBackend *self,
	Page              *page,
	gint               id
){
	page->asked = id;
	g_idle_add_full(G_PRIORITY_HIGH, on_asked, g_object_ref(self), g_object_unref);
	lattice_lrg_wake(self);
}

static gboolean
page_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	const LatticeLrgHit *hit = lattice_lrg_view_clicked(view, event);

	if (hit != NULL)
		ask(view->lattice, view->data, hit->id);
	return TRUE;
}

static const LatticeLrgViewFuncs page_funcs = { page_measure, page_layout, page_paint, NULL, NULL, page_event };
static const LatticeLrgViewFuncs empty_funcs = { NULL, NULL, NULL, NULL, NULL, NULL };

/* ── opening and closing ──────────────────────────────────────────────── */

static void
set_error(
	LatticeLrgBackend *self,
	const gchar       *text
){
	Page *page = page_of(self);

	if (page == NULL)
		return;
	g_free(page->error);
	page->error = g_strdup(text);
	page->busy = FALSE;
	lattice_lrg_shell_relayout(self);
}

static void
set_text(
	LatticeLrgBackend *self,
	Page              *page,
	const gchar       *title,
	const gchar       *text
){
	g_free(page->title);
	page->title = g_strdup(title);
	g_clear_object(&page->layout);
	if (text != NULL && *text != '\0')
	{
		page->layout = lrg_text_layout_new(text);
		lrg_text_layout_set_fonts(page->layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL,
		                          self->faces[LRG_FACE_MONO]);
		lrg_text_layout_set_font_size(page->layout, 13.5f);
	}
}

static void
on_field_submitted(
	LrgTextInput *input,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	Page *page = page_of(self);

	if (page == NULL)
		return;
	/* Enter in the first of two fields goes to the second */
	if (page->n_fields == 2 && input == page->fields[0])
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(page->fields[1]));
	else
		ask(self, page, HIT_YES);
}

static LrgTextInput *
add_field(
	LatticeLrgBackend *self,
	Page              *page,
	const gchar       *hint,
	const gchar       *text,
	gboolean           secret
){
	LrgTextInput *field = lrg_text_input_new_with_placeholder(hint);

	lrg_text_input_set_password_mode(field, secret);
	if (text != NULL)
		lrg_text_input_set_text(field, text);
	g_signal_connect(field, "submitted", G_CALLBACK(on_field_submitted), self);
	lrg_container_add_child(LRG_CONTAINER(self->page_view), LRG_WIDGET(field));
	g_object_unref(field);
	page->fields[page->n_fields++] = field;
	return field;
}

/* Overwrites and removes the page's fields. */
static void
drop_fields(
	LatticeLrgBackend *self,
	Page              *page
){
	guint n = page->n_fields;
	guint i;

	/* removing one lays the page out, which must not find it */
	page->n_fields = 0;
	for (i = 0; i < n; i++)
	{
		LrgTextInput *field = g_steal_pointer(&page->fields[i]);

		if (lrg_text_input_get_password_mode(field))
			lattice_secret_free(lattice_lrg_take_secret(field));
		lrg_container_remove_child(LRG_CONTAINER(self->page_view), LRG_WIDGET(field));
	}
}

/* Puts an empty page of kind @which in place of the one there is. */
static Page *
new_page(
	LatticeLrgBackend *self,
	LrgPage            which
){
	Page *old = page_of(self);
	Page *page = NULL;

	/* a prompt behind a page would go on taking what an input method writes,
	 * a passphrase too */
	if (which != LRG_PAGE_NONE && self->minibuffer != NULL &&
	    lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		lattice_minibuffer_cancel(self->minibuffer);
	if (old != NULL)
		drop_fields(self, old);
	/* A sign-in goes on under the lock, and under the question for the
	 * store's passphrase, which a daemon asks in the middle of one: its
	 * page comes back afterwards (lattice_lrg_close_page()) */
	if (old != NULL && old->page == LRG_PAGE_LOGIN && (which == LRG_PAGE_LOCK || which == LRG_PAGE_PASSPHRASE))
	{
		self->page_view->data = NULL;
		self->page_view->destroy = NULL;
		g_clear_pointer(&self->parked, page_free);
		self->parked = old;
	}
	if (self->page_view != NULL)
	{
		LatticeLrgView *gone = self->page_view;

		/* removing it lays the shell out, which must not find it */
		self->page_view = NULL;
		lrg_canvas_set_focused_widget(self->canvas, NULL);
		lrg_container_remove_child(LRG_CONTAINER(self->shell), LRG_WIDGET(gone));
	}
	if (which == LRG_PAGE_LOGIN && self->parked != NULL)
		page = g_steal_pointer(&self->parked);
	else if (which != LRG_PAGE_NONE)
	{
		page = g_new0(Page, 1);
		page->page = which;
	}
	self->page = which;
	self->page_view = lattice_lrg_view_new(self, page != NULL ? &page_funcs : &empty_funcs, page, page != NULL ? page_free : NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->page_view));
	g_object_unref(self->page_view);
	lattice_lrg_call_raise_card(self);
	if (page != NULL)
		lrg_widget_set_appear(LRG_WIDGET(self->page_view), LRG_APPEAR_ZOOM, 0.0f);
	lrg_canvas_set_navigation_enabled(self->canvas, page != NULL);
	lattice_lrg_shell_relayout(self);
	return page;
}

/* How many entries the page has; for the headless scripts. */
guint
lattice_lrg_dialog_n_fields(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	return page != NULL ? page->n_fields : 0;
}

/* What the page in front says, or NULL; for tests. */
const gchar *
lattice_lrg_dialog_get_text(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	return page != NULL && page->layout != NULL ? lrg_text_layout_get_text(page->layout) : NULL;
}

/* What of a question is to be scrolled, or NULL when it fits; for tests. */
LrgTextArea *
lattice_lrg_dialog_get_reader(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	return page != NULL && page->reader != NULL && lrg_widget_get_visible(LRG_WIDGET(page->reader)) ? page->reader : NULL;
}

/* How many ways to sign in the page offers; for the headless scripts. */
guint
lattice_lrg_dialog_n_choices(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	return page != NULL ? n_choices(page) : 0;
}

/*
 * lattice_lrg_dialog_key:
 *
 * A key on a page without an entry: Enter takes the first way to sign in, a
 * digit the one with that number, and Enter puts a text away; "y" answers a question, never Enter, which may still be
 * meant for what was there before.  Returns whether it was used.
 */
gboolean
lattice_lrg_dialog_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	Page *page = page_of(self);
	gboolean enter = strcmp(key, "RET") == 0;

	if (page == NULL || page->n_fields > 0)
		return FALSE;
	if (enter && n_choices(page) > 0)
		ask(self, page, lattice_homeserver_supports_password(page->server) ? HIT_METHOD_PASSWORD
		                : lattice_homeserver_supports_sso(page->server) ? HIT_METHOD_SSO : HIT_METHOD_OIDC);
	else if (key[0] >= '1' && key[0] <= '9' && key[1] == '\0' && (guint)(key[0] - '0') <= n_choices(page))
	{
		const gint ways[] = {
			lattice_homeserver_supports_password(page->server) ? HIT_METHOD_PASSWORD : 0,
			lattice_homeserver_supports_sso(page->server) ? HIT_METHOD_SSO : 0,
			lattice_homeserver_supports_oidc(page->server) ? HIT_METHOD_OIDC : 0,
			lattice_homeserver_supports_qr_login(page->server) ? HIT_METHOD_QR : 0
		};
		gint left = key[0] - '0';
		guint i;

		for (i = 0; i < G_N_ELEMENTS(ways); i++)
			if (ways[i] != 0 && --left == 0)
				ask(self, page, ways[i]);
	}
	else if ((enter && page->page == LRG_PAGE_TEXT) || (page->page == LRG_PAGE_CONFIRM && strcmp(key, "y") == 0))
		ask(self, page, HIT_YES);
	else
		return FALSE;
	return TRUE;
}

/* The page's Back or Cancel, as its button gives it; for Escape. */
void
lattice_lrg_dialog_back(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	/* Escape does not start the demo */
	if (page != NULL && no_label(self, page) != NULL && (page->page != LRG_PAGE_LOGIN || page->step != LOGIN_SERVER || can_leave(self)))
		ask(self, page, HIT_NO);
}

/* Forgets a sign-in that was put aside; for the end. */
void
lattice_lrg_dialog_clear(
	LatticeLrgBackend *self
){
	g_clear_pointer(&self->parked, page_free);
}

void
lattice_lrg_close_page(
	LatticeLrgBackend *self
){
	if (lattice_lrg_is_locked(self) && self->page == LRG_PAGE_LOCK)
		return;
	(void)new_page(self, LRG_PAGE_NONE);
	/* the store's passphrase may be asked for while the lock is closed */
	if (lattice_lrg_is_locked(self))
	{
		lattice_lrg_open_page(self, LRG_PAGE_LOCK);
		return;
	}
	if (self->parked != NULL)
	{
		Page *page = new_page(self, LRG_PAGE_LOGIN);
		g_autofree gchar *late = g_steal_pointer(&page->late_error);

		login_step(self, page->step);
		/* the server's answer went by unseen, unless the store comes first */
		if (page->step == LOGIN_PROBING && self->login_address == NULL)
			probe(self, page);
		if (late != NULL)
			set_error(self, late);
		return;
	}
	if (self->pane->controller != NULL && !lattice_keymap_is_modal(self->keymap) && !lattice_lrg_form_is_open(self))
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	else
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_timeline_seen(self->pane);
}

static void
focus_first(
	LatticeLrgBackend *self,
	Page              *page
){
	if (page == NULL)
		return;
	lrg_canvas_set_focused_widget(self->canvas, page->n_fields > 0 ? LRG_WIDGET(page->fields[0])
	                              : page->reader != NULL && lrg_widget_get_visible(LRG_WIDGET(page->reader)) ? LRG_WIDGET(page->reader) : NULL);
}

/* The keyboard back to the open page's first entry. */
void
lattice_lrg_dialog_focus(
	LatticeLrgBackend *self
){
	focus_first(self, page_of(self));
}

/* A text that is read, not changed, and scrolls when it is long. */
static void
add_reader(
	LatticeLrgBackend *self,
	Page              *page,
	const gchar       *text,
	LrgFace            face,
	gfloat             size
){
	page->reader = lrg_text_area_new();
	lrg_text_area_set_editable(page->reader, FALSE);
	lrg_text_layout_set_fonts(lrg_text_area_get_layout(page->reader), self->faces[face], NULL, NULL, self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(lrg_text_area_get_layout(page->reader), size);
	lrg_text_area_set_text(page->reader, text);
	lrg_container_add_child(LRG_CONTAINER(self->page_view), LRG_WIDGET(page->reader));
	g_object_unref(page->reader);
}

/* Something to read and copy: a message's source, a list of keys. */
void
lattice_lrg_show_text(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text
){
	Page *page;

	if (lattice_lrg_is_locked(self))
		return;
	/* a plugin may show something at any time: not in place of a question */
	if (self->page != LRG_PAGE_NONE && self->page != LRG_PAGE_TEXT)
	{
		lattice_lrg_set_status(self, title);
		return;
	}
	page = new_page(self, LRG_PAGE_TEXT);
	set_text(self, page, title, NULL);
	add_reader(self, page, text, LRG_FACE_MONO, 13.0f);
	focus_first(self, page);
}

static void
open_question(
	LatticeLrgBackend *self,
	LatticeLrgForm    *about,
	const gchar       *title,
	const gchar       *text,
	const gchar       *yes,
	LatticeLrgAnswer   answer,
	gpointer           user_data,
	GDestroyNotify     destroy
){
	Page *page;

	/* the page that asks went away meanwhile: with it, what it asks about */
	if (lattice_lrg_is_locked(self) || (about != NULL && about->closed))
	{
		if (destroy != NULL)
			destroy(user_data);
		return;
	}
	page = new_page(self, LRG_PAGE_CONFIRM);
	set_text(self, page, title, text);
	page->yes = g_strdup(yes);
	page->answer = answer;
	page->answer_data = user_data;
	page->answer_destroy = destroy;
	page->about = about != NULL ? lattice_lrg_form_ref(about) : NULL;
	/* it takes the text's place when that does not fit: page_layout() */
	if (text != NULL && *text != '\0')
	{
		add_reader(self, page, text, LRG_FACE_REGULAR, 13.5f);
		lrg_widget_set_visible(LRG_WIDGET(page->reader), FALSE);
		lattice_lrg_shell_relayout(self);
	}
	focus_first(self, page);
}

/* A question; @answer runs only when it is answered with yes. */
void
lattice_lrg_ask(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text,
	const gchar       *yes,
	LatticeLrgAnswer   answer,
	gpointer           user_data
){
	open_question(self, NULL, title, text, yes, answer, user_data, NULL);
}

void
lattice_lrg_ask_text(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *text,
	const gchar       *yes,
	LatticeLrgAnswer   answer,
	gpointer           user_data,
	GDestroyNotify     destroy
){
	open_question(self, NULL, title, text, yes, answer, user_data, destroy);
}

/*
 * lattice_lrg_ask_full:
 * @about: the form that asks
 * @destroy: frees @user_data when it is not answered with yes (then @answer
 *   has it)
 *
 * A question of a form's.  It goes when the form does: after another account
 * was chosen, say, a yes would be about that one.
 */
void
lattice_lrg_ask_full(
	LatticeLrgForm   *about,
	const gchar      *title,
	const gchar      *text,
	const gchar      *yes,
	LatticeLrgAnswer  answer,
	gpointer          user_data,
	GDestroyNotify    destroy
){
	open_question(about->self, about, title, text, yes, answer, user_data, destroy);
}

/* Forms were closed: a question of one of them is withdrawn. */
void
lattice_lrg_dialog_forms_closed(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);

	if (page != NULL && page->page == LRG_PAGE_CONFIRM && page->about != NULL && page->about->closed)
		lattice_lrg_close_page(self);
}

/* A question that was withdrawn: its page goes, if it is still there. */
static gboolean
on_withdrawn_idle(
	gpointer user_data
){
	GTask *task = user_data;
	LatticeLrgBackend *self = g_object_get_data(G_OBJECT(task), "lattice-lrg-backend");
	Page *page = self->canvas != NULL ? page_of(self) : NULL;

	if (page != NULL && page->page == LRG_PAGE_PASSPHRASE && page->task == task)
		lattice_lrg_close_page(self);
	return G_SOURCE_REMOVE;
}

/* Another client of the daemon answered first.  From the main loop: this is
 * called while the cancellable is locked, and the page's end finishes the
 * task that listens to it. */
static void
on_withdrawn(
	GCancellable *cancellable,
	gpointer      user_data
){
	(void)cancellable;
	g_idle_add_full(G_PRIORITY_DEFAULT, on_withdrawn_idle, g_object_ref(user_data), g_object_unref);
}

/* The passphrase of the secret store; @task gets it or is cancelled. */
void
lattice_lrg_ask_passphrase(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *detail,
	gboolean           create,
	GTask             *task
){
	Page *page = new_page(self, LRG_PAGE_PASSPHRASE);

	set_text(self, page, title, detail);
	page->create = create;
	page->task = g_object_ref(task);
	g_object_set_data_full(G_OBJECT(task), "lattice-lrg-backend", g_object_ref(self), g_object_unref);
	if (g_task_get_cancellable(task) != NULL)
		g_signal_connect_object(g_task_get_cancellable(task), "cancelled", G_CALLBACK(on_withdrawn), task, 0);
	add_field(self, page, "Passphrase", NULL, TRUE);
	if (create)
		add_field(self, page, "The same again", NULL, TRUE);
	focus_first(self, page);
}

/* ── the app lock ─────────────────────────────────────────────────────── */

gboolean
lattice_lrg_is_locked(
	LatticeLrgBackend *self
){
	return self->app == NULL || lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app));
}

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error) && self->page == LRG_PAGE_LOCK)
	{
		set_error(self, error->message);
		focus_first(self, page_of(self));
	}
	g_object_unref(self);
}

static void
on_pin_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_set_status(self, lattice_app_lock_set_secret_finish(LATTICE_APP_LOCK(source), result, &error)
	                       ? "The app-lock PIN is set" : error->message);
	g_object_unref(self);
}

/*
 * lattice_lrg_lock_changed:
 *
 * The app lock closed or opened.  Closing it drops what the graphics card
 * holds of the rooms: the pictures, the laid out texts and any particle
 * still flying.
 */
void
lattice_lrg_lock_changed(
	LatticeLrgBackend *self
){
	guint i;

	if (!lattice_lrg_is_locked(self))
	{
		if (self->page == LRG_PAGE_LOCK)
			lattice_lrg_close_page(self);
		lattice_lrg_panes_foreach(self, lattice_lrg_timeline_redraw);
		/* a room opened behind the lock was kept from the account */
		if (self->room_untold)
			lattice_lrg_tell_shown(self);
		lattice_lrg_accounts_check(self);
		return;
	}
	lattice_minibuffer_cancel(self->minibuffer);
	/* nobody is recorded behind a lock */
	lattice_lrg_voice_leave(self);
	lattice_lrg_close_forms(self);
	lattice_lrg_close_picker(self);
	lattice_lrg_close_menu(self);
	lattice_lrg_close_viewer(self);
	lattice_lrg_video_clear(self);
	/* widgets may show what people wrote */
	lattice_lrg_dashboard_settle(self);
	lattice_lrg_media_clear(self);
	/* the rows hold custom emoji of their own */
	lattice_lrg_panes_foreach(self, lattice_lrg_timeline_redraw);
	g_hash_table_remove_all(self->labels);
	g_clear_pointer(&self->status, g_free);
	for (i = LRG_BURST_SEND; i < LRG_N_BURSTS; i++)
		lrg_particle_system_clear(self->particles[i]);
	lattice_lrg_open_page(self, LRG_PAGE_LOCK);
}

/*
 * lattice_lrg_lock_gate:
 * @input: what the user did since the last turn of the loop
 *
 * Asked before anything else sees @input (keys, buttons, touches, an input
 * method's text, dropped files), and on every turn, so before anything is
 * drawn: a machine that slept past the lock's time is locked first, and what
 * woke it goes nowhere.
 *
 * Returns: whether the lock closed just now; @input is empty then
 */
gboolean
lattice_lrg_lock_gate(
	LatticeLrgBackend *self,
	LrgCanvasInput    *input
){
	gfloat x = input->pointer_x;
	gfloat y = input->pointer_y;

	if (lattice_lrg_is_locked(self) ||
	    !lattice_app_lock_check_idle(lattice_app_get_app_lock(self->app), g_get_monotonic_time()))
		return FALSE;
	lrg_canvas_input_init(input);
	input->pointer_x = x;
	input->pointer_y = y;
	return TRUE;
}

/* ── signing in ───────────────────────────────────────────────────────── */

static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	LatticeHomeserver *server = lattice_account_manager_probe_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	Page *page = page_of(self);

	/* the page may have gone back, or away; and a server that was given up
	 * says nothing about the one that is asked by now */
	if (page != NULL && page->page == LRG_PAGE_LOGIN && page->step == LOGIN_PROBING &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
	{
		if (server != NULL)
		{
			g_set_object(&page->server, server);
			login_step(self, n_choices(page) == 0 && lattice_homeserver_supports_password(server) &&
			                 !lattice_homeserver_supports_sso(server) && !lattice_homeserver_supports_oidc(server)
			                 ? LOGIN_PASSWORD : LOGIN_METHOD);
			if (page->step == LOGIN_METHOD && n_choices(page) == 0)
				set_error(self, "This server offers no way to sign in that this frontend knows");
		}
		else
		{
			login_step(self, LOGIN_SERVER);
			set_error(self, error->message);
		}
	}
	g_clear_object(&server);
	g_object_unref(self);
}

static void
probe(
	LatticeLrgBackend *self,
	Page              *page
){
	g_clear_object(&page->cancel);
	page->cancel = g_cancellable_new();
	lattice_account_manager_probe_async(lattice_app_get_accounts(self->app), page->address, page->cancel, on_probed,
	                                    g_object_ref(self));
}

/*
 * on_store_unlocked:
 *
 * The secret store is open, or not: only then is the server asked.  Asking
 * for the passphrase may have put the sign-in page aside.
 */
static void
on_store_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	g_autofree gchar *address = g_steal_pointer(&self->login_address);
	Page *page = self->parked != NULL ? self->parked : page_of(self);

	/* closing, or gone back */
	if (self->app != NULL && address != NULL && page != NULL && page->page == LRG_PAGE_LOGIN &&
	    page->step == LOGIN_PROBING)
	{
		/* put aside: it goes on, or says why not, when it comes back */
		if (page == self->parked)
		{
			if (!ok)
			{
				page->step = LOGIN_SERVER;
				g_free(page->late_error);
				page->late_error = g_strdup(error->message);
			}
		}
		else
		{
			login_step(self, ok ? LOGIN_PROBING : LOGIN_SERVER);
			if (ok)
				probe(self, page);
			else
				set_error(self, error->message);
		}
	}
	g_object_unref(self);
}

static void
on_signed_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_login_finish(LATTICE_ACCOUNT(source), result, &error);
	Page *page = self->parked != NULL ? self->parked : page_of(self);

	/* only the sign-in the page is waiting for: one that was cancelled with
	 * Back, or belongs to a page that is gone, has nothing to say here */
	if (page != NULL && page->page == LRG_PAGE_LOGIN && page->account == LATTICE_ACCOUNT(source) &&
	    (page->step == LOGIN_BROWSER || page->step == LOGIN_WORKING))
	{
		LoginStep back = page->step == LOGIN_BROWSER ? LOGIN_METHOD : LOGIN_PASSWORD;
		const gchar *why = ok || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message;

		if (page == self->parked)
		{
			if (ok)
				g_clear_pointer(&self->parked, page_free);
			else
			{
				page->step = back;
				g_free(page->late_error);
				page->late_error = g_strdup(why);
			}
		}
		else if (ok)
			lattice_lrg_close_page(self);
		else
		{
			login_step(self, back);
			if (why != NULL)
				set_error(self, why);
		}
	}
	/*
	 * Back came too late: the server had let them in, the session is kept
	 * and its account is one of the list.  Then it is signed in for good:
	 * the page goes, unless the user is typing or asking another server,
	 * and says so.
	 */
	else if (self->app != NULL && lattice_account_get_signed_in(LATTICE_ACCOUNT(source)))
	{
		g_autofree gchar *line = g_strdup_printf("%s is signed in",
		                                         lattice_account_get_user_id(LATTICE_ACCOUNT(source)));

		if (page != NULL && page != self->parked && page->page == LRG_PAGE_LOGIN && page->step == LOGIN_SERVER && page->n_fields > 0)
		{
			g_autofree gchar *typed = field_text(page->fields[0]);

			if (g_strcmp0(typed, page->address) == 0)
				lattice_lrg_close_page(self);
		}
		lattice_lrg_set_status(self, line);
	}
	g_object_unref(self);
}

/* Waiting for the browser; its address in a field, to be copied. */
static void
show_browser(
	LatticeLrgBackend *self,
	Page              *page
){
	set_text(self, page, "Continue in your browser",
	         page->uri != NULL ? "Sign in on the page that opened. This window goes on by itself when you are done. If no page opened, "
	                             "open this address yourself:"
	                           : "Sign in on the page that opened. This window goes on by itself when you are done.");
	if (page->uri != NULL)
	{
		drop_fields(self, page);
		add_field(self, page, "Address", page->uri, FALSE);
	}
}

static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	LatticeLrgBackend *self = user_data;
	Page *page = self->parked != NULL ? self->parked : page_of(self);

	lattice_lrg_open_uri(self, uri);
	/* where no browser opened, the address can be opened by hand */
	if (page == NULL || page->page != LRG_PAGE_LOGIN || page->account != account || page->step != LOGIN_BROWSER)
		return;
	g_free(page->uri);
	page->uri = g_strdup(uri);
	if (page != self->parked)
	{
		show_browser(self, page);
		lattice_lrg_shell_relayout(self);
	}
}

/* The account signing in; NULL with the page's error set. */
static LatticeAccount *
login_account(
	LatticeLrgBackend *self,
	Page              *page
){
	g_autoptr(GError) error = NULL;

	if (page->account != NULL)
		g_signal_handlers_disconnect_by_data(page->account, self);
	g_clear_object(&page->account);
	page->account = lattice_account_manager_new_account(lattice_app_get_accounts(self->app),
	                                                    lattice_homeserver_get_base_url(page->server), &error);
	if (page->account == NULL)
	{
		set_error(self, error->message);
		return NULL;
	}
	g_signal_connect(page->account, "open-uri", G_CALLBACK(on_open_uri), self);
	return page->account;
}

static void
login_browser(
	LatticeLrgBackend *self,
	Page              *page,
	gboolean           oidc
){
	LatticeAccount *account = login_account(self, page);

	if (account == NULL)
		return;
	g_clear_pointer(&page->uri, g_free);
	login_step(self, LOGIN_BROWSER);
	g_clear_object(&page->cancel);
	page->cancel = g_cancellable_new();
	if (oidc)
		lattice_account_login_oidc_async(account, page->cancel, on_signed_in, g_object_ref(self));
	else
		lattice_account_login_sso_async(account, NULL, page->cancel, on_signed_in, g_object_ref(self));
}

/* The form with the code takes over; without an account at its end the
 * sign-in page comes back (lattice_lrg_accounts_check()). */
static void
login_qr(
	LatticeLrgBackend *self,
	Page              *page
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQrLogin) login = lattice_qr_login_new_sign_in(lattice_app_get_accounts(self->app),
	                                                               lattice_homeserver_get_base_url(page->server), &error);

	if (login == NULL)
	{
		set_error(self, error->message);
		return;
	}
	lattice_lrg_close_page(self);
	lattice_lrg_open_qr_login(self, login);
}

/* Shows one step of signing in, with its fields. */
static void
login_step(
	LatticeLrgBackend *self,
	LoginStep          step
){
	Page *page = page_of(self);

	if (page == NULL || page->page != LRG_PAGE_LOGIN)
		return;
	if (step == LOGIN_SERVER && page->cancel != NULL)
	{
		g_cancellable_cancel(page->cancel);
		g_clear_object(&page->cancel);
	}
	if (step == LOGIN_SERVER)
		g_clear_pointer(&self->login_address, g_free);
	drop_fields(self, page);
	g_clear_pointer(&page->error, g_free);
	page->step = step;
	switch (step)
	{
	case LOGIN_SERVER:
		set_text(self, page, "Sign in", "Which homeserver is your account on?");
		add_field(self, page, "matrix.org", page->address != NULL ? page->address : "matrix.org", FALSE);
		break;
	case LOGIN_PROBING:
		set_text(self, page, "Sign in", "Asking the server how to sign in\xe2\x80\xa6");
		break;
	case LOGIN_METHOD:
		set_text(self, page, lattice_homeserver_get_server_name(page->server), "How do you want to sign in?");
		break;
	case LOGIN_PASSWORD:
		set_text(self, page, lattice_homeserver_get_server_name(page->server), NULL);
		add_field(self, page, "User name", page->user, FALSE);
		add_field(self, page, "Password", NULL, TRUE);
		break;
	case LOGIN_BROWSER:
		show_browser(self, page);
		break;
	case LOGIN_WORKING:
		set_text(self, page, "Signing in\xe2\x80\xa6", NULL);
		break;
	default:
		break;
	}
	focus_first(self, page);
	/* the name is there from the last try: the password is what is missing */
	if (step == LOGIN_PASSWORD && page->user != NULL)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(page->fields[1]));
	/* what is typed takes the place of the name that is offered */
	if (step == LOGIN_SERVER)
		lrg_text_input_select_all(page->fields[0]);
	lattice_lrg_shell_relayout(self);
}

/* ── Enter, or the main button ────────────────────────────────────────── */

static void
page_accept(
	LatticeLrgBackend *self,
	Page              *page
){
	gchar *first = NULL;
	gchar *second = NULL;

	if (page->busy)
		return;
	switch (page->page)
	{
	case LRG_PAGE_CONFIRM:
	{
		LatticeLrgAnswer answer = page->answer;
		gpointer data = page->answer_data;

		/* the answer may open the next page */
		page->answer = NULL;
		page->answer_destroy = NULL;
		lattice_lrg_close_page(self);
		if (answer != NULL)
			answer(self, TRUE, data);
		break;
	}
	case LRG_PAGE_TEXT:
		lattice_lrg_close_page(self);
		break;
	case LRG_PAGE_LOCK:
		first = lattice_lrg_take_secret(page->fields[0]);
		if (*first != '\0')
		{
			set_error(self, NULL);
			page->busy = TRUE;
			lattice_app_lock_unlock_async(lattice_app_get_app_lock(self->app), first, NULL, on_unlocked, g_object_ref(self));
		}
		break;
	case LRG_PAGE_PIN:
	case LRG_PAGE_PASSPHRASE:
		first = lattice_lrg_take_secret(page->fields[0]);
		second = page->n_fields > 1 ? lattice_lrg_take_secret(page->fields[1]) : NULL;
		if (*first == '\0')
			set_error(self, "Enter something first");
		else if (second != NULL && strcmp(first, second) != 0)
			set_error(self, "The two entries differ");
		else if (page->page == LRG_PAGE_PIN)
		{
			lattice_app_lock_set_secret_async(lattice_app_get_app_lock(self->app), first, NULL, on_pin_set, g_object_ref(self));
			lattice_lrg_close_page(self);
		}
		else
		{
			g_autoptr(GTask) task = g_steal_pointer(&page->task);

			lattice_lrg_close_page(self);
			g_task_return_pointer(task, g_steal_pointer(&first), (GDestroyNotify)lattice_secret_free);
		}
		break;
	case LRG_PAGE_LOGIN:
		if (page->step == LOGIN_BROWSER && page->uri != NULL)
			lattice_lrg_open_uri(self, page->uri);
		else if (page->step == LOGIN_SERVER)
		{
			g_autofree gchar *address = field_text(page->fields[0]);

			if (*address == '\0')
			{
				set_error(self, "Enter the homeserver's name");
				break;
			}
			g_free(page->address);
			page->address = g_steal_pointer(&address);
			login_step(self, LOGIN_PROBING);
			/* the store before the server: a session that cannot be kept
			 * would leave a device behind at every try */
			g_free(self->login_address);
			self->login_address = g_strdup(page->address);
			lattice_account_manager_unlock_async(lattice_app_get_accounts(self->app), NULL, on_store_unlocked,
			                                     g_object_ref(self));
		}
		else if (page->step == LOGIN_PASSWORD)
		{
			g_autofree gchar *user = field_text(page->fields[0]);
			LatticeAccount *account;

			first = lattice_lrg_take_secret(page->fields[1]);
			g_free(page->user);
			page->user = *user != '\0' ? g_strdup(user) : NULL;
			if (*user == '\0' || *first == '\0')
			{
				set_error(self, "Enter your user name and password");
				break;
			}
			account = login_account(self, page);
			if (account == NULL)
				break;
			login_step(self, LOGIN_WORKING);
			g_clear_object(&page->cancel);
			page->cancel = g_cancellable_new();
			lattice_account_login_password_async(account, user, first, page->cancel, on_signed_in, g_object_ref(self));
		}
		break;
	default:
		break;
	}
	lattice_secret_free(first);
	lattice_secret_free(second);
}

/* Opens one of the pages that need nothing but their kind. */
void
lattice_lrg_open_page(
	LatticeLrgBackend *self,
	LrgPage            which
){
	Page *page;

	if (which == LRG_PAGE_LOGIN && lattice_app_get_demo(self->app))
	{
		lattice_lrg_set_status(self, "The offline demo has no accounts to add");
		return;
	}
	page = new_page(self, which);
	switch (which)
	{
	case LRG_PAGE_LOCK:
		set_text(self, page, "lattice is locked",
		         lattice_app_lock_get_method(lattice_app_get_app_lock(self->app)) == LATTICE_APP_LOCK_METHOD_PASSPHRASE
		         ? "Enter your passphrase to continue." : "Enter your app-lock PIN or passphrase to continue.");
		add_field(self, page, "PIN or passphrase", NULL, TRUE);
		focus_first(self, page);
		break;
	case LRG_PAGE_PIN:
		set_text(self, page, "Set an app-lock PIN", "Only a salted hash is kept, in your keyring. At least 4 characters.");
		add_field(self, page, "New PIN", NULL, TRUE);
		add_field(self, page, "The same again", NULL, TRUE);
		focus_first(self, page);
		break;
	case LRG_PAGE_LOGIN:
		login_step(self, LOGIN_SERVER);
		break;
	default:
		break;
	}
}

/*
 * lattice_lrg_leave_login:
 *
 * Another client of the daemon signed in while this one still asks who to
 * be.  The page goes, unless a server is typed in or being asked.
 */
void
lattice_lrg_leave_login(
	LatticeLrgBackend *self
){
	Page *page = page_of(self);
	g_autofree gchar *typed = NULL;

	/* under the lock or a question: nothing typed there was kept */
	if (self->parked != NULL && ((Page *)self->parked)->step == LOGIN_SERVER &&
	    ((Page *)self->parked)->address == NULL)
		g_clear_pointer(&self->parked, page_free);
	if (page == NULL || page->page != LRG_PAGE_LOGIN || page->step != LOGIN_SERVER || page->n_fields == 0)
		return;
	typed = field_text(page->fields[0]);
	if (page->address == NULL && (*typed == '\0' || strcmp(typed, "matrix.org") == 0))
		lattice_lrg_close_page(self);
}

gboolean
lattice_lrg_is_covered(
	LatticeLrgBackend *self
){
	return self->page != LRG_PAGE_NONE || lattice_lrg_form_is_open(self);
}
