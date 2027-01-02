/* lattice-web-account.c - the account's pages: profile, look, settings, sign out
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GET /account shows them in the chat pane's place: who is signed in and
 * where to go from there (?page=profile, look, settings, signout), and
 * Security & Privacy (lattice-web-render.c).  A change is a POST that
 * answers with the page's part (#account-part) and what happened.
 *
 * The settings are the options of the schema that this frontend or the
 * library under it follows, in a fixed table: a request can name no other
 * one.  One that loosens a protection is asked about first, when
 * lattice_config_needs_confirmation() says so.  The rest of the options
 * stay with the config file.
 */

#include "lattice-web-private.h"

#include <string.h>

typedef enum
{
	PAGE_ACCOUNT,
	PAGE_PROFILE,
	PAGE_LOOK,
	PAGE_SETTINGS,
	PAGE_SIGNOUT
} Page;

static const struct
{
	const gchar *name;    /* ?page=, NULL for the first one */
	const gchar *title;
} pages[] = {
	{ NULL, "Account" },
	{ "profile", "Profile" },
	{ "look", "Appearance" },
	{ "settings", "Settings" },
	{ "signout", "Sign out" },
};

/* A switch: @on and @off are the option's values for its two states. */
typedef struct
{
	const gchar *key;
	const gchar *title;
	const gchar *text;
	const gchar *on;
	const gchar *off;
	const gchar *ask;     /* what giving up the protection means */
} Switch;

typedef struct
{
	const gchar *title;
	Switch       switches[8];
} Group;

static const Group groups[] = {
	{ "Messages", {
		{ "ui.time_format", "24-hour clock", NULL, "24h", "12h", NULL },
		{ "ui.gif_autoplay", "Play GIFs", "Off: a GIF shows its first picture until you open it.", "always", "never", NULL },
		{ "composer.markdown", "Format as you type", "**bold**, _italic_, `code` and lists.", "true", "false", NULL },
		{ "composer.emoji_completion", "Suggest emoji", "Type : and a name, such as :smile", "true", "false", NULL },
		{ "media.compress_images", "Smaller photos", "Large photos are made smaller before they are sent.",
		  "true", "false", NULL },
		{ "ui.show_hidden_events", "Show technical events", "Room changes that lattice has no words for.",
		  "true", "false", NULL },
	} },
	{ "Privacy", {
		{ "security.send_read_receipts", "Tell others what you have read", NULL, "true", "false", NULL },
		{ "security.send_typing", "Tell others when you type", NULL, "true", "false", NULL },
		{ "security.send_presence", "Show when you are online", NULL, "true", "false",
		  "Everyone you share a room with can see when you are using lattice." },
		{ "security.show_presence", "See who is online", "In direct chats.", "true", "false", NULL },
		{ "security.verify_unencrypted", "Verify with Element",
		  "Element does not encrypt the steps of a verification between your devices.", "true", "false",
		  "Somebody on your server could answer in place of your other device. Tap \"They match\" only when you see "
		  "the same emoji on both screens." },
		{ "security.warn_unverified_devices", "Warn about unverified devices",
		  "Before a message goes to somebody's device that nobody verified.", "true", "false", NULL },
		{ "media.strip_metadata", "Remove photo details", "The place and the camera are taken out of a photo you send.",
		  "true", "false", "People who get your photos may see where and when you took them." },
	} },
};

#define PART "#account-part"

static const Switch *
find_switch(
	const gchar *key
){
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(groups); i++)
		for (j = 0; j < G_N_ELEMENTS(groups[i].switches) && groups[i].switches[j].key != NULL; j++)
			if (g_strcmp0(groups[i].switches[j].key, key) == 0)
				return &groups[i].switches[j];
	return NULL;
}

/* ── the parts ───────────────────────────────────────────────────────── */

static HtmxSection *
card(
	const gchar *title
){
	HtmxSection *section = htmx_section_new();

	lattice_web_dress(section, "card", NULL);
	if (title != NULL)
		lattice_web_adopt(section, lattice_web_dress(htmx_h3_new(), NULL, title));
	return section;
}

/* A form that posts to @action and draws the part again. */
static HtmxForm *
part_form(
	const gchar *action,
	const gchar *cls
){
	HtmxForm *form = htmx_form_new();

	lattice_web_dress(form, cls, NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", PART);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	return form;
}

static HtmxButton *
submit(
	const gchar *label,
	const gchar *cls
){
	HtmxButton *button = htmx_button_new_with_label(label);

	htmx_button_set_button_type(button, HTMX_BUTTON_SUBMIT);
	lattice_web_dress(button, cls, NULL);
	return button;
}

/* A row that opens @url: its name, and what is set there. */
static HtmxA *
nav_row(
	const gchar *label,
	const gchar *value,
	const gchar *url
){
	HtmxA *row = lattice_web_pane_link("/?pane=account", url, "nav-row", NULL);

	lattice_web_adopt(row, lattice_web_span("nav-label", label));
	lattice_web_adopt(row, lattice_web_span("nav-value", value != NULL ? value : ""));
	return row;
}

/* Where @mxc, the active account's own picture, is served: the address
 * differs for each picture, so a new one is loaded. */
static gchar *
picture_url(
	const gchar *mxc
){
	g_autofree gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, mxc, -1);

	return lattice_web_url_with("/account/avatar", "v", sum);
}

/* The account's picture, or its initial. */
static HtmxSpan *
picture(
	LatticeAccount *account,
	const gchar    *id,
	const gchar    *name
){
	const gchar *mxc = account != NULL ? lattice_account_get_avatar_mxc(account) : NULL;
	HtmxSpan *mark = lattice_web_initial(id, name);

	if (mxc != NULL && *mxc != '\0')
	{
		g_autofree gchar *url = picture_url(mxc);
		HtmxImg *image = htmx_img_new_with_src(url, "");

		lattice_web_adopt(mark, image);
	}
	return mark;
}

/*
 * lattice_web_account_face:
 *
 * The Account tab's drawing: the account's picture over a figure, which
 * stays for an account without one.  It loads itself again on "me".
 */
HtmxSpan *
lattice_web_account_face(
	LatticeWebBackend *self
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	const gchar *mxc = account != NULL ? lattice_account_get_avatar_mxc(account) : NULL;
	HtmxSpan *face = lattice_web_span(mxc != NULL && *mxc != '\0' ? "tab-icon face" : "tab-icon", NULL);

	htmx_element_set_id(HTMX_ELEMENT(face), "tab-face");
	htmx_element_set_attribute(HTMX_ELEMENT(face), "hx-get", "/account/face");
	htmx_element_set_attribute(HTMX_ELEMENT(face), "hx-target", "this");
	htmx_element_set_attribute(HTMX_ELEMENT(face), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(face), "hx-swap", "outerHTML");
	if (mxc != NULL && *mxc != '\0')
	{
		g_autofree gchar *url = picture_url(mxc);

		lattice_web_adopt(face, htmx_img_new_with_src(url, ""));
	}
	else
		htmx_node_set_html_content(HTMX_NODE(face),
		                           "<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><circle cx=\"12\" cy=\"8\" r=\"4\"/>"
		                           "<path d=\"M4.5 20.5c.6-4 3.7-6 7.5-6s6.9 2 7.5 6\"/></svg>");
	return face;
}

/* ── the look ────────────────────────────────────────────────────────── */

/* A rounded rectangle in @theme's colour @name; a user's palette may lack
 * it.  Numbers only, so nothing of a theme file reaches the page. */
static void
swatch_rect(
	GString      *svg,
	LatticeTheme *theme,
	const gchar  *name,
	gint          x,
	gint          y,
	gint          w,
	gint          h,
	gint          r
){
	guint8 red;
	guint8 green;
	guint8 blue;

	if (lattice_theme_get_rgb(theme, name, &red, &green, &blue))
		g_string_append_printf(svg, "<rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"%d\" rx=\"%d\" "
		                       "fill=\"#%02x%02x%02x\"/>", x, y, w, h, r, red, green, blue);
}

/* @theme as a tiny conversation. */
static void
swatch_paint(
	GString      *svg,
	LatticeTheme *theme
){
	swatch_rect(svg, theme, "window_bg_color", 0, 0, 120, 76, 0);
	swatch_rect(svg, theme, "headerbar_bg_color", 0, 0, 120, 16, 0);
	swatch_rect(svg, theme, "accent_color", 8, 5, 34, 6, 3);
	swatch_rect(svg, theme, "lattice_bubble_other_bg", 8, 24, 60, 14, 7);
	swatch_rect(svg, theme, "lattice_dim_fg", 15, 29, 40, 4, 2);
	swatch_rect(svg, theme, "accent_bg_color", 52, 45, 60, 14, 7);
	swatch_rect(svg, theme, "accent_fg_color", 59, 50, 34, 4, 2);
	swatch_rect(svg, theme, "lattice_dim_fg", 8, 66, 70, 4, 2);
}

static gchar *
swatch(
	GListModel   *themes,
	LatticeTheme *theme
){
	GString *svg = g_string_new("<svg class=\"theme-swatch\" viewBox=\"0 0 120 76\" aria-hidden=\"true\">");

	if (lattice_theme_get_variant(theme) == LATTICE_THEME_VARIANT_SYSTEM)
	{
		/* follows the device: half light, half dark */
		static const gchar * const halves[] = { "light", "dark" };
		guint i;
		guint j;

		g_string_append(svg, "<defs><clipPath id=\"theme-half\"><path d=\"M120 0V76H0Z\"/></clipPath></defs>");
		for (i = 0; i < G_N_ELEMENTS(halves); i++)
			for (j = 0; j < g_list_model_get_n_items(themes); j++)
			{
				g_autoptr(LatticeTheme) half = g_list_model_get_item(themes, j);

				if (g_strcmp0(lattice_theme_get_nick(half), halves[i]) != 0)
					continue;
				g_string_append(svg, i == 1 ? "<g clip-path=\"url(#theme-half)\">" : "<g>");
				swatch_paint(svg, half);
				g_string_append(svg, "</g>");
			}
	}
	else
		swatch_paint(svg, theme);
	g_string_append(svg, "</svg>");
	return g_string_free(svg, FALSE);
}

static void
add_look(
	LatticeWebBackend *self,
	HtmxDiv           *part
){
	g_autoptr(GListModel) themes = lattice_app_list_themes(self->app);
	const gchar *now = lattice_theme_get_nick(lattice_app_get_theme(self->app));
	HtmxDiv *grid = htmx_div_new();
	guint i;

	lattice_web_dress(grid, "themes", NULL);
	for (i = 0; i < g_list_model_get_n_items(themes); i++)
	{
		g_autoptr(LatticeTheme) theme = g_list_model_get_item(themes, i);
		const gchar *nick = lattice_theme_get_nick(theme);
		gboolean chosen = g_strcmp0(nick, now) == 0;
		g_autofree gchar *vals = lattice_web_vals("theme", nick, NULL);
		g_autofree gchar *art = swatch(themes, theme);
		HtmxButton *pick = lattice_web_action_button("", chosen ? "theme chosen" : "theme", "/account/theme", vals,
		                                             PART, NULL);
		HtmxSpan *holder = lattice_web_span("theme-art", NULL);

		htmx_element_set_attribute(HTMX_ELEMENT(pick), "aria-pressed", chosen ? "true" : "false");
		/* our own markup: numbers only */
		htmx_node_set_html_content(HTMX_NODE(holder), art);
		lattice_web_adopt(pick, holder);
		lattice_web_adopt(pick, lattice_web_span("theme-name", lattice_theme_get_label(theme)));
		lattice_web_adopt(grid, pick);
	}
	lattice_web_adopt(part, grid);
}

/* ── the settings ────────────────────────────────────────────────────── */

static gboolean
switch_is_on(
	LatticeWebBackend *self,
	const Switch      *s
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autofree gchar *value = NULL;

	if (g_strcmp0(s->on, "true") == 0)
		return lattice_config_get_boolean(config, s->key);
	value = lattice_config_get_string(config, s->key);
	return g_strcmp0(value, s->on) == 0;
}

/* One switch; with @ask, the question of a change that loosens something. */
static HtmxForm *
switch_row(
	LatticeWebBackend *self,
	const Switch      *s,
	gboolean           ask
){
	HtmxForm *form = part_form("/account/set", "switch-row");
	HtmxLabel *label = htmx_label_new();
	HtmxSpan *words = lattice_web_span("switch-words", NULL);
	HtmxInput *box = htmx_input_new(HTMX_INPUT_CHECKBOX);

	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-trigger", "change");
	lattice_web_adopt(form, htmx_input_new_hidden("key", s->key));
	lattice_web_adopt(words, lattice_web_span("switch-title", s->title));
	if (s->text != NULL)
		lattice_web_adopt(words, lattice_web_span("switch-text", s->text));
	lattice_web_adopt(label, words);
	htmx_input_set_name(box, "on");
	htmx_input_set_value(box, "1");
	htmx_element_set_attribute(HTMX_ELEMENT(box), "role", "switch");
	lattice_web_dress(box, "switch", NULL);
	if (switch_is_on(self, s))
		htmx_element_set_attribute(HTMX_ELEMENT(box), "checked", "checked");
	lattice_web_adopt(label, box);
	lattice_web_adopt(form, label);
	if (ask)
	{
		g_autofree gchar *yes = lattice_web_vals("key", s->key, "on", switch_is_on(self, s) ? "0" : "1",
		                                         "sure", "1", NULL);
		HtmxDiv *question = htmx_div_new();
		HtmxDiv *answers = htmx_div_new();

		lattice_web_dress(question, "switch-ask", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(question), "role", "alert");
		lattice_web_adopt(question, lattice_web_dress(htmx_p_new(), "switch-title", "Give up this protection?"));
		lattice_web_adopt(question, lattice_web_dress(htmx_p_new(), "switch-text",
		                                              s->ask != NULL ? s->ask
		                                              : lattice_config_schema_lookup(s->key)->doc));
		lattice_web_dress(answers, "verify-actions", NULL);
		lattice_web_adopt(answers, lattice_web_action_button("Change it", "act", "/account/set", yes, PART, NULL));
		lattice_web_adopt(answers, lattice_web_action_button("Leave it", "act quiet", "/account/set", "{}", PART,
		                                                     NULL));
		lattice_web_adopt(question, answers);
		lattice_web_adopt(form, question);
	}
	return form;
}

static void
add_settings(
	LatticeWebBackend *self,
	HtmxDiv           *part,
	const gchar       *ask
){
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(groups); i++)
	{
		HtmxSection *section = card(groups[i].title);

		for (j = 0; j < G_N_ELEMENTS(groups[i].switches) && groups[i].switches[j].key != NULL; j++)
		{
			const Switch *s = &groups[i].switches[j];

			lattice_web_adopt(section, switch_row(self, s, g_strcmp0(ask, s->key) == 0));
		}
		lattice_web_adopt(part, section);
	}
}

/* ── the profile, and signing out ────────────────────────────────────── */

static void
add_profile(
	LatticeAccount *account,
	HtmxDiv        *part
){
	const gchar *id = lattice_account_get_user_id(account);
	const gchar *name = lattice_account_get_display_name(account);
	const gchar *mxc = lattice_account_get_avatar_mxc(account);
	HtmxSection *section = card("Picture");
	HtmxForm *form = part_form("/account/avatar", "photo-form");
	HtmxInput *input = htmx_input_new(HTMX_INPUT_FILE);
	HtmxLabel *label;

	lattice_web_adopt(section, picture(account, id, name != NULL ? name : id));
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-encoding", "multipart/form-data");
	htmx_input_set_name(input, "file");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "accept", "image/png,image/jpeg,image/gif,image/webp");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "aria-label", "A new picture");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "required", "required");
	lattice_web_adopt(form, input);
	lattice_web_adopt(form, submit("Use this picture", "act"));
	lattice_web_adopt(section, form);
	if (mxc != NULL && *mxc != '\0')
		lattice_web_adopt(section, lattice_web_action_button("Remove picture", "act quiet", "/account/avatar/remove",
		                                                     "{}", PART, NULL));
	lattice_web_adopt(part, section);

	section = card("Name");
	form = part_form("/account/name", "name-form");
	label = htmx_label_new();
	lattice_web_adopt(label, lattice_web_span("sr-only", "Name"));
	input = htmx_input_new(HTMX_INPUT_TEXT);
	htmx_input_set_name(input, "name");
	htmx_input_set_value(input, name != NULL ? name : "");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "maxlength", "256");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "autocomplete", "off");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "required", "required");
	lattice_web_adopt(label, input);
	lattice_web_adopt(form, label);
	lattice_web_adopt(form, submit("Save", "act"));
	lattice_web_adopt(section, form);
	lattice_web_adopt(section, lattice_web_dress(htmx_p_new(), "dim",
	                                             "People in your rooms see your picture and your name."));
	lattice_web_adopt(part, section);
}

static void
add_signout(
	LatticeAccount *account,
	HtmxDiv        *part
){
	const gchar *id = lattice_account_get_user_id(account);
	g_autofree gchar *title = g_strdup_printf("Sign out of %s?", id);
	HtmxSection *section = card(title);
	HtmxForm *form = part_form("/account/signout", "signout-form");
	HtmxLabel *label = htmx_label_new();
	HtmxInput *box = htmx_input_new(HTMX_INPUT_CHECKBOX);

	lattice_web_adopt(section, lattice_web_dress(htmx_p_new(), NULL,
	                                             "To read your encrypted messages after you sign in again, you need "
	                                             "your recovery key or another device that is signed in. Without "
	                                             "either, they are lost."));
	lattice_web_adopt(form, htmx_input_new_hidden("user", id));
	htmx_input_set_name(box, "delete");
	htmx_input_set_value(box, "1");
	lattice_web_adopt(label, box);
	lattice_web_adopt(label, lattice_web_span(NULL, "Also delete this account's messages and keys stored here"));
	lattice_web_adopt(form, label);
	lattice_web_adopt(form, submit("Sign out", "act destructive"));
	lattice_web_adopt(section, form);
	lattice_web_adopt(part, section);
}

/* ── the first page ──────────────────────────────────────────────────── */

static void
add_account(
	LatticeWebBackend *self,
	LatticeAccount    *account,
	HtmxDiv           *part
){
	g_autofree gchar *label = lattice_app_get_account_label(self->app);
	const gchar *id = account != NULL ? lattice_account_get_user_id(account) : NULL;
	const gchar *name = account != NULL ? lattice_account_get_display_name(account) : NULL;
	const gchar *state = lattice_app_get_sync_status(self->app);
	const gchar *error = account != NULL ? lattice_account_get_error(account) : NULL;
	HtmxDiv *me = htmx_div_new();
	HtmxSection *section;

	if (id == NULL)
		id = label != NULL ? label : "lattice";
	if (name == NULL || *name == '\0')
		name = id;
	lattice_web_dress(me, "me", NULL);
	lattice_web_adopt(me, picture(account, id, name));
	lattice_web_adopt(me, lattice_web_dress(htmx_h3_new(), "me-name", name));
	if (g_strcmp0(id, name) != 0)
		lattice_web_adopt(me, lattice_web_dress(htmx_p_new(), "me-id", id));
	lattice_web_adopt(me, lattice_web_dress(htmx_p_new(), error != NULL ? "error" : "dim",
	                                        error != NULL ? error : state != NULL ? state
	                                        : lattice_sync_state_get_label(lattice_app_get_sync_state(self->app))));
	lattice_web_adopt(part, me);

	section = card(NULL);
	if (account != NULL)
		lattice_web_adopt(section, nav_row("Profile", NULL, "/account?page=profile"));
	lattice_web_adopt(section, nav_row("Appearance", lattice_theme_get_label(lattice_app_get_theme(self->app)),
	                                   "/account?page=look"));
	lattice_web_adopt(section, nav_row("Settings", NULL, "/account?page=settings"));
	if (lattice_app_get_security(self->app) != NULL)
		lattice_web_adopt(section, nav_row("Security & Privacy", NULL, "/security"));
	lattice_web_adopt(part, section);

	if (account != NULL)
	{
		GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
		guint n = g_list_model_get_n_items(accounts);
		guint i;

		if (n > 1)
		{
			section = card("Other accounts");
			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeAccount) other = g_list_model_get_item(accounts, i);
				g_autofree gchar *who = lattice_account_get_label(other);
				g_autofree gchar *vals = lattice_web_vals("user", lattice_account_get_user_id(other), NULL);

				if (other == account || lattice_account_get_user_id(other) == NULL)
					continue;
				lattice_web_adopt(section, lattice_web_action_button(who, "nav-row", "/account/switch", vals, PART,
				                                                     "Switch to this account"));
			}
			lattice_web_adopt(part, section);
		}
		section = card(NULL);
		{
			HtmxA *out = nav_row("Sign out", NULL, "/account?page=signout");

			htmx_element_add_class(HTMX_ELEMENT(out), "destructive");
			lattice_web_adopt(section, out);
		}
		lattice_web_adopt(part, section);
	}
	{
		g_autofree gchar *version = g_strdup_printf("lattice %s", lattice_get_version());

		lattice_web_adopt(part, lattice_web_dress(htmx_p_new(), "dim version", version));
	}
}

/* The part of @page, with @notice (what happened) over it. */
static gchar *
render_part(
	LatticeWebBackend *self,
	Page               page,
	const gchar       *notice,
	const gchar       *ask
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	HtmxDiv *part = htmx_div_new();

	htmx_element_set_id(HTMX_ELEMENT(part), "account-part");
	lattice_web_dress(part, "account-part", NULL);
	if (notice != NULL)
	{
		HtmxNode *line = lattice_web_dress(htmx_p_new(), "said", notice);

		htmx_element_set_attribute(HTMX_ELEMENT(line), "role", "status");
		lattice_web_adopt(part, line);
	}
	/* the demo has no account to change */
	if (account == NULL && (page == PAGE_PROFILE || page == PAGE_SIGNOUT))
		page = PAGE_ACCOUNT;
	switch (page)
	{
	case PAGE_PROFILE: add_profile(account, part); break;
	case PAGE_LOOK: add_look(self, part); break;
	case PAGE_SETTINGS: add_settings(self, part, ask); break;
	case PAGE_SIGNOUT: add_signout(account, part); break;
	case PAGE_ACCOUNT:
	default: add_account(self, account, part); break;
	}
	return lattice_web_finish(part);
}

/* lattice_web_account_back: the way from a page of the account to the first. */
HtmxA *
lattice_web_account_back(void)
{
	return lattice_web_pane_link("/?pane=account", "/account", "header-link pane-back", "\xe2\x80\xb9 Account");
}

/*
 * lattice_web_render_account:
 *
 * The account pane at @name (NULL: its first page).
 */
gchar *
lattice_web_render_account(
	LatticeWebBackend *self,
	const gchar       *name
){
	HtmxMain *chat = htmx_main_new();
	HtmxHeader *header = htmx_header_new();
	HtmxDiv *body = htmx_div_new();
	g_autofree gchar *part = NULL;
	Page page = PAGE_ACCOUNT;
	guint i;

	for (i = 1; i < G_N_ELEMENTS(pages); i++)
		if (g_strcmp0(pages[i].name, name) == 0)
			page = (Page)i;
	htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
	lattice_web_dress(chat, page == PAGE_ACCOUNT ? "chat account-page tab-page" : "chat account-page", NULL);
	lattice_web_dress(header, "chat-header", NULL);
	if (page != PAGE_ACCOUNT)
		lattice_web_adopt(header, lattice_web_account_back());
	lattice_web_adopt(header, lattice_web_dress(htmx_h2_new(), NULL, pages[page].title));
	lattice_web_adopt(chat, header);
	lattice_web_dress(body, "chat-body", NULL);
	part = render_part(self, page, NULL, NULL);
	htmx_node_set_html_content(HTMX_NODE(body), part);
	lattice_web_adopt(chat, body);
	return lattice_web_finish(chat);
}

/* ── the routes ──────────────────────────────────────────────────────── */

/* GET /account[?page=NAME] */
static HtmxResponse *
handle_account(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	lattice_web_widgets_hide(self);
	return lattice_web_html(lattice_web_render_account(self, htmx_request_get_query_param(request, "page")));
}

/* GET /account/face: the Account tab's drawing. */
static HtmxResponse *
handle_face(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)request;
	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	return lattice_web_html(lattice_web_finish(lattice_web_account_face(self)));
}

/* GET /account/avatar: the active account's own picture, no other one. */
static HtmxResponse *
handle_avatar(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeAccount *account;
	HtmxResponse *gate;
	const gchar *mxc;

	(void)request;
	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	account = lattice_app_get_active_account(self->app);
	mxc = account != NULL ? lattice_account_get_avatar_mxc(account) : NULL;
	if (mxc == NULL || *mxc == '\0')
		return lattice_web_not_found();
	return lattice_web_picture(self, mxc, LATTICE_WEB_AVATAR_SIZE);
}

/* POST /account/theme (theme=NICK): one of the listed ones. */
static HtmxResponse *
handle_theme(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(GError) error = NULL;
	const gchar *nick = lattice_web_param(request, "theme");
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (nick == NULL || strlen(nick) > LATTICE_WEB_MAX_ID)
		return lattice_web_not_found();
	(void)lattice_app_set_theme(self->app, nick, &error);
	return lattice_web_html(render_part(self, PAGE_LOOK, error != NULL ? error->message : NULL, NULL));
}

/* POST /account/set (key, on, sure): one switch of the table, on with on=1
 * only (a cleared checkbox sends no "on", the button that confirms on=0);
 * without a key nothing changes ("Leave it"). */
static HtmxResponse *
handle_set(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeConfig *config = lattice_app_get_config(self->app);
	const gchar *key = lattice_web_param(request, "key");
	const Switch *s = find_switch(key);
	g_autoptr(GError) error = NULL;
	const gchar *value;
	HtmxResponse *gate;
	gboolean set;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (key == NULL)
		return lattice_web_html(render_part(self, PAGE_SETTINGS, NULL, NULL));
	if (s == NULL)
		return lattice_web_not_found();
	value = g_strcmp0(lattice_web_param(request, "on"), "1") == 0 ? s->on : s->off;
	if (lattice_web_param(request, "sure") == NULL && lattice_config_needs_confirmation(config, s->key, value))
		return lattice_web_html(render_part(self, PAGE_SETTINGS, NULL, s->key));
	set = g_strcmp0(s->on, "true") == 0
	      ? lattice_config_set_boolean(config, s->key, g_strcmp0(value, "true") == 0, &error)
	      : lattice_config_set_string(config, s->key, value, &error);
	if (set)
		lattice_config_save_in_background(config);
	return lattice_web_html(render_part(self, PAGE_SETTINGS, set ? NULL : error->message, NULL));
}

/* A change the server is asked for; the answer waits for it. */
typedef struct
{
	LatticeWebBackend *self;       /* ref */
	HtmxResponse      *deferred;   /* owned */
	LatticeAccount    *account;    /* ref */
	const gchar       *done;
	GBytes            *bytes;      /* a picture, until it is a file */
	gchar             *dir;        /* its private directory, wiped at the end */
	gchar             *path;
} Job;

static Job *
job_new(
	LatticeWebBackend *self,
	LatticeAccount    *account,
	const gchar       *done
){
	Job *job = g_new0(Job, 1);

	job->self = g_object_ref(self);
	job->deferred = htmx_response_new_deferred();
	job->account = g_object_ref(account);
	job->done = done;
	return job;
}

/* Answers with @page, and @error or what was done; drops @job. */
static void
job_end(
	Job          *job,
	Page          page,
	const GError *error
){
	g_autoptr(HtmxResponse) response = NULL;

	if (job->self->app != NULL && !lattice_web_needs_gate(job->self))
		response = lattice_web_html(render_part(job->self, page, error != NULL ? error->message : job->done, NULL));
	else
		response = lattice_web_html(g_strdup(""));
	lattice_web_complete(job->self, job->deferred, response);
	if (job->dir != NULL)
		lattice_file_wipe_dir_async(job->dir, NULL, NULL, NULL);
	g_clear_pointer(&job->bytes, g_bytes_unref);
	g_free(job->dir);
	g_free(job->path);
	g_object_unref(job->account);
	g_object_unref(job->deferred);
	g_object_unref(job->self);
	g_free(job);
}

static void
on_profile_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)lattice_account_profile_finish(LATTICE_ACCOUNT(source), result, &error);
	job_end(user_data, PAGE_PROFILE, error);
}

/* POST /account/name (name) */
static HtmxResponse *
handle_name(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	const gchar *text = lattice_web_param(request, "name");
	g_autofree gchar *name = NULL;
	g_autoptr(HtmxResponse) deferred = NULL;
	LatticeAccount *account;
	HtmxResponse *gate;
	Job *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	account = lattice_app_get_active_account(self->app);
	if (account == NULL || text == NULL || strlen(text) > 256 || !g_utf8_validate(text, -1, NULL))
		return lattice_web_not_found();
	name = g_strstrip(g_strdup(text));
	if (*name == '\0')
		return lattice_web_html(render_part(self, PAGE_PROFILE, "Type a name first.", NULL));
	job = job_new(self, account, "Name saved.");
	deferred = g_object_ref(job->deferred);
	lattice_account_set_display_name_async(account, name, NULL, on_profile_done, job);
	return g_steal_pointer(&deferred);
}

/* POST /account/avatar/remove */
static HtmxResponse *
handle_avatar_remove(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(HtmxResponse) deferred = NULL;
	LatticeAccount *account;
	HtmxResponse *gate;
	Job *job;

	(void)request;
	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
		return lattice_web_not_found();
	job = job_new(self, account, "Picture removed.");
	deferred = g_object_ref(job->deferred);
	lattice_account_set_avatar_async(account, NULL, NULL, on_profile_done, job);
	return g_steal_pointer(&deferred);
}

/* worker thread: the picture into a 0600 file of a fresh 0700 directory */
static void
write_picture(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Job *job = data;
	GError *error = NULL;
	gsize size;
	gconstpointer bytes = g_bytes_get_data(job->bytes, &size);

	(void)source;
	(void)cancellable;
	job->dir = lattice_file_make_private_dir("lattice-avatar", &error);
	if (job->dir != NULL)
		job->path = g_build_filename(job->dir, "picture", NULL);
	if (job->dir == NULL ||
	    !g_file_set_contents_full(job->path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

static void
on_picture_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Job *job = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
		job_end(job, PAGE_PROFILE, error);
	else
		lattice_account_set_avatar_async(job->account, job->path, NULL, on_profile_done, job);
}

/* POST /account/avatar (multipart: file): a picture by its first bytes,
 * whatever its name says; the library takes its metadata out. */
static HtmxResponse *
handle_avatar_set(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	const gchar *type = htmx_request_get_content_type(request);
	GBytes *body = htmx_request_get_body_bytes(request);
	g_autoptr(GHashTable) fields = NULL;
	g_autoptr(GPtrArray) files = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) deferred = NULL;
	g_autofree gchar *mime = NULL;
	const HtmxUploadedFile *file = NULL;
	LatticeAccount *account;
	HtmxResponse *gate;
	Job *job;
	guint i;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	account = lattice_app_get_active_account(self->app);
	if (account == NULL || type == NULL || !g_str_has_prefix(type, "multipart/form-data") || body == NULL)
		return lattice_web_not_found();
	files = htmx_uploaded_file_parse_multipart(type, body, &fields, NULL);
	for (i = 0; files != NULL && i < files->len && file == NULL; i++)
		if (g_strcmp0(htmx_uploaded_file_get_field_name(g_ptr_array_index(files, i)), "file") == 0)
			file = g_ptr_array_index(files, i);
	if (file == NULL || htmx_uploaded_file_get_size(file) == 0)
		return lattice_web_html(render_part(self, PAGE_PROFILE, "Choose a picture first.", NULL));
	if (!lattice_media_check_upload_size(htmx_uploaded_file_get_size(file), lattice_app_get_upload_limit(self->app),
	                                     &error) ||
	    !lattice_media_check_upload_size(htmx_uploaded_file_get_size(file), self->max_upload, &error))
		return lattice_web_html(render_part(self, PAGE_PROFILE, error->message, NULL));
	mime = lattice_media_sniff_mimetype(htmx_uploaded_file_get_data(file), NULL);
	if (mime == NULL || !g_str_has_prefix(mime, "image/"))
		return lattice_web_html(render_part(self, PAGE_PROFILE, "That file is no picture lattice can use: choose a "
		                                    "PNG, JPEG, GIF or WebP.", NULL));
	job = job_new(self, account, "Picture saved.");
	job->bytes = g_bytes_ref(htmx_uploaded_file_get_data(file));
	deferred = g_object_ref(job->deferred);
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_picture_written, job);

		g_task_set_task_data(task, job, NULL);
		g_task_run_in_thread(task, write_picture);
	}
	return g_steal_pointer(&deferred);
}

/* POST /account/switch (user): another one that is signed in here. */
static HtmxResponse *
handle_switch(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeAccountManager *manager = lattice_app_get_accounts(self->app);
	const gchar *user = lattice_web_valid_id(lattice_web_param(request, "user"));
	g_autoptr(GError) error = NULL;
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (user == NULL || lattice_account_manager_lookup(manager, user) == NULL)
		return lattice_web_not_found();
	(void)lattice_account_manager_set_active(manager, user, &error);
	/* the other account may have to sign in again */
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	return lattice_web_html(render_part(self, PAGE_ACCOUNT, error != NULL ? error->message : NULL, NULL));
}

static void
on_signed_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, &error);
	job_end(user_data, PAGE_ACCOUNT, error);
}

/* POST /account/signout (user, delete): the account the page named, also
 * when another one is in front by now. */
static HtmxResponse *
handle_signout(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	const gchar *user = lattice_web_valid_id(lattice_web_param(request, "user"));
	g_autoptr(HtmxResponse) deferred = NULL;
	LatticeAccount *account;
	HtmxResponse *gate;
	Job *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	account = user != NULL ? lattice_account_manager_lookup(lattice_app_get_accounts(self->app), user) : NULL;
	if (account == NULL)
		return lattice_web_not_found();
	job = job_new(self, account, "Signed out.");
	deferred = g_object_ref(job->deferred);
	lattice_account_logout_async(account, lattice_web_param(request, "delete") != NULL, NULL, on_signed_out, job);
	return g_steal_pointer(&deferred);
}

void
lattice_web_account_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/account", handle_account, self);
	htmx_router_get(router, "/account/face", handle_face, self);
	htmx_router_get(router, "/account/avatar", handle_avatar, self);
	htmx_router_post(router, "/account/avatar", handle_avatar_set, self);
	htmx_router_post(router, "/account/avatar/remove", handle_avatar_remove, self);
	htmx_router_post(router, "/account/name", handle_name, self);
	htmx_router_post(router, "/account/theme", handle_theme, self);
	htmx_router_post(router, "/account/set", handle_set, self);
	htmx_router_post(router, "/account/switch", handle_switch, self);
	htmx_router_post(router, "/account/signout", handle_signout, self);
}
