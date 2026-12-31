/* lattice-web-render.c - the web frontend's HTML
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every piece of HTML the browser sees, built with htmx-glib's typed
 * elements (the HtmxBuilder only for the document shell).  Untrusted
 * text (names, topics, bodies, previews, reaction keys) goes in as text
 * content or attribute values, which htmx-glib escapes; message bodies
 * go in as lattice_rich_text_get_html(), the output of the library's
 * allowlist sanitizer, and nothing else is ever inserted raw.
 *
 * The page never holds the access token or anything secret: the one
 * per-session value is the CSRF token, in the body's hx-headers and in
 * the _csrf fields of plain forms.
 */

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include "lattice-web-private.h"

#include <json-glib/json-glib.h>
#include <stdarg.h>
#include <string.h>

/* htmx settings from the page itself: no eval, no inline styles, no
 * history snapshots in localStorage (they would hold decrypted text). */
static const gchar htmx_config[] =
	"{\"includeIndicatorStyles\":false,\"allowEval\":false,\"allowScriptTags\":false,"
	"\"selfRequestsOnly\":true,\"historyCacheSize\":0,\"refreshOnHistoryMiss\":true}";

/* ── small builders ──────────────────────────────────────────────────── */

/* Sets @cls (if any) and escaped @text (if any) on @node; returns it. */
static HtmxNode *
dress(
	gpointer     element,
	const gchar *cls,
	const gchar *text
){
	if (cls != NULL)
		htmx_element_add_class(HTMX_ELEMENT(element), cls);
	if (text != NULL)
		htmx_node_set_text_content(HTMX_NODE(element), text);
	return HTMX_NODE(element);
}

/* Adds @child to @parent and drops the caller's reference. */
static void
adopt(
	gpointer parent,
	gpointer child
){
	htmx_node_add_child(HTMX_NODE(parent), HTMX_NODE(child));
	g_object_unref(child);
}

/* A <span class=@cls>@text</span>. */
static HtmxSpan *
span(
	const gchar *cls,
	const gchar *text
){
	HtmxSpan *s;

	s = htmx_span_new();
	dress(s, cls, text);
	return s;
}

/* A URL with one escaped query parameter, "/chat?room=%21abc%3Aexample". */
static gchar *
url_with(
	const gchar *path,
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *escaped = g_uri_escape_string(value != NULL ? value : "", NULL, FALSE);

	return g_strdup_printf("%s?%s=%s", path, key, escaped);
}

/*
 * media_url:
 *
 * "/media?room=...&event=...", with "&thumb=1" for the inline preview.
 * The route resolves the media from the event, never from a URL the
 * browser could choose.
 */
static gchar *
media_url(
	const gchar *room_id,
	const gchar *event_id,
	gboolean     thumb
){
	g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);
	g_autofree gchar *event = g_uri_escape_string(event_id, NULL, FALSE);

	return g_strdup_printf("/media?room=%s&event=%s%s", room, event, thumb ? "&thumb=1" : "");
}

/**
 * lattice_web_animate_max:
 * @config: the configuration
 *
 * The largest animated image (GIF, WebP, APNG) the page shows as its
 * original, which the browser plays: `media.auto_download_max_mb` when
 * the effective ui.gif_autoplay is `always`, else 0 (every image is a
 * still thumbnail; the link still opens the original).  A browser has no
 * hover or click mode of ours, so those keep it still.
 *
 * Returns: a size in bytes, or 0
 */
guint64
lattice_web_animate_max(
	LatticeConfig *config
){
	gint64 mb;

	if (lattice_media_gif_autoplay_effective(config, TRUE) != LATTICE_GIF_AUTOPLAY_ALWAYS)
		return 0;
	mb = lattice_config_get_int(config, "media.auto_download_max_mb");
	return mb > 0 ? (guint64)mb * 1024 * 1024 : 0;
}

/* "/thread?room=...&root=...": a thread in the chat pane. */
static gchar *
thread_url(
	const gchar *room_id,
	const gchar *root_id
){
	g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);
	g_autofree gchar *root = g_uri_escape_string(root_id, NULL, FALSE);

	return g_strdup_printf("/thread?room=%s&root=%s", room, root);
}

/* A link that swaps the chat pane for @url (a real link to @href without script). */
static HtmxA *
pane_link(
	const gchar *href,
	const gchar *url,
	const gchar *cls,
	const gchar *text
){
	HtmxA *link = htmx_a_new_with_href(href);

	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-get", url);
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-target", "#chat");
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-swap", "outerHTML");
	dress(link, cls, text);
	return link;
}

/* hx-vals as JSON, built by json-glib so every value is escaped. */
static gchar *
vals_json(
	const gchar *room_id,
	const gchar *event_id,
	const gchar *key
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "room");
	json_builder_add_string_value(builder, room_id);
	if (event_id != NULL)
	{
		json_builder_set_member_name(builder, "event");
		json_builder_add_string_value(builder, event_id);
	}
	if (key != NULL)
	{
		json_builder_set_member_name(builder, "key");
		json_builder_add_string_value(builder, key);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

/* A button that POSTs @vals to @action and swaps @target. */
static HtmxButton *
action_button(
	const gchar *label,
	const gchar *cls,
	const gchar *action,
	const gchar *vals,
	const gchar *target,
	const gchar *title
){
	HtmxButton *button;

	button = htmx_button_new_with_label(label);
	htmx_button_set_button_type(button, HTMX_BUTTON_BUTTON);
	if (cls != NULL)
		htmx_element_add_class(HTMX_ELEMENT(button), cls);
	htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-vals", vals);
	htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-target", target);
	htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-swap", "outerHTML");
	/* the composer's text rides along, so a reply or cancel keeps the
	 * draft; in a thread pane its root rides along too (#thread-id) */
	htmx_element_set_attribute(HTMX_ELEMENT(button), "hx-include", "#composer-text, #thread-id");
	if (title != NULL)
		htmx_element_set_attribute(HTMX_ELEMENT(button), "title", title);
	return button;
}

/*
 * group_headings:
 *
 * The room list's group headings between the shown group @after (NULL:
 * from the start) and @upto (the next shown group, last; NULL: to the
 * end): every collapsed group with rooms in between ("▸ People · 2"),
 * then @upto's own ("▾ Work").  Each is a button that collapses or
 * expands its group (POST /groups/toggle) and redraws the list.
 */
static void
group_headings(
	LatticeWebBackend *self,
	HtmxUl            *list,
	const gchar       *after,
	const gchar       *upto,
	const gchar       *room_id
){
	g_autoptr(GListModel) present = NULL;
	gboolean on = (after == NULL);
	guint i;

	if (self->rooms == NULL)
		return;
	present = lattice_room_list_model_list_present_groups(self->rooms);
	for (i = 0; i < g_list_model_get_n_items(present); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(present, i);
		const gchar *id = lattice_room_group_get_id(group);
		gboolean folded;
		g_autofree gchar *label = NULL;
		g_autofree gchar *vals = NULL;
		HtmxLi *heading;
		guint rooms_n = 0;
		guint unread = 0;

		if (!on)
		{
			on = g_strcmp0(id, after) == 0;
			continue;
		}
		folded = lattice_room_list_model_get_group_folded(self->rooms, id);
		if (g_strcmp0(id, upto) != 0 && !folded)
			continue;
		if (folded)
		{
			lattice_room_list_model_get_group_summary(self->rooms, id, &rooms_n, &unread, NULL);
			label = unread > 0
			        ? g_strdup_printf("\xe2\x96\xb8 %s \xc2\xb7 %u \xc2\xb7 %u unread", lattice_room_group_get_name(group),
			                          rooms_n, unread)
			        : g_strdup_printf("\xe2\x96\xb8 %s \xc2\xb7 %u", lattice_room_group_get_name(group), rooms_n);
		}
		else
			label = g_strdup_printf("\xe2\x96\xbe %s", lattice_room_group_get_name(group));
		vals = vals_json(room_id != NULL ? room_id : "", NULL, id);
		heading = htmx_li_new();
		dress(heading, folded ? "room-group folded" : "room-group", NULL);
		adopt(heading, action_button(label, "group-toggle", "/groups/toggle", vals, "#rooms",
		                             folded ? "Expand this group" : "Collapse this group"));
		adopt(list, heading);
		if (g_strcmp0(id, upto) == 0)
			break;
	}
}

/* A hidden _csrf field for a plain (non-htmx) form. */
static HtmxInput *
csrf_field(
	const gchar *csrf
){
	return htmx_input_new_hidden("_csrf", csrf != NULL ? csrf : "");
}

/* Renders @element and drops it. */
static gchar *
finish(
	gpointer element
){
	gchar *html;

	html = htmx_element_render(HTMX_ELEMENT(element));
	g_object_unref(element);
	return html;
}

/* ── the builders, for the other files ───────────────────────────────── */

/* lattice_web_dress: dress() for lattice-web-*.c; see there. */
HtmxNode *
lattice_web_dress(
	gpointer     element,
	const gchar *cls,
	const gchar *text
){
	return dress(element, cls, text);
}

/* lattice_web_adopt: adopt() for lattice-web-*.c. */
void
lattice_web_adopt(
	gpointer parent,
	gpointer child
){
	adopt(parent, child);
}

/* lattice_web_span: a <span class=@cls>@text</span> (escaped). */
HtmxSpan *
lattice_web_span(
	const gchar *cls,
	const gchar *text
){
	return span(cls, text);
}

/* lattice_web_url_with: "@path?@key=<escaped @value>". */
gchar *
lattice_web_url_with(
	const gchar *path,
	const gchar *key,
	const gchar *value
){
	return url_with(path, key, value);
}

/* lattice_web_pane_link: a link that swaps the chat pane for @url. */
HtmxA *
lattice_web_pane_link(
	const gchar *href,
	const gchar *url,
	const gchar *cls,
	const gchar *text
){
	return pane_link(href, url, cls, text);
}

/* lattice_web_action_button: a button that POSTs @vals to @action. */
HtmxButton *
lattice_web_action_button(
	const gchar *label,
	const gchar *cls,
	const gchar *action,
	const gchar *vals,
	const gchar *target,
	const gchar *title
){
	return action_button(label, cls, action, vals, target, title);
}

/* lattice_web_csrf_field: the hidden _csrf field of a plain form. */
HtmxInput *
lattice_web_csrf_field(
	const gchar *csrf
){
	return csrf_field(csrf);
}

/* lattice_web_finish: renders @element and drops it. */
gchar *
lattice_web_finish(
	gpointer element
){
	return finish(element);
}

/*
 * lattice_web_vals:
 *
 * hx-vals JSON from NULL-terminated key, value pairs (a NULL value
 * leaves its key out), built by json-glib so every value is escaped.
 */
gchar *
lattice_web_vals(
	const gchar *first_key,
	...
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	const gchar *key;
	va_list args;

	json_builder_begin_object(builder);
	va_start(args, first_key);
	for (key = first_key; key != NULL; key = va_arg(args, const gchar *))
	{
		const gchar *value = va_arg(args, const gchar *);

		if (value == NULL)
			continue;
		json_builder_set_member_name(builder, key);
		json_builder_add_string_value(builder, value);
	}
	va_end(args);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

/*
 * lattice_web_render_pane:
 *
 * A page in the chat pane's place: <main id="chat" class="chat @cls">
 * with a header (@title, and "Back to the room" when @room_id is set)
 * and @part (our own rendered markup, taken) as its body.
 */
gchar *
lattice_web_render_pane(
	LatticeWebBackend *self,
	const gchar       *cls,
	const gchar       *title,
	const gchar       *room_id,
	gchar             *part
){
	HtmxMain *chat = htmx_main_new();
	HtmxHeader *header = htmx_header_new();
	HtmxDiv *body = htmx_div_new();
	g_autofree gchar *classes = g_strdup_printf("chat %s", cls);
	g_autofree gchar *owned = part;

	(void)self;
	htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
	dress(chat, classes, NULL);
	if (room_id != NULL)
		htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-room", room_id);
	dress(header, "chat-header", NULL);
	adopt(header, dress(htmx_h2_new(), NULL, title));
	if (room_id != NULL)
	{
		g_autofree gchar *href = url_with("/", "room", room_id);
		g_autofree gchar *back = url_with("/chat", "room", room_id);

		adopt(header, pane_link(href, back, "header-link", "\xe2\x86\x90 Back to the room"));
	}
	adopt(chat, header);
	dress(body, "chat-body", NULL);
	htmx_node_set_html_content(HTMX_NODE(body), owned != NULL ? owned : "");
	adopt(chat, body);
	return finish(chat);
}

/* ── the room list ───────────────────────────────────────────────────── */

/* A round initial for @name in @id's sender colour; lattice.css shows it on
 * a narrow page.  Decoration: the name is always beside it. */
static HtmxSpan *
initial(
	const gchar *id,
	const gchar *name
){
	g_autofree gchar *cls = g_strdup_printf("avatar hue-%u", lattice_text_sender_hue(id));
	const gchar *at = name != NULL ? name : "";
	gchar letter[8] = "#";
	HtmxSpan *mark;

	/* the first letter or digit: names start with #, @ or an emoji too */
	for (; *at != '\0'; at = g_utf8_next_char(at))
	{
		gunichar c = g_utf8_get_char(at);

		if (g_unichar_isalnum(c))
		{
			letter[g_unichar_to_utf8(g_unichar_toupper(c), letter)] = '\0';
			break;
		}
	}
	mark = span(cls, letter);
	htmx_element_set_attribute(HTMX_ELEMENT(mark), "aria-hidden", "true");
	return mark;
}

/*
 * show_picture:
 *
 * Puts a room's picture (or, with @event_id, that message's sender's) over
 * its initial, which stays when there is none or it cannot be loaded.  The
 * browser gets no mxc address: GET /avatar looks it up again.  The id
 * names the place and the picture, so htmx keeps the loaded image when the
 * list or the timeline is drawn anew, and takes another one for a change.
 */
static void
show_picture(
	LatticeWebBackend *self,
	HtmxSpan          *mark,
	const gchar       *room_id,
	const gchar       *event_id,
	const gchar       *mxc
){
	g_autofree gchar *key = NULL;
	g_autofree gchar *sum = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *room = NULL;
	g_autofree gchar *url = NULL;
	HtmxImg *image;

	if (mxc == NULL || *mxc == '\0' || room_id == NULL ||
	    !lattice_config_get_boolean(lattice_app_get_config(self->app), "ui.show_avatars"))
		return;
	key = g_strjoin("\n", room_id, event_id != NULL ? event_id : "", mxc, NULL);
	sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
	id = g_strconcat("pic-", sum, NULL);
	room = g_uri_escape_string(room_id, NULL, FALSE);
	if (event_id != NULL)
	{
		g_autofree gchar *event = g_uri_escape_string(event_id, NULL, FALSE);

		url = g_strdup_printf("/avatar?room=%s&event=%s&v=%s", room, event, sum);
	}
	else
		url = g_strdup_printf("/avatar?room=%s&v=%s", room, sum);
	image = htmx_img_new_with_src(url, "");
	htmx_element_set_id(HTMX_ELEMENT(image), id);
	htmx_element_set_attribute(HTMX_ELEMENT(image), "loading", "lazy");
	htmx_element_set_attribute(HTMX_ELEMENT(image), "hx-preserve", "true");
	adopt(mark, image);
}

/* lattice_web_initial: initial() for lattice-web-*.c. */
HtmxSpan *
lattice_web_initial(
	const gchar *id,
	const gchar *name
){
	return initial(id, name);
}

/* One room row: name, last message, the unread badge. */
static HtmxLi *
room_row(
	LatticeWebBackend   *self,
	LatticeRoomListItem *room,
	const gchar         *selected
){
	HtmxLi *li;
	HtmxA *link;
	const gchar *room_id;
	const gchar *last;
	guint unread;
	guint highlight;
	LatticeRoomFlags flags;
	g_autofree gchar *href = NULL;
	g_autofree gchar *chat = NULL;

	room_id = lattice_room_list_item_get_room_id(room);
	unread = lattice_room_list_item_get_unread_count(room);
	highlight = lattice_room_list_item_get_highlight_count(room);
	flags = lattice_room_list_item_get_flags(room);
	href = url_with("/", "room", room_id);
	chat = url_with("/chat", "room", room_id);

	li = htmx_li_new();
	/* a smart folder: its name (a link that opens it in the query pane,
	 * GET /query?folder=), query and new matches */
	if (lattice_room_list_item_get_smart_folder_id(room) != NULL)
	{
		g_autofree gchar *open = url_with("/query", "folder", lattice_room_list_item_get_smart_folder_id(room));

		dress(li, "room", NULL);
		htmx_element_add_class(HTMX_ELEMENT(li), "smart-folder");
		adopt(li, pane_link("/", open, "room-name", lattice_room_list_item_get_name(room)));
		last = lattice_room_list_item_get_topic(room);
		if (last != NULL && *last != '\0')
			adopt(li, span("room-last", last));
		if (unread > 0)
		{
			g_autofree gchar *count = g_strdup_printf("%u", unread);
			HtmxSpan *badge = span("badge", count);

			htmx_element_set_attribute(HTMX_ELEMENT(badge), "aria-label", "new matches");
			adopt(li, badge);
		}
		return li;
	}
	dress(li, "room", NULL);
	if (g_strcmp0(room_id, selected) == 0)
	{
		htmx_element_add_class(HTMX_ELEMENT(li), "selected");
		htmx_element_set_attribute(HTMX_ELEMENT(li), "aria-current", "true");
	}
	if (lattice_room_list_item_get_unread(room))
		htmx_element_add_class(HTMX_ELEMENT(li), "unread");

	/* a real link (works without script), upgraded to a pane swap */
	link = htmx_a_new_with_href(href);
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-get", chat);
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-target", "#chat");
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-push-url", href);
	{
		HtmxSpan *mark = initial(room_id, lattice_room_list_item_get_name(room));

		show_picture(self, mark, room_id, NULL, lattice_room_list_item_get_avatar_mxc(room));
		adopt(link, mark);
	}
	adopt(link, span("room-name", lattice_room_list_item_get_name(room)));
	/* a direct chat's other person: a dot and, for screen readers and
	 * the tooltip, the words (text only, escaped by the node) */
	{
		LatticePresence presence = lattice_room_list_item_get_presence(room);
		g_autofree gchar *words = lattice_presence_describe(presence, lattice_room_list_item_get_status_message(room));

		if (presence == LATTICE_PRESENCE_ONLINE || presence == LATTICE_PRESENCE_UNAVAILABLE)
		{
			HtmxSpan *dot = span(presence == LATTICE_PRESENCE_ONLINE ? "presence online" : "presence away",
			                     presence == LATTICE_PRESENCE_ONLINE ? "\xe2\x97\x8f" : "\xe2\x97\x8c");

			htmx_element_set_attribute(HTMX_ELEMENT(dot), "title", words);
			adopt(link, dot);
		}
	}
	if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
		adopt(link, span("room-last", "Invitation"));
	else
	{
		last = lattice_room_list_item_get_last_message(room);
		if (last != NULL && *last != '\0')
			adopt(link, span("room-last", last));
	}
	if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
		adopt(link, span("room-lock", "\xf0\x9f\x94\x92"));
	if (unread > 0 || highlight > 0)
	{
		g_autofree gchar *count = g_strdup_printf("%u", highlight > 0 ? highlight : unread);
		HtmxSpan *badge = span(highlight > 0 ? "badge highlight" : "badge", count);

		htmx_element_set_attribute(HTMX_ELEMENT(badge), "aria-label",
		                           highlight > 0 ? "mentions" : "unread messages");
		adopt(link, badge);
	}
	else if (lattice_room_list_item_get_unread(room))
	{
		/* unread, but nothing that notifies */
		HtmxSpan *dot = span("unread-dot", "\xe2\x97\x8f");

		htmx_element_set_attribute(HTMX_ELEMENT(dot), "role", "img");
		htmx_element_set_attribute(HTMX_ELEMENT(dot), "aria-label", "unread messages");
		adopt(link, dot);
	}
	adopt(li, link);
	return li;
}

/*
 * lattice_web_render_rooms:
 *
 * The room list, which refreshes itself on the "rooms" event; @oob marks
 * it for an out-of-band swap (sent along with a chat pane, so the
 * selection follows the room that was opened).
 */
gchar *
lattice_web_render_rooms(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           oob
){
	HtmxNav *nav;
	HtmxUl *list;
	GListModel *rooms;
	g_autofree gchar *refresh = NULL;
	guint n;
	guint i;

	nav = htmx_nav_new();
	htmx_element_set_id(HTMX_ELEMENT(nav), "rooms");
	dress(nav, "rooms", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(nav), "aria-label", "Rooms");
	refresh = url_with("/rooms", "room", room_id);
	htmx_element_set_attribute(HTMX_ELEMENT(nav), "hx-get", refresh);
	htmx_element_set_attribute(HTMX_ELEMENT(nav), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(nav), "hx-swap", "outerHTML");
	if (oob)
		htmx_element_set_attribute(HTMX_ELEMENT(nav), "hx-swap-oob", "true");

	list = htmx_ul_new();
	rooms = (self->rooms != NULL) ? G_LIST_MODEL(self->rooms) : NULL;
	n = (rooms != NULL) ? g_list_model_get_n_items(rooms) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);
		guint start = 0;
		const gchar *group = lattice_room_list_model_get_section(self->rooms, i, &start, NULL);

		/* a group starts here: the collapsed groups since the one above,
		 * then its own heading */
		if (group != NULL && start == i)
		{
			const gchar *above = NULL;

			if (i > 0)
			{
				g_autoptr(LatticeRoomListItem) prev = g_list_model_get_item(rooms, i - 1);

				above = lattice_room_list_model_get_group_id(self->rooms, lattice_room_list_item_get_room_id(prev));
			}
			group_headings(self, list, above, group, room_id);
		}
		adopt(list, room_row(self, room, room_id));
	}
	/* the collapsed groups after the last room (or all of them) */
	if (self->rooms != NULL)
	{
		const gchar *last = NULL;

		if (n > 0)
		{
			g_autoptr(LatticeRoomListItem) tail = g_list_model_get_item(rooms, n - 1);

			last = lattice_room_list_model_get_group_id(self->rooms, lattice_room_list_item_get_room_id(tail));
		}
		group_headings(self, list, last, NULL, room_id);
	}
	if (n == 0 && (self->rooms == NULL || lattice_room_list_model_get_n_rooms(self->rooms) == 0))
		adopt(list, dress(htmx_li_new(), "empty", "No rooms yet"));
	adopt(nav, list);

	/* the status line under the list: connection, last notice */
	{
		HtmxDiv *status = htmx_div_new();
		g_autofree gchar *label = lattice_app_get_account_label(self->app);
		const gchar *state = lattice_app_get_sync_status(self->app);   /* "Syncing 120 of 400 rooms" */
		g_autofree gchar *line = g_strdup_printf("%s \xc2\xb7 %s", label != NULL ? label : "",
		                                         state != NULL ? state
		                                         : lattice_sync_state_get_label(lattice_app_get_sync_state(self->app)));

		dress(status, "status", NULL);
		adopt(status, span("account", line));
		/* Security & Privacy, and a waiting verification request */
		if (lattice_app_get_security(self->app) != NULL)
		{
			HtmxA *link;
			gboolean waiting = lattice_web_verification_waits(self);
			g_autofree gchar *text = NULL;

			if (waiting)
				text = g_strdup_printf("%s \xe2\x80\x94 open",
				                       lattice_verification_session_get_title(self->verify));
			link = htmx_a_new_with_href("/");
			htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-get", "/security");
			htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-target", "#chat");
			htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-swap", "outerHTML");
			dress(link, waiting ? "security-link verify-request" : "security-link",
			      waiting ? text : "Security & Privacy");
			adopt(status, link);
		}
		if (self->status != NULL)
			adopt(status, span("notice", self->status));
		/* messages of an earlier run wait for a word */
		if (lattice_web_held_count(self) > 0)
		{
			g_autofree gchar *text = g_strdup_printf("%u not sent before lattice closed \xe2\x80\x94 review",
			                                         lattice_web_held_count(self));

			adopt(status, pane_link("/", "/held", "security-link held-link", text));
		}
		/* emoji work here, setting up recovery does not: say where to */
		{
			LatticeSecurityCenter *security = lattice_app_get_security(self->app);

			if (security != NULL && lattice_security_center_needs_setup(security))
				adopt(status, span("security-hint",
				                   "Set up recovery in the desktop or terminal app (Security & Privacy) "
				                   "so others can verify you"));
			else if (security != NULL && lattice_security_center_needs_verification(security))
				adopt(status, span("security-hint",
				                   "Verify this session with another of yours in Security & Privacy to read "
				                   "your encrypted history"));
		}
		adopt(nav, status);
	}
	return finish(nav);
}

/* ── the timeline ────────────────────────────────────────────────────── */

/*
 * inline_images:
 *
 * The sanitizer keeps an <img> (a custom emoji, MSC2545, or an inline
 * image) only with an mxc:// source, which a browser cannot load (and
 * the policy would refuse).  Each `src="mxc://..."` becomes the
 * same-origin "/media?room=R&event=E&inline=MXC", which serves it only
 * if that exact source is in this event's sanitized HTML.  The
 * sanitizer's mxc addresses hold no character HTML needs escaped; the
 * query is percent-encoded and its "&" written as "&amp;".  Without an
 * event id (a local echo) the HTML is kept as it is.
 */
static gchar *
inline_images(
	const gchar *html,
	const gchar *room_id,
	const gchar *event_id
){
	static const gchar needle[] = " src=\"mxc://";
	g_autofree gchar *room = NULL;
	g_autofree gchar *event = NULL;
	GString *out;
	const gchar *p;
	const gchar *hit;

	if (room_id == NULL || event_id == NULL || event_id[0] != '$' || strstr(html, needle) == NULL)
		return g_strdup(html);
	room = g_uri_escape_string(room_id, NULL, FALSE);
	event = g_uri_escape_string(event_id, NULL, FALSE);
	out = g_string_new(NULL);
	p = html;
	while ((hit = strstr(p, needle)) != NULL)
	{
		const gchar *start = hit + strlen(" src=\"");
		const gchar *end = strchr(start, '"');
		g_autofree gchar *mxc = NULL;
		g_autofree gchar *escaped = NULL;

		if (end == NULL)
			break;
		mxc = g_strndup(start, (gsize)(end - start));
		escaped = g_uri_escape_string(mxc, NULL, FALSE);
		g_string_append_len(out, p, (gssize)(hit - p));
		g_string_append_printf(out, " src=\"/media?room=%s&amp;event=%s&amp;inline=%s\" loading=\"lazy\"", room,
		                       event, escaped);
		p = end + 1;
	}
	g_string_append(out, p);
	return g_string_free(out, FALSE);
}

/*
 * poll_card:
 *
 * Under a POLL row's question: one button per answer (the own vote
 * marked, the library's label with counts only while results are
 * visible, a <progress> bar then; the policy allows no inline style),
 * the library's summary, and "End poll" for whoever may end it.  A click
 * posts /vote, which does what a click means (single choice replaces,
 * multiple toggles); buttons are disabled when the poll takes no vote.
 */
static HtmxDiv *
poll_card(
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	HtmxDiv *card;
	LatticePoll *poll;
	GListModel *answers;
	const gchar *event_id;
	g_autofree gchar *summary = NULL;
	gboolean multi;
	gboolean can_vote;
	guint i;

	card = htmx_div_new();
	dress(card, "poll", NULL);
	poll = lattice_timeline_item_get_poll(item);
	event_id = lattice_timeline_item_get_event_id(item);
	if (poll == NULL || event_id == NULL || event_id[0] != '$')
	{
		adopt(card, span("dim", "loading the poll\xe2\x80\xa6"));
		return card;
	}
	multi = lattice_poll_get_max_selections(poll) > 1;
	can_vote = lattice_poll_can_vote(poll);
	answers = lattice_poll_get_answers(poll);
	for (i = 0; i < g_list_model_get_n_items(answers); i++)
	{
		g_autoptr(LatticePollAnswer) answer = g_list_model_get_item(answers, i);
		g_autofree gchar *label = lattice_poll_dup_answer_label(poll, answer);
		g_autofree gchar *vals = vals_json(room_id, event_id, lattice_poll_answer_get_id(answer));
		gboolean selected = lattice_poll_answer_get_selected(answer);
		g_autofree gchar *text = g_strdup_printf("%s %s",
		                                         selected ? (multi ? "\xe2\x98\x91" : "\xe2\x97\x89")
		                                                  : (multi ? "\xe2\x98\x90" : "\xe2\x97\x8b"),
		                                         label);
		HtmxButton *button = action_button(text, selected ? "poll-answer selected" : "poll-answer", "/vote", vals,
		                                   "#timeline", NULL);

		htmx_element_set_attribute(HTMX_ELEMENT(button), "aria-pressed", selected ? "true" : "false");
		if (lattice_poll_answer_get_winning(answer))
			htmx_element_add_class(HTMX_ELEMENT(button), "winning");
		if (!can_vote)
			htmx_element_set_attribute(HTMX_ELEMENT(button), "disabled", "disabled");
		adopt(card, button);
		if (lattice_poll_get_results_visible(poll))
		{
			HtmxProgress *bar = htmx_progress_new_with_value(lattice_poll_answer_get_percent(answer), 100);

			dress(bar, "poll-bar", NULL);
			htmx_element_set_attribute(HTMX_ELEMENT(bar), "aria-label", label);
			adopt(card, bar);
		}
	}
	summary = lattice_poll_dup_summary(poll);
	adopt(card, span("poll-summary dim", summary));
	if (lattice_poll_get_can_end(poll))
	{
		g_autofree gchar *vals = vals_json(room_id, event_id, NULL);

		adopt(card, action_button("End poll", "poll-end", "/endpoll", vals, "#timeline", NULL));
	}
	return card;
}

/* The body of a message row: sanitized HTML from the library, or text. */
static HtmxDiv *
message_body(
	const gchar         *room_id,
	LatticeTimelineItem *item,
	guint64              animate_max,
	gboolean             shown
){
	HtmxDiv *body;
	LatticeTimelineItemKind kind;
	LatticeRichText *rich;
	const gchar *text;

	body = htmx_div_new();
	dress(body, "body", NULL);
	kind = lattice_timeline_item_get_kind(item);
	text = lattice_timeline_item_get_body(item);
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	{
		static const gchar *const names[] = { "image", "video", "file", "audio", "sticker", "voice message" };
		const gchar *what;
		const gchar *name;
		const gchar *event_id;
		gboolean has_caption;
		g_autofree gchar *size = NULL;
		g_autofree gchar *label = NULL;
		g_autofree gchar *full = NULL;
		HtmxA *link;

		what = (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE) ? names[0] :
		       (kind == LATTICE_TIMELINE_ITEM_KIND_VIDEO) ? names[1] :
		       (kind == LATTICE_TIMELINE_ITEM_KIND_FILE) ? names[2] :
		       (kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) ? names[4] :
		       lattice_timeline_item_get_is_voice(item) ? names[5] : names[3];
		size = lattice_timeline_item_get_media_size(item) > 0
		       ? lattice_text_format_size(lattice_timeline_item_get_media_size(item)) : NULL;
		/* the label names the file; a caption (spec v1.10) is the body,
		 * rendered under it like a message */
		name = (kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) ? text : lattice_timeline_item_get_media_filename(item);
		has_caption = (lattice_timeline_item_get_caption(item) != NULL);
		label = g_strdup_printf("[%s: %s%s%s]", what, name != NULL ? name : "", size != NULL ? " " : "",
		                        size != NULL ? size : "");
		event_id = lattice_timeline_item_get_event_id(item);
		/* a local echo has no event yet: the label only */
		if (room_id == NULL || event_id == NULL || event_id[0] != '$' ||
		    lattice_timeline_item_get_media_mxc(item) == NULL)
		{
			adopt(body, span("media", label));
			if (has_caption)
				break;
			return body;
		}
		full = media_url(room_id, event_id, FALSE);
		link = htmx_a_new_with_href(full);
		htmx_a_set_target(link, "_blank");
		htmx_a_set_rel(link, "noopener noreferrer");
		/* images and stickers: an inline preview that opens the original;
		 * everything else downloads (the route never renders it inline) */
		if (!shown && (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER))
		{
			/* media.hidden_rooms: a link to it, nothing of it here */
			g_autofree gchar *hidden = g_strdup_printf("Hidden %s: show", kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE
			                                           ? "picture" : "sticker");

			dress(link, "media hidden", hidden);
		}
		else if (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER)
		{
			/* ui.gif_autoplay always: an animated type under the
			 * auto-download cap shows the original, which the browser
			 * plays (a server thumbnail is a still); else the thumbnail */
			gboolean animate = kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE && animate_max > 0 &&
			                   lattice_media_is_animatable_mime(lattice_timeline_item_get_media_mimetype(item)) &&
			                   lattice_timeline_item_get_media_size(item) > 0 &&
			                   lattice_timeline_item_get_media_size(item) <= animate_max;
			g_autofree gchar *thumb = media_url(room_id, event_id, !animate);
			HtmxImg *img = htmx_img_new_with_src(thumb, name != NULL ? name : what);
			guint w = lattice_timeline_item_get_media_width(item);
			guint h = lattice_timeline_item_get_media_height(item);

			htmx_img_set_loading(img, "lazy");
			/* the box the preview fills, so the timeline does not jump */
			if (w > 0 && h > 0)
			{
				gdouble scale = MIN(1.0, MIN((gdouble)LATTICE_WEB_THUMB_WIDTH / w,
				                             (gdouble)LATTICE_WEB_THUMB_HEIGHT / h));

				htmx_img_set_width(img, MAX(1, (guint)(w * scale)));
				htmx_img_set_height(img, MAX(1, (guint)(h * scale)));
			}
			dress(img, "media-image", NULL);
			dress(link, "media-preview", NULL);
			adopt(link, img);
		}
		else
			dress(link, "media download", label);
		adopt(body, link);
		if (has_caption)
			break;
		return body;
	}
	case LATTICE_TIMELINE_ITEM_KIND_REDACTED:
		adopt(body, span("dim", "(message deleted)"));
		return body;
	case LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE:
	{
		const gchar *detail = lattice_timeline_item_get_verification_detail(item);

		adopt(body, span("error", "\xe2\x9c\x97 unable to decrypt this message"));
		if (detail != NULL)
			adopt(body, span("dim", detail));
		return body;
	}
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
	{
		g_autofree gchar *prefix = g_strdup_printf("* %s ", lattice_timeline_item_get_sender_name(item));

		htmx_element_add_class(HTMX_ELEMENT(body), "emote");
		adopt(body, span("emote-sender", prefix));
		break;
	}
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		htmx_element_add_class(HTMX_ELEMENT(body), "notice");
		break;
	default:
		break;
	}

	/* the content: the sanitizer's HTML, or the plain body escaped */
	rich = lattice_timeline_item_get_rich_text(item);
	if (rich != NULL && lattice_rich_text_get_display_html(rich) != NULL)
	{
		HtmxDiv *content = htmx_div_new();
		g_autofree gchar *html = inline_images(lattice_rich_text_get_display_html(rich), room_id,
		                                       lattice_timeline_item_get_event_id(item));

		dress(content, lattice_timeline_item_get_big_emoji(item) ? "content big-emoji" : "content", NULL);
		htmx_node_set_html_content(HTMX_NODE(content), html);
		adopt(body, content);
	}
	else
		adopt(body, dress(htmx_div_new(), "content", text != NULL ? text : ""));
	if (kind == LATTICE_TIMELINE_ITEM_KIND_POLL && room_id != NULL)
		adopt(body, poll_card(room_id, item));
	/* where a game stands (it is played in the GTK frontend); escaped text */
	if (kind == LATTICE_TIMELINE_ITEM_KIND_GAME && lattice_timeline_item_get_game(item) != NULL)
	{
		g_autofree gchar *status = lattice_game_dup_status_text(lattice_timeline_item_get_game(item));

		adopt(body, dress(htmx_div_new(), "dim", status));
	}
	return body;
}

/* " (edited)", the trust badge, "sending…" after a body. */
static HtmxDiv *
message_meta(
	LatticeTimelineItem *item
){
	HtmxDiv *meta;
	LatticeVerification trust;

	meta = htmx_div_new();
	dress(meta, "meta", NULL);
	if (lattice_timeline_item_get_edited(item))
		adopt(meta, span("dim", "(edited)"));
	trust = lattice_timeline_item_get_verification(item);
	/* a trust mark is about a received event: a local echo that is still
	 * sending, or failed, has none (it read "✓ not sent") */
	if (lattice_timeline_item_get_encrypted(item) &&
	    lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT)
	{
		if (trust == LATTICE_VERIFICATION_VERIFIED)
			adopt(meta, span("trust verified", "\xe2\x9c\x93"));
		else if (trust == LATTICE_VERIFICATION_UNVERIFIED)
			adopt(meta, span("trust warning", "\xe2\x9a\xa0 unverified session"));
		else if (trust == LATTICE_VERIFICATION_UNKNOWN_DEVICE)
			adopt(meta, span("trust warning", "\xe2\x9a\xa0 unknown session"));
		else if (trust == LATTICE_VERIFICATION_UNTRUSTED_FORWARDED)
			adopt(meta, span("trust warning", "\xe2\x9a\xa0 sender not confirmed"));
	}
	/* the room is encrypted, this message was not */
	if (lattice_timeline_item_get_cleartext_warning(item))
		adopt(meta, span("trust warning", "\xe2\x9a\xa0 not encrypted"));
	if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENDING)
		adopt(meta, span("dim", "\xe2\x80\xa6sending"));
	if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED)
	{
		const gchar *reason = lattice_timeline_item_get_send_error(item);

		/* written in an earlier run, and what sending it again may do */
		if (lattice_timeline_item_get_held(item) == LATTICE_HELD_STATE_MAYBE_SENT)
			reason = "may have been sent already";
		else if (lattice_timeline_item_get_held(item) == LATTICE_HELD_STATE_UNSENT)
			reason = "not sent before lattice closed";
		adopt(meta, span("error", reason != NULL ? reason : "not sent"));
	}
	return meta;
}

/* The reaction chips (own ones marked) and the row's actions. */
static void
message_actions(
	HtmxLi                *row,
	LatticeTimelineItem   *item,
	LatticeChatController *controller,
	const gchar           *room_id
){
	GListModel *reactions;
	const gchar *event_id;
	guint i;

	/* not sent: again, or away with it */
	if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED && room_id != NULL &&
	    lattice_timeline_item_get_txn_id(item) != NULL)
	{
		HtmxDiv *failed = htmx_div_new();
		g_autofree gchar *vals = vals_json(room_id, NULL, lattice_timeline_item_get_txn_id(item));

		dress(failed, "failed-actions", NULL);
		adopt(failed, action_button("Send again", "act", "/retry", vals, "#composer", NULL));
		adopt(failed, action_button("Discard", "act", "/discard", vals, "#composer", NULL));
		adopt(row, failed);
	}
	event_id = lattice_timeline_item_get_event_id(item);
	if (event_id == NULL)
		return;
	reactions = lattice_timeline_item_get_reactions(item);
	if (reactions != NULL && g_list_model_get_n_items(reactions) > 0)
	{
		HtmxDiv *chips = htmx_div_new();

		dress(chips, "reactions", NULL);
		for (i = 0; i < g_list_model_get_n_items(reactions); i++)
		{
			g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);
			g_autofree gchar *name = controller != NULL
				? lattice_chat_controller_name_reaction(controller, r)
				: g_strdup(lattice_reaction_get_key(r));
			g_autofree gchar *label = g_strdup_printf("%s %u", name,
			                                          lattice_reaction_get_count(r));
			g_autofree gchar *who = controller != NULL
				? lattice_chat_controller_describe_reactors(controller, r, NULL) : NULL;
			g_autofree gchar *vals = vals_json(room_id, event_id, lattice_reaction_get_key(r));

			adopt(chips, action_button(label, lattice_reaction_get_mine(r) ? "reaction mine" : "reaction",
			                           "/react", vals, "#timeline", who));
		}
		adopt(row, chips);
	}

	/* reply, a quick reaction, edit: shown on hover or focus */
	{
		HtmxDiv *actions = htmx_div_new();
		g_autofree gchar *vals = vals_json(room_id, event_id, NULL);
		g_autofree gchar *thumbs = vals_json(room_id, event_id, "\xf0\x9f\x91\x8d");

		dress(actions, "actions", NULL);
		if (controller != NULL && lattice_chat_controller_can_reply(controller, item))
			adopt(actions, action_button("Reply", "act", "/reply", vals, "#composer", "Reply to this message"));
		adopt(actions, action_button("\xf0\x9f\x91\x8d", "act", "/react", thumbs, "#timeline", "React with a thumbs up"));
		if (controller != NULL && lattice_chat_controller_can_edit(controller, item))
			adopt(actions, action_button("Edit", "act", "/edit", vals, "#composer", "Edit this message"));
		/* pin, forward, copy as, source, report, remove: the message's page */
		if (room_id != NULL && event_id[0] == '$')
		{
			g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);
			g_autofree gchar *event = g_uri_escape_string(event_id, NULL, FALSE);
			g_autofree gchar *url = g_strdup_printf("/message?room=%s&event=%s", room, event);
			g_autofree gchar *href = url_with("/", "room", room_id);
			HtmxA *more = pane_link(href, url, "act", "More\xe2\x80\xa6");

			htmx_element_set_attribute(HTMX_ELEMENT(more), "title", "Thread, pin, forward, copy, source, report, remove");
			adopt(actions, more);
		}
		adopt(row, actions);
	}
}

/* One timeline row. */
static HtmxLi *
timeline_row(
	LatticeWebBackend     *self,
	LatticeTimelineItem   *item,
	LatticeChatController *controller,
	const gchar           *room_id,
	LatticeTimeFormat      time_format,
	guint64                animate_max
){
	HtmxLi *row;
	LatticeTimelineItemKind kind;
	g_autofree gchar *at = NULL;

	row = htmx_li_new();
	kind = lattice_timeline_item_get_kind(item);
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER:
		dress(row, "day", NULL);
		adopt(row, span(NULL, lattice_timeline_item_get_body(item)));
		return row;
	case LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER:
		dress(row, "unread-marker", NULL);
		adopt(row, span(NULL, "New messages"));
		return row;
	case LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING:
		dress(row, "security-warning", NULL);
		adopt(row, dress(htmx_strong_new(), NULL, "\xe2\x9a\xa0 Encryption identity changed"));
		adopt(row, span(NULL, lattice_timeline_item_get_body(item)));
		{
			HtmxButton *accept = lattice_web_identity_button(self, room_id, lattice_timeline_item_get_sender_id(item));

			if (accept != NULL)
				adopt(row, accept);
		}
		return row;
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
	case LATTICE_TIMELINE_ITEM_KIND_CALL:
		dress(row, "state", lattice_timeline_item_get_body(item));
		return row;
	default:
		break;
	}

	/* a message: run grouping comes from the library (run-start) */
	dress(row, "msg", NULL);
	if (lattice_timeline_item_get_event_id(item) != NULL)
		htmx_element_set_attribute(HTMX_ELEMENT(row), "data-event", lattice_timeline_item_get_event_id(item));
	if (lattice_timeline_item_get_is_own(item))
		htmx_element_add_class(HTMX_ELEMENT(row), "own");
	htmx_element_add_class(HTMX_ELEMENT(row), lattice_timeline_item_get_run_start(item) ? "run-start" : "run-cont");
	at = lattice_text_time_label(lattice_timeline_item_get_timestamp(item), time_format);
	if (lattice_timeline_item_get_run_start(item))
	{
		HtmxDiv *head = htmx_div_new();
		g_autofree gchar *hue = g_strdup_printf("sender hue-%u",
		                                        lattice_text_sender_hue(lattice_timeline_item_get_sender_id(item)));

		dress(head, "msg-head", NULL);
		if (!lattice_timeline_item_get_is_own(item))
		{
			HtmxSpan *mark = initial(lattice_timeline_item_get_sender_id(item),
			                         lattice_timeline_item_get_sender_name(item));

			if (lattice_timeline_item_get_event_id(item) != NULL)
				show_picture(self, mark, room_id, lattice_timeline_item_get_event_id(item),
				             lattice_timeline_item_get_avatar_mxc(item));
			adopt(head, mark);
		}
		adopt(head, span(lattice_timeline_item_get_is_own(item) ? "sender own" : hue,
		                 lattice_timeline_item_get_sender_name(item)));
		adopt(head, dress(htmx_time_new(), "time", at));
		adopt(row, head);
	}
	else
		adopt(row, dress(htmx_time_new(), "time gutter", at));

	/* the quoted reply */
	if (lattice_timeline_item_get_reply_to(item) != NULL)
	{
		const gchar *preview = lattice_timeline_item_get_reply_preview(item);

		adopt(row, dress(htmx_blockquote_new(), "reply-quote", preview != NULL ? preview : "an earlier message"));
	}
	adopt(row, message_body(room_id, item, animate_max, lattice_app_get_media_shown(self->app, room_id, item)));
	adopt(row, message_meta(item));
	/* a thread started here: its summary, which opens it */
	{
		LatticeThread *thread = lattice_timeline_item_get_thread(item);
		const gchar *event_id = lattice_timeline_item_get_event_id(item);

		if (thread != NULL && room_id != NULL && event_id != NULL && lattice_thread_get_reply_count(thread) > 0)
		{
			g_autofree gchar *url = thread_url(room_id, event_id);
			g_autofree gchar *href = url_with("/", "room", room_id);
			g_autofree gchar *text = lattice_thread_describe(thread);

			adopt(row, pane_link(href, url, "thread-summary", text));
		}
	}
	message_actions(row, item, controller, room_id);
	return row;
}

/*
 * lattice_web_render_timeline:
 *
 * The newest LATTICE_WEB_MAX_ROWS rows of @room_id, which refresh
 * themselves on the room's "timeline" event.  With @at, a message older
 * than those, as many rows around it (data-window), which stay around it
 * when they refresh, and a link to the newest ones.
 */
gchar *
lattice_web_render_timeline(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *at
){
	HtmxDiv *pane;
	HtmxOl *list;
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeTimeFormat time_format;
	guint64 animate_max;
	g_autofree gchar *format = NULL;
	g_autofree gchar *refresh = NULL;
	guint first;
	guint end;
	guint n;
	guint i;

	pane = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(pane), "timeline");
	dress(pane, "timeline", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(pane), "role", "log");
	htmx_element_set_attribute(HTMX_ELEMENT(pane), "aria-live", "polite");
	refresh = url_with("/timeline", "room", room_id);
	if (thread != NULL)
	{
		g_autofree gchar *root = g_uri_escape_string(thread, NULL, FALSE);
		gchar *with_thread = g_strdup_printf("%s&thread=%s", refresh, root);

		g_free(refresh);
		refresh = with_thread;
	}
	htmx_element_set_attribute(HTMX_ELEMENT(pane), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(pane), "hx-swap", "outerHTML");

	/* a thread's own timeline and controller, or the room's */
	timeline = (room_id == NULL) ? NULL
	           : (thread != NULL) ? lattice_app_get_thread_timeline(self->app, room_id, thread)
	                              : lattice_app_get_timeline(self->app, room_id);
	if (timeline == NULL)
		return finish(pane);
	/* which rows: the newest, or the ones around @at */
	n = g_list_model_get_n_items(G_LIST_MODEL(timeline));
	first = (n > LATTICE_WEB_MAX_ROWS) ? n - LATTICE_WEB_MAX_ROWS : 0;
	end = n;
	for (i = 0; at != NULL && i < first; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		g_autofree gchar *event = NULL;
		gchar *with_at;

		if (g_strcmp0(lattice_timeline_item_get_event_id(item), at) != 0)
			continue;
		first = (i > LATTICE_WEB_MAX_ROWS / 2) ? i - LATTICE_WEB_MAX_ROWS / 2 : 0;
		end = MIN(n, first + LATTICE_WEB_MAX_ROWS);
		event = g_uri_escape_string(at, NULL, FALSE);
		with_at = g_strdup_printf("%s&at=%s", refresh, event);
		g_free(refresh);
		refresh = with_at;
		htmx_element_set_attribute(HTMX_ELEMENT(pane), "data-window", "1");
		break;
	}
	htmx_element_set_attribute(HTMX_ELEMENT(pane), "hx-get", refresh);
	controller = (thread != NULL) ? lattice_app_get_thread_controller(self->app, room_id, thread)
	                              : lattice_app_get_chat_controller(self->app, room_id);
	format = lattice_config_get_string(lattice_app_get_config(self->app), "ui.time_format");
	time_format = lattice_time_format_from_string(format);
	animate_max = lattice_web_animate_max(lattice_app_get_config(self->app));
	if (thread != NULL)
		lattice_web_watch_thread(self, room_id, thread);
	else
		lattice_web_watch_room(self, room_id);

	/* the room's pinned messages: a banner that opens them */
	if (thread == NULL)
	{
		LatticeRoom *room = lattice_app_get_room(self->app, room_id);
		g_auto(GStrv) pinned = room != NULL ? lattice_room_get_pinned_events(room) : NULL;
		guint count = pinned != NULL ? g_strv_length(pinned) : 0;

		if (count > 0)
		{
			g_autofree gchar *url = url_with("/pins", "room", room_id);
			g_autofree gchar *href = url_with("/", "room", room_id);
			g_autofree gchar *label = g_strdup_printf("\xf0\x9f\x93\x8c %u pinned message%s", count,
			                                          count == 1 ? "" : "s");

			adopt(pane, pane_link(href, url, "pins-banner", label));
		}
	}
	list = htmx_ol_new();
	for (i = first; i < end; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		adopt(list, timeline_row(self, item, controller, room_id, time_format, animate_max));
	}
	adopt(pane, list);
	if (end < n)
	{
		g_autofree gchar *url = (thread != NULL) ? thread_url(room_id, thread) : url_with("/chat", "room", room_id);
		g_autofree gchar *href = url_with("/", "room", room_id);

		adopt(pane, pane_link(href, url, "newest-link", "\xe2\x86\x93 To the newest messages"));
	}
	return finish(pane);
}

/* ── composer completion ─────────────────────────────────────────────── */

/**
 * lattice_web_completion_items:
 * @self: the backend
 * @room_id: the room
 * @thread: (nullable): the thread the composer replies in
 * @text: the composer's text
 * @cursor: the cursor, in characters
 *
 * The library's candidates for the trigger at @cursor (/command, @user,
 * #room, :emoji), configured as the terminal's composer is: the
 * controller's commands (built-ins and plugins), the room's members, the
 * account's rooms, emoji when composer.emoji_completion is on.
 *
 * Returns: (transfer full): a #GListModel of #LatticeCompletionItem
 */
GListModel *
lattice_web_completion_items(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *text,
	gint               cursor
){
	g_autoptr(LatticeComposerCompletion) completion = lattice_composer_completion_new();
	LatticeChatController *controller;

	controller = (thread != NULL) ? lattice_app_get_thread_controller(self->app, room_id, thread)
	                              : lattice_app_get_chat_controller(self->app, room_id);
	if (controller != NULL)
		lattice_chat_controller_update_completion(controller, completion);
	lattice_composer_completion_set_members(completion, lattice_app_get_members(self->app, room_id));
	if (self->rooms != NULL)
		lattice_composer_completion_set_rooms(completion, G_LIST_MODEL(self->rooms));
	lattice_composer_completion_set_emoji_enabled(completion,
	                                              lattice_config_get_boolean(lattice_app_get_config(self->app),
	                                                                         "composer.emoji_completion"));
	if (controller != NULL)
		return lattice_chat_controller_complete(controller, completion, text, cursor, LATTICE_WEB_MAX_COMPLETIONS);
	return lattice_composer_completion_complete(completion, text, cursor, LATTICE_WEB_MAX_COMPLETIONS);
}

/**
 * lattice_web_render_completion:
 * @self: the backend
 * @room_id: (nullable): the room
 * @thread: (nullable): the thread
 * @text: (nullable): the composer's text
 * @cursor: the cursor, in characters
 *
 * The suggestion list above the composer (#completion): one button per
 * candidate, its label and detail, posting /complete/apply with its
 * position.  Empty (but present, so it can be swapped) when nothing is
 * being completed.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_completion(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *text,
	gint               cursor
){
	HtmxDiv *box;
	g_autoptr(GListModel) items = NULL;
	guint n;
	guint i;

	box = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(box), "completion");
	dress(box, "completion", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(box), "role", "listbox");
	htmx_element_set_attribute(HTMX_ELEMENT(box), "aria-label", "Suggestions");
	if (room_id == NULL || text == NULL)
		return finish(box);
	items = lattice_web_completion_items(self, room_id, thread, text, cursor);
	n = (items != NULL) ? g_list_model_get_n_items(items) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(items, i);
		g_autofree gchar *index = g_strdup_printf("%u", i);
		g_autofree gchar *vals = vals_json(room_id, NULL, index);
		const gchar *detail = lattice_completion_item_get_detail(item);
		HtmxButton *button;

		button = action_button(lattice_completion_item_get_label(item), i == 0 ? "suggestion first" : "suggestion",
		                       "/complete/apply", vals, "#composer", detail);
		htmx_element_set_attribute(HTMX_ELEMENT(button), "role", "option");
		if (detail != NULL && *detail != '\0')
		{
			adopt(button, span("suggestion-detail dim", detail));
		}
		adopt(box, button);
	}
	return finish(box);
}

/* ── the composer ────────────────────────────────────────────────────── */

/*
 * lattice_web_render_mode:
 *
 * "Replying to Alice: …" or "Editing your message", from the library,
 * with Cancel; empty (but there, so it can be swapped) otherwise.  @oob
 * swaps it alone, so what is typed under it is left as it is.
 */
gchar *
lattice_web_render_mode(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	gboolean           oob
){
	LatticeChatController *controller = lattice_web_controller_for(self, room_id, thread);
	HtmxDiv *banner = htmx_div_new();
	g_autofree gchar *mode = NULL;

	htmx_element_set_id(HTMX_ELEMENT(banner), "composer-mode");
	if (oob)
		htmx_element_set_attribute(HTMX_ELEMENT(banner), "hx-swap-oob", "true");
	mode = (controller != NULL) ? lattice_chat_controller_describe_mode(controller) : NULL;
	if (mode != NULL)
	{
		g_autofree gchar *vals = vals_json(room_id, NULL, NULL);

		dress(banner, "mode", NULL);
		adopt(banner, span(NULL, mode));
		adopt(banner, action_button("Cancel", "act", "/cancel", vals, "#composer", NULL));
	}
	return finish(banner);
}

/*
 * lattice_web_render_composer:
 *
 * The composer form: the library's reply/edit banner with a cancel
 * button, the text (kept after a refused send) and Send.  @notice is a
 * plain-text line (a command's output, a refusal).
 */
gchar *
lattice_web_render_composer(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
){
	return lattice_web_render_composer_at(self, room_id, thread, draft, notice, NULL, -1);
}

/**
 * lattice_web_render_composer_at:
 * @self: the backend
 * @room_id: (nullable): the room
 * @thread: (nullable): the thread the composer replies in
 * @draft: (nullable): the text
 * @notice: (nullable): a plain-text line under the mode banner
 * @asks: (nullable): a question's HTML (lattice_web_confirm_ask())
 * @cursor: where the script puts the cursor (characters), -1 for the end
 *
 * lattice_web_render_composer() with a question, or with a cursor (after
 * a completion).  Without a @draft, a message being edited is there: an
 * edit left by going to another room comes back with its text, not with
 * an empty box that would replace the message.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_composer_at(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice,
	const gchar       *asks,
	gint               cursor
){
	HtmxForm *form;
	HtmxTextarea *text;
	HtmxButton *send;
	LatticeChatController *controller;
	g_autofree gchar *edited = NULL;

	form = htmx_form_new();
	htmx_element_set_id(HTMX_ELEMENT(form), "composer");
	dress(form, "composer", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/send");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#composer");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	if (room_id == NULL)
		return finish(form);
	controller = (thread != NULL) ? lattice_app_get_thread_controller(self->app, room_id, thread)
	                              : lattice_app_get_chat_controller(self->app, room_id);
	adopt(form, htmx_input_new_hidden("room", room_id));
	/* in a thread pane: every action of the pane names the thread */
	if (thread != NULL)
	{
		HtmxInput *root = htmx_input_new_hidden("thread", thread);

		htmx_element_set_id(HTMX_ELEMENT(root), "thread-id");
		adopt(form, root);
	}

	if (draft == NULL && controller != NULL && lattice_chat_controller_get_editing(controller) != NULL)
	{
		g_autofree gchar *event_id = g_strdup(lattice_chat_controller_get_editing(controller));

		/* the message can be edited no more (removed meanwhile): no edit */
		if (lattice_chat_controller_start_edit(controller, event_id, &edited))
			draft = edited;
		else
			lattice_chat_controller_cancel(controller);
	}
	{
		g_autofree gchar *mode = lattice_web_render_mode(self, room_id, thread, FALSE);
		HtmxDiv *holder = htmx_div_new();

		/* our own markup, rendered above */
		htmx_node_set_html_content(HTMX_NODE(holder), mode);
		dress(holder, "mode-holder", NULL);
		adopt(form, holder);
	}
	if (notice != NULL)
		adopt(form, dress(htmx_div_new(), "composer-notice", notice));
	if (asks != NULL)
	{
		HtmxDiv *holder = htmx_div_new();

		htmx_node_set_html_content(HTMX_NODE(holder), asks);
		dress(holder, "confirm-holder", NULL);
		adopt(form, holder);
	}

	/* suggestions, filled by GET /complete as the user types */
	{
		g_autofree gchar *box = lattice_web_render_completion(self, NULL, NULL, NULL, 0);
		HtmxDiv *holder = htmx_div_new();

		htmx_node_set_html_content(HTMX_NODE(holder), box);
		dress(holder, "completion-holder", NULL);
		adopt(form, holder);
	}

	text = htmx_textarea_new_with_name("body");
	htmx_element_set_id(HTMX_ELEMENT(text), "composer-text");
	htmx_textarea_set_rows(text, 2);
	htmx_textarea_set_placeholder(text, thread != NULL ? "Reply in thread (Enter sends, Shift+Enter for a new line)"
	                                                   : "Message (Enter sends, Shift+Enter for a new line)");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "aria-label", "Message");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "maxlength", "32768");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "autofocus", "autofocus");
	/* typing asks for suggestions; the script adds the cursor (characters) */
	htmx_element_set_attribute(HTMX_ELEMENT(text), "hx-get", "/complete");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "hx-trigger", "input changed delay:120ms, click");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "hx-target", "#completion");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "hx-include", "#composer [name=room], #thread-id");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "aria-controls", "completion");
	if (cursor >= 0)
	{
		g_autofree gchar *at = g_strdup_printf("%d", cursor);

		htmx_element_set_attribute(HTMX_ELEMENT(text), "data-cursor", at);
	}
	if (draft != NULL)
		htmx_node_set_text_content(HTMX_NODE(text), draft);
	adopt(form, text);
	send = htmx_button_new_with_label("Send");
	htmx_button_set_button_type(send, HTMX_BUTTON_SUBMIT);
	adopt(form, send);
	return finish(form);
}

/*
 * attach_bar:
 *
 * Under the composer: a file to send (multipart POST /upload; the line
 * under the form, the timeline and the reply banner come back, never the
 * composer, where a message may be half written) with an optional
 * caption, and a link to create a poll.  The CSRF token rides in htmx's
 * header.
 */
static HtmxDiv *
attach_bar(
	const gchar *room_id,
	const gchar *thread
){
	HtmxDiv *bar = htmx_div_new();
	HtmxForm *form = htmx_form_new();
	HtmxInput *file = htmx_input_new(HTMX_INPUT_FILE);
	HtmxInput *caption = htmx_input_new(HTMX_INPUT_TEXT);
	HtmxButton *send = htmx_button_new_with_label("Send file");
	HtmxDiv *notice = htmx_div_new();

	dress(bar, "attach-bar", NULL);
	htmx_element_set_id(HTMX_ELEMENT(form), "upload");
	dress(form, "upload", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/upload");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-encoding", "multipart/form-data");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#upload-notice");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	adopt(form, htmx_input_new_hidden("room", room_id));
	if (thread != NULL)
		adopt(form, htmx_input_new_hidden("thread", thread));
	htmx_input_set_name(file, "file");
	htmx_element_set_attribute(HTMX_ELEMENT(file), "aria-label", "File to send");
	htmx_element_set_attribute(HTMX_ELEMENT(file), "required", "required");
	adopt(form, file);
	htmx_input_set_name(caption, "caption");
	htmx_element_set_attribute(HTMX_ELEMENT(caption), "placeholder", "Caption (optional)");
	htmx_element_set_attribute(HTMX_ELEMENT(caption), "aria-label", "Caption");
	htmx_element_set_attribute(HTMX_ELEMENT(caption), "maxlength", "4096");
	adopt(form, caption);
	htmx_button_set_button_type(send, HTMX_BUTTON_SUBMIT);
	adopt(form, send);
	adopt(bar, form);
	if (thread == NULL)
	{
		g_autofree gchar *href = url_with("/", "room", room_id);
		g_autofree gchar *poll = url_with("/poll/new", "room", room_id);

		adopt(bar, pane_link(href, poll, "header-link", "New poll"));
	}
	htmx_element_set_id(HTMX_ELEMENT(notice), "upload-notice");
	dress(notice, "upload-notice", NULL);
	adopt(bar, notice);
	return bar;
}

/*
 * lattice_web_render_chat:
 *
 * The chat pane for @room_id: header, timeline, typing line, composer.
 * Without a room, an empty pane that says what to do.
 */
gchar *
lattice_web_render_chat(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
){
	HtmxMain *chat;
	LatticeRoomListItem *room;
	g_autofree gchar *at = NULL;

	chat = htmx_main_new();
	htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
	dress(chat, "chat", NULL);
	room = (room_id != NULL && self->rooms != NULL) ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
	if (room == NULL || lattice_app_get_timeline(self->app, room_id) == NULL)
	{
		adopt(chat, dress(htmx_p_new(), "placeholder", "Choose a room on the left."));
		return finish(chat);
	}
	htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-room", room_id);
	if (thread != NULL)
		htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-thread", thread);
	/* opened at a message (a search result, a pin): the script scrolls to it */
	if (self->focus_event != NULL)
	{
		at = g_steal_pointer(&self->focus_event);
		htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-focus", at);
	}

	/* the header: name, topic, encryption; Threads, or the way back */
	{
		HtmxHeader *header = htmx_header_new();
		const gchar *topic = lattice_room_list_item_get_topic(room);
		g_autofree gchar *href = url_with("/", "room", room_id);

		dress(header, "chat-header", NULL);
		if (thread != NULL)
		{
			g_autofree gchar *back = url_with("/chat", "room", room_id);
			g_autofree gchar *title = g_strdup_printf("Thread in %s", lattice_room_list_item_get_name(room));

			adopt(header, dress(htmx_h2_new(), NULL, title));
			adopt(header, pane_link(href, back, "header-link", "\xe2\x86\x90 Back to the room"));
		}
		else
		{
			g_autofree gchar *threads = url_with("/threads", "room", room_id);

			adopt(header, dress(htmx_h2_new(), NULL, lattice_room_list_item_get_name(room)));
			if ((lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
			{
				HtmxSpan *lock = span("encrypted", "\xf0\x9f\x94\x92");

				adopt(lock, span("encrypted-words", " end-to-end encrypted"));
				adopt(header, lock);
			}
			adopt(header, pane_link(href, threads, "header-link", "Threads"));
			{
				g_autofree gchar *info = url_with("/room/info", "room", room_id);
				g_autofree gchar *settings = url_with("/room-settings", "room", room_id);

				adopt(header, pane_link(href, info, "header-link", "Info"));
				if (lattice_ai_get_enabled(lattice_app_get_ai(self->app)))
				{
					g_autofree gchar *ai = url_with("/ai", "room", room_id);

					adopt(header, pane_link(href, ai, "header-link", "AI"));
				}
				adopt(header, pane_link(href, settings, "header-link", "Settings"));
			}
			if (topic != NULL && *topic != '\0')
				adopt(header, dress(htmx_p_new(), "topic", topic));
		}
		adopt(chat, header);
	}

	/* the timeline, the typing line, the composer */
	{
		g_autofree gchar *timeline = lattice_web_render_timeline(self, room_id, thread, at);
		g_autofree gchar *composer = lattice_web_render_composer(self, room_id, thread, draft, notice);
		g_autofree gchar *typing = lattice_app_get_typing_label(self->app, room_id);
		HtmxDiv *holder = htmx_div_new();

		/* already rendered by this file: the parts are our own markup */
		htmx_node_set_html_content(HTMX_NODE(holder), timeline);
		dress(holder, "chat-body", NULL);
		adopt(chat, holder);
		adopt(chat, dress(htmx_div_new(), "typing", typing != NULL ? typing : ""));
		holder = htmx_div_new();
		dress(holder, "chat-foot", NULL);
		htmx_node_set_html_content(HTMX_NODE(holder), composer);
		adopt(chat, holder);
		adopt(chat, attach_bar(room_id, thread));
	}
	return finish(chat);
}

/* ── room settings ───────────────────────────────────────────────────── */

static const gchar *
join_rule_label(
	LatticeJoinRule rule
){
	switch (rule)
	{
	case LATTICE_JOIN_RULE_PUBLIC: return "Anyone";
	case LATTICE_JOIN_RULE_INVITE: return "Invited people";
	case LATTICE_JOIN_RULE_KNOCK: return "Invited people; others may ask";
	case LATTICE_JOIN_RULE_RESTRICTED: return "Members of certain spaces";
	case LATTICE_JOIN_RULE_KNOCK_RESTRICTED: return "Members of certain spaces; others may ask";
	case LATTICE_JOIN_RULE_PRIVATE: return "Private";
	case LATTICE_JOIN_RULE_UNKNOWN:
	default: return "Unknown";
	}
}

static const gchar *
history_label(
	LatticeHistoryVisibility visibility
){
	switch (visibility)
	{
	case LATTICE_HISTORY_VISIBILITY_INVITED: return "Members, since they were invited";
	case LATTICE_HISTORY_VISIBILITY_JOINED: return "Members, since they joined";
	case LATTICE_HISTORY_VISIBILITY_WORLD_READABLE: return "Anyone";
	case LATTICE_HISTORY_VISIBILITY_SHARED:
	default: return "Members (all of it)";
	}
}

/* An enum value's nick (the value a form posts). */
static const gchar *
enum_nick(
	GType type,
	gint  value
){
	GEnumClass *klass = g_type_class_ref(type);
	GEnumValue *v = g_enum_get_value(klass, value);
	const gchar *nick = (v != NULL) ? v->value_nick : NULL;

	g_type_class_unref(klass);
	return nick;
}

/*
 * settings_form:
 *
 * One setting as a form that posts @field=value (and the room) to
 * @action and swaps #room-settings: @control is its input or select.
 */
static HtmxForm *
settings_form(
	const gchar *room_id,
	const gchar *action,
	const gchar *label,
	gpointer     control,
	gboolean     with_button
){
	HtmxForm *form = htmx_form_new();
	HtmxLabel *wrap = htmx_label_new();

	dress(form, "setting", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#room-settings");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	adopt(form, htmx_input_new_hidden("room", room_id));
	adopt(wrap, span("field-label", label));
	adopt(wrap, control);
	adopt(form, wrap);
	/* a select saves when it changes; text waits for Save */
	if (!with_button)
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-trigger", "change");
	if (with_button)
	{
		HtmxButton *save = htmx_button_new_with_label("Save");

		htmx_button_set_button_type(save, HTMX_BUTTON_SUBMIT);
		adopt(form, save);
	}
	return form;
}

/* A <select name="value"> of @type's values in @values, @current selected. */
static HtmxSelect *
enum_select(
	GType        type,
	const gint  *values,
	guint        n_values,
	gint         current,
	const gchar *(*label)(gint)
){
	HtmxSelect *select = htmx_select_new_with_name("value");
	guint i;

	for (i = 0; i < n_values; i++)
	{
		HtmxOption *option = htmx_option_new_with_value(enum_nick(type, values[i]), label(values[i]));

		if (values[i] == current)
			htmx_option_set_selected(option, TRUE);
		adopt(select, option);
	}
	return select;
}

static const gchar *
join_rule_label_int(
	gint value
){
	return join_rule_label((LatticeJoinRule)value);
}

static const gchar *
history_label_int(
	gint value
){
	return history_label((LatticeHistoryVisibility)value);
}

static const gchar *
level_label_int(
	gint value
){
	return lattice_room_notification_level_get_label((LatticeRoomNotificationLevel)value);
}

/* A read-only setting: its label and value. */
static HtmxP *
setting_line(
	const gchar *label,
	const gchar *value
){
	HtmxP *p = htmx_p_new();

	dress(p, "setting readonly", NULL);
	adopt(p, span("field-label", label));
	adopt(p, span("setting-value", value != NULL && *value != '\0' ? value : "\xe2\x80\x94"));
	return p;
}

/**
 * lattice_web_render_room_settings:
 * @self: the backend
 * @room_id: a room the account holds
 * @pane: %TRUE for the whole chat pane, %FALSE for #room-settings only
 * @notice: (nullable): a line saying what happened (saved, refused)
 *
 * The room's settings, as the library's #LatticeRoom has them: what the
 * account may change (lattice_room_can(), its power level) is a form,
 * the rest is shown.  Name and topic save with Save; the notification
 * level, who may join and who may read history save on change; turning
 * encryption on and leaving ask first (they cannot be undone here).
 * Restricted join rules need a list of spaces and stay read-only.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_room_settings(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           pane,
	const gchar       *notice
){
	HtmxDiv *part;
	LatticeRoom *room;
	g_autofree gchar *refresh = url_with("/room-settings", "room", room_id);
	g_autofree gchar *part_url = g_strdup_printf("%s&part=1", refresh);

	part = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(part), "room-settings");
	dress(part, "room-settings", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", part_url);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	room = lattice_app_get_room(self->app, room_id);
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));
	if (room == NULL)
		adopt(part, dress(htmx_p_new(), "placeholder", "This room's settings are not available."));
	else
	{
		HtmxSection *card = htmx_section_new();

		dress(card, "card", NULL);
		adopt(card, dress(htmx_h3_new(), NULL, "General"));
		/* name */
		if (lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_NAME))
		{
			HtmxInput *input = htmx_input_new(HTMX_INPUT_TEXT);

			htmx_input_set_name(input, "value");
			htmx_input_set_value(input, lattice_room_get_name(room) != NULL ? lattice_room_get_name(room) : "");
			htmx_element_set_attribute(HTMX_ELEMENT(input), "maxlength", "255");
			adopt(card, settings_form(room_id, "/room/name", "Name", input, TRUE));
		}
		else
			adopt(card, setting_line("Name", lattice_room_get_display_name(room)));
		/* topic */
		if (lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_TOPIC))
		{
			HtmxTextarea *text = htmx_textarea_new_with_name("value");

			htmx_textarea_set_rows(text, 3);
			htmx_element_set_attribute(HTMX_ELEMENT(text), "maxlength", "4096");
			if (lattice_room_get_topic(room) != NULL)
				htmx_node_set_text_content(HTMX_NODE(text), lattice_room_get_topic(room));
			adopt(card, settings_form(room_id, "/room/topic", "Topic", text, TRUE));
		}
		else
			adopt(card, setting_line("Topic", lattice_room_get_topic(room)));
		adopt(card, setting_line("Address", lattice_room_get_canonical_alias(room)));
		adopt(card, setting_line("Room id", room_id));
		/* notifications: the account's push rules */
		{
			LatticeNotificationSettings *ns = lattice_app_get_notification_settings(self->app);

			if (ns != NULL)
			{
				static const gint levels[] = { LATTICE_ROOM_NOTIFICATION_DEFAULT, LATTICE_ROOM_NOTIFICATION_ALL,
				                               LATTICE_ROOM_NOTIFICATION_MENTIONS, LATTICE_ROOM_NOTIFICATION_MUTE };
				HtmxSelect *select = enum_select(LATTICE_TYPE_ROOM_NOTIFICATION_LEVEL, levels, G_N_ELEMENTS(levels),
				                                 lattice_notification_settings_get_room_level(ns, room_id),
				                                 level_label_int);

				adopt(card, settings_form(room_id, "/room/notify", "Notifications", select, FALSE));
			}
		}
		adopt(part, card);

		/* security and privacy */
		card = htmx_section_new();
		dress(card, "card", NULL);
		adopt(card, dress(htmx_h3_new(), NULL, "Security & privacy"));
		if (lattice_room_get_encrypted(room))
			adopt(card, setting_line("Encryption", "On: messages are end-to-end encrypted (it cannot be turned off)"));
		else
		{
			adopt(card, setting_line("Encryption", "Off"));
			if (lattice_room_can(room, LATTICE_ROOM_PERMISSION_ENABLE_ENCRYPTION))
			{
				g_autofree gchar *vals = vals_json(room_id, NULL, NULL);
				HtmxButton *on = action_button("Turn on encryption", NULL, "/room/encrypt", vals, "#room-settings",
				                               NULL);

				htmx_element_set_attribute(HTMX_ELEMENT(on), "hx-confirm",
				                           "Turn on end-to-end encryption? It cannot be turned off again, and "
				                           "bridges or bots that cannot decrypt will stop working.");
				adopt(card, on);
			}
		}
		{
			LatticeJoinRule rule = lattice_room_get_join_rule(room);

			if (lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_JOIN_RULE) &&
			    (rule == LATTICE_JOIN_RULE_PUBLIC || rule == LATTICE_JOIN_RULE_INVITE ||
			     rule == LATTICE_JOIN_RULE_KNOCK))
			{
				static const gint rules[] = { LATTICE_JOIN_RULE_INVITE, LATTICE_JOIN_RULE_KNOCK,
				                              LATTICE_JOIN_RULE_PUBLIC };

				adopt(card, settings_form(room_id, "/room/join-rule", "Who can join",
				                          enum_select(LATTICE_TYPE_JOIN_RULE, rules, G_N_ELEMENTS(rules), rule,
				                                      join_rule_label_int), FALSE));
			}
			else
				adopt(card, setting_line("Who can join", join_rule_label(rule)));
		}
		{
			LatticeHistoryVisibility history = lattice_room_get_history_visibility(room);

			if (lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_HISTORY_VISIBILITY))
			{
				static const gint visibilities[] = { LATTICE_HISTORY_VISIBILITY_SHARED,
				                                     LATTICE_HISTORY_VISIBILITY_INVITED,
				                                     LATTICE_HISTORY_VISIBILITY_JOINED,
				                                     LATTICE_HISTORY_VISIBILITY_WORLD_READABLE };

				adopt(card, settings_form(room_id, "/room/history", "Who can read history",
				                          enum_select(LATTICE_TYPE_HISTORY_VISIBILITY, visibilities,
				                                      G_N_ELEMENTS(visibilities), history, history_label_int),
				                          FALSE));
			}
			else
				adopt(card, setting_line("Who can read history", history_label(history)));
		}
		adopt(part, card);

		/* members */
		{
			GListModel *members = lattice_room_get_members(room);
			guint n = (members != NULL) ? g_list_model_get_n_items(members) : 0;
			g_autofree gchar *heading = g_strdup_printf("Members (%u)", lattice_room_get_joined_member_count(room));
			HtmxUl *list = htmx_ul_new();
			guint i;

			card = htmx_section_new();
			dress(card, "card", NULL);
			adopt(card, dress(htmx_h3_new(), NULL, heading));
			dress(list, "members", NULL);
			for (i = 0; i < MIN(n, LATTICE_WEB_MAX_MEMBERS); i++)
			{
				g_autoptr(LatticeMember) member = g_list_model_get_item(members, i);
				HtmxLi *li = htmx_li_new();
				gint power = lattice_member_get_power_level(member);

				adopt(li, span("member-name", lattice_member_get_display_name(member)));
				adopt(li, dress(htmx_code_new(), "member-id", lattice_member_get_user_id(member)));
				if (power >= 100)
					adopt(li, span("dim", "admin"));
				else if (power >= 50)
					adopt(li, span("dim", "moderator"));
				/* who the unverified-session question is about */
				if (lattice_member_get_trust(member) == LATTICE_TRUST_LEVEL_VERIFIED)
					adopt(li, span("trust verified", "\xe2\x9c\x93 verified"));
				else if (lattice_member_get_trust(member) == LATTICE_TRUST_LEVEL_UNVERIFIED)
					adopt(li, span("trust warning", "\xe2\x9a\xa0 not verified"));
				else if (lattice_member_get_trust(member) == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
				{
					HtmxButton *accept = lattice_web_identity_button(self, room_id,
					                                                 lattice_member_get_user_id(member));

					adopt(li, span("trust warning", "\xe2\x9c\x97 identity changed"));
					if (accept != NULL)
						adopt(li, accept);
				}
				/* presence and status: plain text, escaped by the node */
				{
					g_autofree gchar *presence = lattice_presence_describe(lattice_member_get_presence(member),
					                                                       lattice_member_get_status_message(member));

					if (presence != NULL)
						adopt(li, span("dim member-presence", presence));
				}
				adopt(list, li);
			}
			if (n > LATTICE_WEB_MAX_MEMBERS)
			{
				g_autofree gchar *more = g_strdup_printf("and %u more", n - LATTICE_WEB_MAX_MEMBERS);

				adopt(list, dress(htmx_li_new(), "dim", more));
			}
			adopt(card, list);
			adopt(part, card);
		}

		/* leave */
		{
			g_autofree gchar *vals = vals_json(room_id, NULL, NULL);
			HtmxButton *leave = action_button("Leave room", "destructive", "/room/leave", vals, "#room-settings",
			                                  NULL);

			htmx_element_set_attribute(HTMX_ELEMENT(leave), "hx-confirm",
			                           "Leave this room? To come back you may need a new invitation.");
			adopt(part, leave);
		}
	}
	if (!pane)
		return finish(part);
	{
		HtmxMain *chat = htmx_main_new();
		HtmxHeader *header = htmx_header_new();
		HtmxDiv *body = htmx_div_new();
		g_autofree gchar *href = url_with("/", "room", room_id);
		g_autofree gchar *back = url_with("/chat", "room", room_id);
		LatticeRoomListItem *item = (self->rooms != NULL) ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
		g_autofree gchar *title = g_strdup_printf("Settings: %s",
		                                          item != NULL ? lattice_room_list_item_get_name(item) : room_id);

		htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
		dress(chat, "chat settings-page", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-room", room_id);
		dress(header, "chat-header", NULL);
		adopt(header, dress(htmx_h2_new(), NULL, title));
		adopt(header, pane_link(href, back, "header-link", "\xe2\x86\x90 Back to the room"));
		adopt(chat, header);
		dress(body, "chat-body", NULL);
		adopt(body, part);
		adopt(chat, body);
		return finish(chat);
	}
}

/* ── threads ─────────────────────────────────────────────────────────── */

/**
 * lattice_web_render_threads:
 * @self: the backend
 * @room_id: a room the account holds
 *
 * The room's threads in the chat pane's place, most recent activity
 * first (lattice_app_get_threads(), kept current by the library): the
 * root's sender and preview, the library's description (replies, the
 * latest), unread marks; each opens the thread.  The root preview
 * already starts with its sender.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_threads(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	HtmxMain *chat;
	HtmxHeader *header;
	HtmxDiv *body;
	HtmxUl *list;
	GListModel *threads;
	LatticeRoomListItem *room;
	g_autofree gchar *href = url_with("/", "room", room_id);
	g_autofree gchar *back = url_with("/chat", "room", room_id);
	g_autofree gchar *title = NULL;
	guint n;
	guint i;

	room = (self->rooms != NULL) ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
	chat = htmx_main_new();
	htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
	dress(chat, "chat threads-page", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(chat), "data-room", room_id);
	header = htmx_header_new();
	dress(header, "chat-header", NULL);
	title = g_strdup_printf("Threads in %s", room != NULL ? lattice_room_list_item_get_name(room) : room_id);
	adopt(header, dress(htmx_h2_new(), NULL, title));
	adopt(header, pane_link(href, back, "header-link", "\xe2\x86\x90 Back to the room"));
	adopt(chat, header);

	body = htmx_div_new();
	dress(body, "chat-body", NULL);
	list = htmx_ul_new();
	dress(list, "thread-list", NULL);
	lattice_app_refresh_threads(self->app, room_id);
	threads = lattice_app_get_threads(self->app, room_id);
	n = (threads != NULL) ? g_list_model_get_n_items(threads) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);
		g_autofree gchar *url = thread_url(room_id, lattice_thread_get_root_id(thread));
		g_autofree gchar *describe = lattice_thread_describe(thread);
		HtmxLi *li = htmx_li_new();
		HtmxA *link = pane_link(href, url, "thread-open", NULL);
		const gchar *preview = lattice_thread_get_root_preview(thread);

		dress(li, lattice_thread_get_unread_count(thread) > 0 ? "thread unread" : "thread", NULL);
		/* the library's preview already names the root's sender */
		adopt(link, span("thread-preview", preview != NULL ? preview : lattice_thread_get_root_sender(thread)));
		adopt(link, span("thread-describe dim", describe));
		adopt(li, link);
		adopt(list, li);
	}
	if (n == 0)
		adopt(list, dress(htmx_li_new(), "empty", "No threads in this room yet."));
	adopt(body, list);
	adopt(chat, body);
	return finish(chat);
}

/* ── Security & Privacy ──────────────────────────────────────────────── */

/* hx-vals {"action": @action} or {"device": @device}, escaped by json-glib. */
static gchar *
vals_one(
	const gchar *key,
	const gchar *value
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, key);
	json_builder_add_string_value(builder, value);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

/* A button that POSTs {"action": @action, "n": @n} to /verification: a
 * step of the verification it was drawn for, not of one that came since. */
static HtmxButton *
verify_button(
	guint        n,
	const gchar *label,
	const gchar *cls,
	const gchar *action
){
	g_autofree gchar *which = g_strdup_printf("%u", n);
	g_autofree gchar *vals = lattice_web_vals("action", action, "n", which, NULL);

	return action_button(label, cls, "/verification", vals, "#security", NULL);
}

/*
 * verification_card:
 *
 * The verification the pane follows: the library's title and status
 * line, the seven emoji with their names while they are to be compared,
 * and the buttons the state allows (the same steps as the terminal's
 * overlay).  QR codes need a camera or a second screen and stay with
 * the desktop and terminal apps.
 */
static HtmxSection *
verification_card(
	LatticeVerificationSession *v,
	guint                       n
){
	HtmxSection *card;
	HtmxDiv *actions;
	LatticeVerificationState state;
	g_autofree gchar *status = NULL;

	card = htmx_section_new();
	dress(card, "card verification", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(card), "aria-live", "polite");
	adopt(card, dress(htmx_h3_new(), NULL, lattice_verification_session_get_title(v)));
	status = lattice_verification_session_dup_status_text(v);
	adopt(card, dress(htmx_p_new(), "verify-status", status));
	state = lattice_verification_session_get_state(v);

	/* the emoji, each with its name */
	if (state == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED)
	{
		g_auto(GStrv) emoji = lattice_verification_session_get_emoji(v);
		g_auto(GStrv) names = lattice_verification_session_get_emoji_names(v);
		HtmxUl *list = htmx_ul_new();
		guint i;

		dress(list, "sas-emoji", NULL);
		for (i = 0; emoji != NULL && emoji[i] != NULL; i++)
		{
			HtmxLi *li = htmx_li_new();

			adopt(li, span("sas-glyph", emoji[i]));
			adopt(li, span("sas-name", names != NULL && i < g_strv_length(names) ? names[i] : ""));
			adopt(list, li);
		}
		adopt(card, list);
	}

	actions = htmx_div_new();
	dress(actions, "verify-actions", NULL);
	if (state == LATTICE_VERIFICATION_STATE_REQUESTED && lattice_verification_session_get_incoming(v))
		adopt(actions, verify_button(n, "Accept", "suggested", "accept"));
	else if (state == LATTICE_VERIFICATION_STATE_READY)
		adopt(actions, verify_button(n, "Compare emoji", "suggested", "sas"));
	else if (state == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED)
	{
		adopt(actions, verify_button(n, "They match", "suggested", "match"));
		adopt(actions, verify_button(n, "They don't match", "destructive", "mismatch"));
	}
	if (lattice_verification_session_is_finished(v))
		adopt(actions, verify_button(n, "Close", NULL, "close"));
	else
		adopt(actions, verify_button(n, state == LATTICE_VERIFICATION_STATE_REQUESTED &&
		                             lattice_verification_session_get_incoming(v) ? "Decline" : "Cancel",
		                             NULL, "cancel"));
	adopt(card, actions);
	return card;
}

/*
 * lattice_web_render_verify_ask:
 *
 * The popup of a waiting verification request, over whatever is open:
 * "Show request" opens Security & Privacy with it at the top, "Not now"
 * puts the popup away and leaves the request where it was.  Without one,
 * the empty place that fills itself on the "security" event.
 */
gchar *
lattice_web_render_verify_ask(
	LatticeWebBackend *self
){
	HtmxDiv *place = htmx_div_new();

	htmx_element_set_id(HTMX_ELEMENT(place), "verify-ask");
	htmx_element_set_attribute(HTMX_ELEMENT(place), "hx-get", "/verify/ask");
	htmx_element_set_attribute(HTMX_ELEMENT(place), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(place), "hx-swap", "outerHTML");
	if (lattice_web_verification_waits(self) && self->verify_seen != self->verify_n)
	{
		HtmxDiv *box = htmx_div_new();
		HtmxDiv *actions = htmx_div_new();
		g_autofree gchar *status = lattice_verification_session_dup_status_text(self->verify);
		g_autofree gchar *n = g_strdup_printf("%u", self->verify_n);
		g_autofree gchar *vals = lattice_web_vals("n", n, NULL);

		dress(box, "verify-ask", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(box), "role", "alert");
		adopt(box, dress(htmx_p_new(), "verify-ask-title", lattice_verification_session_get_title(self->verify)));
		adopt(box, dress(htmx_p_new(), "verify-ask-text", status));
		dress(actions, "verify-actions", NULL);
		adopt(actions, pane_link("/", "/security", "verify-ask-open", "Show request"));
		adopt(actions, action_button("Not now", "quiet", "/verify/later", vals, "#verify-ask", NULL));
		adopt(box, actions);
		adopt(place, box);
	}
	return finish(place);
}

/* One of our sessions: its name, id, trust, and Verify when it needs it. */
static HtmxLi *
session_row(
	LatticeDevice *device
){
	HtmxLi *li;
	g_autofree gchar *label = lattice_device_dup_label(device);
	gboolean verified = lattice_device_get_verified(device);

	li = htmx_li_new();
	dress(li, "session", NULL);
	adopt(li, span(verified ? "trust verified" : "trust unverified", verified ? "\xe2\x9c\x93" : "\xe2\x9a\xa0"));
	adopt(li, span("session-name", label));
	adopt(li, dress(htmx_code_new(), "session-id", lattice_device_get_device_id(device)));
	if (lattice_device_get_is_current(device))
		adopt(li, span("dim", "this session"));
	else if (lattice_device_get_blocked(device))
		adopt(li, span("error", "blocked"));
	else if (!verified && lattice_device_get_has_keys(device))
	{
		g_autofree gchar *vals = vals_one("device", lattice_device_get_device_id(device));

		adopt(li, action_button("Verify", NULL, "/verify", vals, "#security", NULL));
	}
	else if (!verified)
		adopt(li, span("dim", "not verified"));
	return li;
}



/* Whether the device asks for the user before lattice opens. */
static HtmxSection *
device_card(
	LatticeWebBackend *self
){
	const gchar *method = lattice_ios_key_get_method(self->device_key);
	gboolean asks = lattice_ios_key_get_asks(self->device_key);
	HtmxSection *card = htmx_section_new();
	g_autofree gchar *heading = g_strdup_printf("Unlock with %s", method);
	g_autofree gchar *text = asks
		? g_strdup_printf("On: lattice asks for your %s when it opens and when you come back to it.", method)
		: g_strdup("Off: lattice opens without asking. Its key is in this device's Keychain.");
	g_autofree gchar *vals = vals_json("", NULL, asks ? "off" : "on");

	dress(card, "card", NULL);
	adopt(card, dress(htmx_h3_new(), NULL, heading));
	adopt(card, dress(htmx_p_new(), "dim", text));
	adopt(card, action_button(self->device_busy ? "Waiting for you\xe2\x80\xa6" : asks ? "Turn off" : "Turn on",
	                          "act", "/device/ask", vals, "#security", NULL));
	return card;
}

/**
 * lattice_web_render_security:
 * @self: the backend
 * @pane: %TRUE for the whole chat pane (with its heading), %FALSE for
 *   the refreshable part only
 *
 * Security & Privacy: the library's summary, this session's
 * fingerprint, a verification in progress (an incoming request, or one
 * of our sessions being verified), and our sessions with Verify.  What
 * shows or asks for a secret (recovery key, passphrase, reset) is not
 * here: those stay in the desktop and terminal apps, where the key is
 * shown once and wiped.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_security(
	LatticeWebBackend *self,
	gboolean           pane
){
	HtmxDiv *part;
	LatticeSecurityCenter *security;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *html = NULL;

	part = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(part), "security");
	dress(part, "security", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", "/security?part=1");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");

	/* a verification in progress comes first: it is what somebody came for */
	if (self->verify != NULL && lattice_app_get_security(self->app) != NULL)
		adopt(part, verification_card(self->verify, self->verify_n));

	if (self->device_key != NULL &&
	    lattice_account_manager_get_system_key_opens(lattice_app_get_accounts(self->app)))
		adopt(part, device_card(self));

	security = lattice_app_get_security(self->app);
	if (security == NULL)
		adopt(part, dress(htmx_p_new(), "placeholder", "Sign in to use end-to-end encryption."));
	else
	{
		/* the summary and this session */
		summary = lattice_security_center_dup_summary(security);
		adopt(part, dress(htmx_p_new(), lattice_security_center_needs_verification(security) ||
		                              lattice_security_center_needs_setup(security) ? "summary warning" : "summary",
		                  summary));
		if (lattice_security_center_get_fingerprint(security) != NULL)
		{
			HtmxP *p = htmx_p_new();

			adopt(p, span("field-label", "This session's fingerprint "));
			adopt(p, dress(htmx_code_new(), "fingerprint", lattice_security_center_get_fingerprint(security)));
			adopt(part, p);
		}
		if (lattice_security_center_needs_setup(security) || lattice_security_center_needs_verification(security))
			adopt(part, dress(htmx_p_new(), "dim",
			                  "Recovery (setting it up, entering the key) is done in the desktop or terminal app: "
			                  "a recovery key is never shown in a browser."));
		/* the message keys are backed up, but nothing else can open them */
		if (lattice_security_center_get_backup_key_storage(security) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED)
			adopt(part, dress(htmx_p_new(), "warning",
			                  "The key of your key backup is only on this session, not in your secret storage: if you "
			                  "lose this session, the backup cannot be opened. Store it from the desktop or terminal "
			                  "app (Security & Privacy); it asks for your recovery key."));
		if (lattice_security_center_get_recovery_warning(security) != NULL)
			adopt(part, dress(htmx_p_new(), "warning", lattice_security_center_get_recovery_warning(security)));

		/* our sessions */
		{
			HtmxSection *sessions = htmx_section_new();
			HtmxUl *list = htmx_ul_new();
			GListModel *devices = lattice_security_center_get_devices(security, NULL);
			guint n = devices != NULL ? g_list_model_get_n_items(devices) : 0;
			g_autofree gchar *heading = g_strdup_printf("Sessions (%u)", n);
			guint i;

			dress(sessions, "card", NULL);
			adopt(sessions, dress(htmx_h3_new(), NULL, heading));
			dress(list, "sessions", NULL);
			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, i);

				adopt(list, session_row(device));
			}
			adopt(sessions, list);
			adopt(part, sessions);
		}
	}
	if (!pane)
		return finish(part);

	/* the whole pane: it takes the chat pane's place */
	{
		HtmxMain *chat = htmx_main_new();
		HtmxHeader *header = htmx_header_new();
		HtmxDiv *body = htmx_div_new();

		htmx_element_set_id(HTMX_ELEMENT(chat), "chat");
		dress(chat, "chat security-page", NULL);
		dress(header, "chat-header", NULL);
		adopt(header, lattice_web_account_back());
		adopt(header, dress(htmx_h2_new(), NULL, "Security & Privacy"));
		adopt(chat, header);
		dress(body, "chat-body", NULL);
		adopt(body, part);
		adopt(chat, body);
		return finish(chat);
	}
}

/* ── the gates: token, app lock, passphrase, sign-in ─────────────────── */

/* A labelled field. */
static HtmxLabel *
field(
	const gchar    *label,
	HtmxInputType   type,
	const gchar    *name,
	const gchar    *value,
	const gchar    *autocomplete
){
	HtmxLabel *wrap;
	HtmxInput *input;

	wrap = htmx_label_new();
	adopt(wrap, span("field-label", label));
	input = htmx_input_new(type);
	htmx_input_set_name(input, name);
	if (value != NULL)
		htmx_input_set_value(input, value);
	htmx_input_set_required(input, TRUE);
	if (autocomplete != NULL)
		htmx_element_set_attribute(HTMX_ELEMENT(input), "autocomplete", autocomplete);
	/* names and addresses: a phone's keyboard must not correct them */
	htmx_element_set_attribute(HTMX_ELEMENT(input), "autocapitalize", "none");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "autocorrect", "off");
	htmx_element_set_attribute(HTMX_ELEMENT(input), "spellcheck", "false");
	if (g_strcmp0(autocomplete, "url") == 0)
		htmx_element_set_attribute(HTMX_ELEMENT(input), "inputmode", "url");
	adopt(wrap, input);
	return wrap;
}

/* The gates' picture: the logo's three cells over a faint lattice.  Our own
 * constant markup; lattice.css colours and moves it. */
static const gchar gate_art[] =
	"<svg class=\"gate-field\" width=\"100%\" height=\"100%\"><defs>"
	"<pattern id=\"cells\" width=\"93\" height=\"53.7\" patternUnits=\"userSpaceOnUse\">"
	"<path d=\"M15.5 26.85 31 0H62L77.5 26.85 62 53.7H31ZM0 26.85H15.5M77.5 26.85H93\"/></pattern></defs>"
	"<rect width=\"100%\" height=\"100%\" fill=\"url(#cells)\"/></svg>"
	"<svg class=\"gate-logo\" viewBox=\"84 36 88 184\"><defs>"
	"<linearGradient id=\"glow\" gradientUnits=\"userSpaceOnUse\" x1=\"0\" y1=\"48\" x2=\"0\" y2=\"208\">"
	"<stop class=\"glow-1\" offset=\"0\"/><stop class=\"glow-2\" offset=\"0.5\"/><stop class=\"glow-3\" offset=\"1\"/>"
	"</linearGradient></defs>"
	"<path pathLength=\"1\" stroke=\"url(#glow)\" d=\"M112 48H143L158 74 143 101H112L97 74Z\"/>"
	"<path pathLength=\"1\" stroke=\"url(#glow)\" d=\"M112 101H143L158 128 143 154H112L97 128Z\"/>"
	"<path pathLength=\"1\" stroke=\"url(#glow)\" d=\"M112 154H143L158 181 143 208H112L97 181Z\"/>"
	"<g fill=\"url(#glow)\">"
	"<circle cx=\"112\" cy=\"48\" r=\"5\"/><circle cx=\"143\" cy=\"48\" r=\"5\"/>"
	"<circle cx=\"97\" cy=\"74\" r=\"5\"/><circle cx=\"158\" cy=\"74\" r=\"5\"/>"
	"<circle cx=\"112\" cy=\"101\" r=\"5\"/><circle cx=\"143\" cy=\"101\" r=\"5\"/>"
	"<circle cx=\"97\" cy=\"128\" r=\"5\"/><circle cx=\"158\" cy=\"128\" r=\"5\"/>"
	"<circle cx=\"112\" cy=\"154\" r=\"5\"/><circle cx=\"143\" cy=\"154\" r=\"5\"/>"
	"<circle cx=\"97\" cy=\"181\" r=\"5\"/><circle cx=\"158\" cy=\"181\" r=\"5\"/>"
	"<circle cx=\"112\" cy=\"208\" r=\"5\"/><circle cx=\"143\" cy=\"208\" r=\"5\"/></g></svg>";

/* A <section class="gate"> card with a title and a lead paragraph. */
static HtmxSection *
gate_card(
	const gchar *title,
	const gchar *lead
){
	HtmxSection *card;

	card = htmx_section_new();
	htmx_element_set_id(HTMX_ELEMENT(card), "gate");
	dress(card, "gate", NULL);
	{
		HtmxDiv *art = htmx_div_new();

		dress(art, "gate-art", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(art), "aria-hidden", "true");
		htmx_node_set_html_content(HTMX_NODE(art), gate_art);
		adopt(card, art);
	}
	adopt(card, dress(htmx_h1_new(), NULL, title));
	if (lead != NULL)
		adopt(card, dress(htmx_p_new(), NULL, lead));
	return card;
}

/* A plain POST form (works without script) to @action. */
static HtmxForm *
gate_form(
	const gchar *action,
	const gchar *csrf
){
	HtmxForm *form;

	/* not htmx_form_new_with_action(): at 728baca it leaks the lowered
	 * method string (LeakSanitizer); to be fixed upstream */
	form = htmx_form_new();
	htmx_element_set_attribute(HTMX_ELEMENT(form), "action", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "method", "post");
	if (csrf != NULL)
		adopt(form, csrf_field(csrf));
	return form;
}

/* The document shell around @content (the builder's one job). */
static gchar *
page_shell(
	const gchar *title,
	const gchar *csrf,
	const gchar *gate,
	const gchar *content
){
	g_autoptr(HtmxBuilder) builder = htmx_builder_new();

	htmx_builder_doctype(builder);
	htmx_builder_begin(builder, "html");
	htmx_builder_attr(builder, "lang", "en");
	htmx_builder_begin(builder, "head");
	htmx_builder_begin_void(builder, "meta");
	htmx_builder_attr(builder, "charset", "utf-8");
	htmx_builder_end_void(builder);
	htmx_builder_begin_void(builder, "meta");
	htmx_builder_attr(builder, "name", "viewport");
	htmx_builder_attr(builder, "content", "width=device-width, initial-scale=1");
	htmx_builder_end_void(builder);
	htmx_builder_begin_void(builder, "meta");
	htmx_builder_attr(builder, "name", "htmx-config");
	htmx_builder_attr(builder, "content", htmx_config);
	htmx_builder_end_void(builder);
	htmx_builder_begin(builder, "title");
	htmx_builder_text(builder, title);
	htmx_builder_end(builder);
	htmx_builder_begin_void(builder, "link");
	htmx_builder_attr(builder, "rel", "stylesheet");
	htmx_builder_attr(builder, "href", "/static/lattice.css");
	htmx_builder_end_void(builder);
	htmx_builder_begin_void(builder, "link");
	htmx_builder_id(builder, "theme-css");
	htmx_builder_attr(builder, "rel", "stylesheet");
	htmx_builder_attr(builder, "href", "/theme.css");
	htmx_builder_end_void(builder);
	/* same-origin files only: the CSP allows no inline script */
	htmx_builder_begin(builder, "script");
	htmx_builder_attr(builder, "src", "/static/htmx.min.js");
	htmx_builder_attr(builder, "defer", "defer");
	htmx_builder_end(builder);
	htmx_builder_begin(builder, "script");
	htmx_builder_attr(builder, "src", "/static/lattice.js");
	htmx_builder_attr(builder, "defer", "defer");
	htmx_builder_end(builder);
	htmx_builder_end(builder); /* head */
	htmx_builder_begin(builder, "body");
	/* which gate this page is (lattice_web_gate_state()), or none: the
	 * script reloads when the server says another */
	if (gate != NULL)
		htmx_builder_attr(builder, "data-gate", gate);
	if (csrf != NULL)
	{
		g_autofree gchar *headers = NULL;
		g_autoptr(JsonBuilder) json = json_builder_new();
		g_autoptr(JsonGenerator) generator = json_generator_new();
		g_autoptr(JsonNode) root = NULL;

		/* htmx sends the CSRF token as a header on every request */
		json_builder_begin_object(json);
		json_builder_set_member_name(json, "X-CSRF-Token");
		json_builder_add_string_value(json, csrf);
		json_builder_end_object(json);
		root = json_builder_get_root(json);
		json_generator_set_root(generator, root);
		headers = json_generator_to_data(generator, NULL);
		htmx_builder_attr(builder, "hx-headers", headers);
	}
	htmx_builder_raw_html(builder, content);
	htmx_builder_end(builder); /* body */
	htmx_builder_end(builder); /* html */
	return htmx_builder_render(builder);
}

/* ── sign in with a QR code ──────────────────────────────────────────── */

/*
 * qr_card:
 *
 * The sign-in gate while a QR sign-in runs: the library's status line,
 * then what the state needs: the code to scan, the two digits to type,
 * the code to approve in the other device's browser; a failure keeps
 * its reason; Cancel (or Back) always.
 */
static HtmxSection *
qr_card(
	LatticeWebBackend *self,
	const gchar       *csrf
){
	HtmxSection *card;
	LatticeQrLogin *qr = self->signin_qr;
	LatticeQrLoginState state = lattice_qr_login_get_state(qr);
	const gchar *status = lattice_qr_login_get_status_text(qr);
	HtmxForm *cancel;
	HtmxButton *stop;

	card = gate_card("Sign in with a QR code", NULL);
	if (status != NULL)
		adopt(card, dress(htmx_p_new(), state == LATTICE_QR_LOGIN_STATE_FAILED ? "error" : NULL, status));
	if (self->signin_error != NULL)
		adopt(card, dress(htmx_p_new(), "error", self->signin_error));
	if (state == LATTICE_QR_LOGIN_STATE_SHOWING)
	{
		guint width = 0;
		g_autoptr(GBytes) modules = lattice_qr_login_get_qr_modules(qr, &width);
		gchar *svg = lattice_qr_login_render_svg(modules, width);

		if (svg != NULL)
		{
			HtmxDiv *holder = htmx_div_new();

			dress(holder, "qr-holder", NULL);
			/* the library's markup: numbers only */
			htmx_node_set_html_content(HTMX_NODE(holder), svg);
			adopt(card, holder);
			lattice_secret_free(svg);
		}
		adopt(card, dress(htmx_p_new(), "dim",
		                  "On a device that is signed in (Element, lattice), choose \"Link new device\" and "
		                  "scan this code."));
	}
	else if (state == LATTICE_QR_LOGIN_STATE_CONFIRM_CODE)
	{
		HtmxForm *form = gate_form("/signin/qr/code", csrf);
		HtmxButton *go = htmx_button_new_with_label("Confirm");
		HtmxLabel *wrap = field("The two digits the other device shows", HTMX_INPUT_TEXT, "code", NULL, "off");

		adopt(form, wrap);
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
	}
	else if (state == LATTICE_QR_LOGIN_STATE_WAITING && lattice_qr_login_get_user_code(qr) != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("Approve this device on the other one; it shows the code %s.",
		                                         lattice_qr_login_get_user_code(qr));

		adopt(card, dress(htmx_p_new(), NULL, line));
	}
	cancel = gate_form("/signin/qr/cancel", csrf);
	stop = htmx_button_new_with_label(state == LATTICE_QR_LOGIN_STATE_FAILED ? "Back" : "Cancel");
	htmx_button_set_button_type(stop, HTMX_BUTTON_SUBMIT);
	adopt(cancel, stop);
	adopt(card, cancel);
	return card;
}

/*
 * lattice_web_render_token_page:
 *
 * The page a browser without a session sees: where the access token is
 * and a field to paste it into.  It never shows or holds the token.
 */
gchar *
lattice_web_render_token_page(
	const gchar *error
){
	HtmxSection *card;
	HtmxForm *form;
	HtmxButton *go;
	g_autofree gchar *content = NULL;

	card = gate_card("lattice",
	                 "This lattice runs in a terminal. Open the link it printed there, or paste the access token "
	                 "it printed (it changes at every start).");
	if (error != NULL)
		adopt(card, dress(htmx_p_new(), "error", error));
	form = gate_form("/login", NULL);
	adopt(form, field("Access token", HTMX_INPUT_PASSWORD, "token", NULL, "off"));
	go = htmx_button_new_with_label("Continue");
	htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
	adopt(form, go);
	adopt(card, form);
	content = finish(card);
	return page_shell("lattice", NULL, NULL, content);
}

/**
 * lattice_web_gate_state:
 * @self: the backend
 *
 * What the gate shows, as a short name: "open" when there is none.  It is
 * another one exactly when the gate's card is (another question, a wrong
 * PIN, the next step of a sign-in), so a page being typed into is only
 * loaded again for that, never because a room changed behind the lock.
 *
 * Returns: (transfer full): the name
 */
gchar *
lattice_web_gate_state(
	LatticeWebBackend *self
){
	g_autofree gchar *card = NULL;

	if (!lattice_web_needs_gate(self))
		return g_strdup("open");
	card = lattice_web_render_gate(self, NULL);
	return g_compute_checksum_for_string(G_CHECKSUM_SHA256, card, -1);
}

/*
 * lattice_web_needs_gate:
 *
 * Whether the page shows a gate instead of the rooms: the app lock is
 * locked, the library asks for the start-up passphrase, or (outside the
 * demo) no account is signed in.
 */
gboolean
lattice_web_needs_gate(
	LatticeWebBackend *self
){
	LatticeAppLock *lock;
	LatticeAccount *account;

	lock = lattice_app_get_app_lock(self->app);
	if (lock != NULL && lattice_app_lock_get_locked(lock))
		return TRUE;
	if (self->pass_task != NULL)
		return TRUE;
	if (lattice_app_get_demo(self->app))
		return FALSE;
	account = lattice_app_get_active_account(self->app);
	return account == NULL || !lattice_account_get_signed_in(account);
}

/* The device's key opens the store, so the gate can ask for it. */
static gboolean
device_opens(
	LatticeWebBackend *self
){
	return self->device_key != NULL &&
	       lattice_account_manager_get_system_key_opens(lattice_app_get_accounts(self->app));
}

/* "Unlock with Face ID". */
static HtmxForm *
device_form(
	LatticeWebBackend *self,
	const gchar       *csrf
){
	HtmxForm *form = gate_form("/device/unlock", csrf);
	g_autofree gchar *label = g_strdup_printf("Unlock with %s", lattice_ios_key_get_method(self->device_key));
	HtmxButton *go = htmx_button_new_with_label(self->unlock_busy ? "Checking\xe2\x80\xa6" : label);

	htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
	adopt(form, go);
	return form;
}

/*
 * lattice_web_render_gate:
 *
 * The gate's card: the app lock, the passphrase prompt, or sign-in.
 * Rooms are never drawn behind it.
 */
gchar *
lattice_web_render_gate(
	LatticeWebBackend *self,
	const gchar       *csrf
){
	LatticeAppLock *lock;
	HtmxSection *card;
	HtmxDetails *more;
	HtmxForm *form;
	HtmxButton *go;

	lock = lattice_app_get_app_lock(self->app);
	if (lock != NULL && lattice_app_lock_get_locked(lock))
	{
		gboolean pin = lattice_app_lock_get_method(lock) != LATTICE_APP_LOCK_METHOD_PASSPHRASE;

		card = gate_card("lattice is locked", "Rooms stay hidden until it is unlocked.");
		if (self->unlock_error != NULL)
			adopt(card, dress(htmx_p_new(), "error", self->unlock_error));
		if (!pin && device_opens(self))
		{
			adopt(card, device_form(self, csrf));
			/* one lattice made up is no use to ask for */
			if (!lattice_account_manager_get_passphrase_known(lattice_app_get_accounts(self->app)))
				return finish(card);
		}
		form = gate_form("/unlock", csrf);
		adopt(form, field(pin ? "PIN" : "Passphrase", HTMX_INPUT_PASSWORD, "secret", NULL, "off"));
		go = htmx_button_new_with_label(self->unlock_busy ? "Checking\xe2\x80\xa6" : "Unlock");
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
		return finish(card);
	}
	if (self->pass_task != NULL)
	{
		/* what it is for, in the library's words: the store, a recovery key,
		 * the account's password */
		card = gate_card(self->pass_title != NULL ? self->pass_title : "Unlock lattice",
		                 self->pass_description != NULL && *self->pass_description != '\0' ? self->pass_description
		                 : self->pass_create ? "Choose a passphrase for lattice's secret store; it is asked at every start."
		                                     : "lattice's secrets are kept under a passphrase.");
		if (self->pass_error != NULL)
			adopt(card, dress(htmx_p_new(), "error", self->pass_error));
		if (!self->loaded && device_opens(self))
			adopt(card, device_form(self, csrf));
		form = gate_form("/passphrase", csrf);
		adopt(form, field("Passphrase", HTMX_INPUT_PASSWORD, "passphrase", NULL,
		                  self->pass_create ? "new-password" : "current-password"));
		if (self->pass_create)
			adopt(form, field("Again", HTMX_INPUT_PASSWORD, "passphrase2", NULL, "new-password"));
		go = htmx_button_new_with_label("Unlock");
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
		return finish(card);
	}

	/* the device's key: being asked, refused, or gone */
	if (self->device_key != NULL && !self->loaded)
		return finish(gate_card("lattice", "Opening\xe2\x80\xa6"));
	if (self->locked_out == LATTICE_WEB_LOCKED_OUT_CLOSED)
	{
		card = gate_card("lattice is locked", "Rooms stay hidden until it is unlocked.");
		adopt(card, device_form(self, csrf));
		return finish(card);
	}
	if (self->locked_out == LATTICE_WEB_LOCKED_OUT_LOST)
	{
		card = gate_card("Sign in again",
		                 "This device no longer has the key to lattice's data; a restored or new device never "
		                 "gets it. After you sign in, your recovery key or another device brings back your "
		                 "encrypted messages.");
		form = gate_form("/device/start-over", csrf);
		go = htmx_button_new_with_label("Sign in again");
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
		return finish(card);
	}

	/* sign in with a password (the other methods: GTK or the terminal) */
	card = gate_card("Sign in to Matrix", self->loaded ? NULL : "Loading stored accounts\xe2\x80\xa6");
	if (self->signin_error != NULL)
		adopt(card, dress(htmx_p_new(), "error", self->signin_error));
	if (self->signin_qr != NULL)
	{
		g_object_unref(card);
		return finish(qr_card(self, csrf));
	}
	if (self->signin_busy)
	{
		/* SSO or OIDC: the address to open, and a way out */
		if (self->signin_uri != NULL)
		{
			HtmxA *open = htmx_a_new_with_href(self->signin_uri);
			HtmxForm *cancel = gate_form("/signin/cancel", csrf);
			HtmxButton *stop = htmx_button_new_with_label("Cancel");

			adopt(card, dress(htmx_p_new(), NULL,
			                  "Sign in with your account provider in a new tab; lattice waits here until it "
			                  "comes back."));
			htmx_a_set_target(open, "_blank");
			htmx_a_set_rel(open, "noopener noreferrer");
			dress(open, "button-link", self->signin_oidc ? "Continue with your account provider"
			                                             : "Continue with single sign-on");
			adopt(card, open);
			if (!lattice_net_address_is_loopback(self->listen))
				adopt(card, dress(htmx_p_new(), "dim",
				                  "The provider sends you back to 127.0.0.1 on the computer lattice runs on: "
				                  "this works only from a browser on that computer."));
			htmx_button_set_button_type(stop, HTMX_BUTTON_SUBMIT);
			adopt(cancel, stop);
			adopt(card, cancel);
		}
		else
			adopt(card, dress(htmx_p_new(), NULL, "Signing in\xe2\x80\xa6"));
		return finish(card);
	}
	form = gate_form("/signin", csrf);
	adopt(form, field("Homeserver", HTMX_INPUT_TEXT, "server",
	                  self->signin_server != NULL ? self->signin_server : "matrix.org", "url"));
	adopt(form, field("User", HTMX_INPUT_TEXT, "user", self->signin_user, "username"));
	adopt(form, field("Password", HTMX_INPUT_PASSWORD, "password", NULL, "current-password"));
	go = htmx_button_new_with_label("Sign in");
	htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
	adopt(form, go);
	adopt(card, form);

	/* other ways: single sign-on and OIDC, once the server is known */
	more = htmx_details_new();
	dress(more, "gate-more", NULL);
	adopt(more, dress(htmx_summary_new(), NULL, "Other ways to sign in"));
	if (self->signin_hs != NULL &&
	    (lattice_homeserver_supports_sso(self->signin_hs) || lattice_homeserver_supports_oidc(self->signin_hs) ||
	     lattice_homeserver_supports_qr_login(self->signin_hs)))
	{
		g_autofree gchar *where = g_strdup_printf("%s offers:", lattice_homeserver_get_server_name(self->signin_hs));

		htmx_element_set_attribute(HTMX_ELEMENT(more), "open", "open");
		adopt(more, dress(htmx_p_new(), "dim", where));
		if (lattice_homeserver_supports_oidc(self->signin_hs))
		{
			HtmxForm *oidc = gate_form("/signin/sso", csrf);
			HtmxButton *b = htmx_button_new_with_label("Continue with your account provider");

			adopt(oidc, htmx_input_new_hidden("method", "oidc"));
			htmx_button_set_button_type(b, HTMX_BUTTON_SUBMIT);
			adopt(oidc, b);
			adopt(more, oidc);
		}
		if (lattice_homeserver_supports_qr_login(self->signin_hs))
		{
			HtmxForm *qr = gate_form("/signin/qr", csrf);
			HtmxButton *b = htmx_button_new_with_label("Sign in with a QR code");

			htmx_button_set_button_type(b, HTMX_BUTTON_SUBMIT);
			adopt(qr, b);
			adopt(more, qr);
		}
		if (lattice_homeserver_supports_sso(self->signin_hs))
		{
			GListModel *idps = lattice_homeserver_get_identity_providers(self->signin_hs);
			guint n = (idps != NULL) ? g_list_model_get_n_items(idps) : 0;
			guint i;

			for (i = 0; i < MAX(n, 1); i++)
			{
				g_autoptr(LatticeIdentityProvider) p = (n > 0) ? g_list_model_get_item(idps, i) : NULL;
				g_autofree gchar *label = g_strdup_printf("Continue with %s",
				                                          p != NULL ? lattice_identity_provider_get_name(p)
				                                                    : "single sign-on");
				HtmxForm *sso = gate_form("/signin/sso", csrf);
				HtmxButton *b = htmx_button_new_with_label(label);

				adopt(sso, htmx_input_new_hidden("idp", p != NULL ? lattice_identity_provider_get_id(p) : ""));
				htmx_button_set_button_type(b, HTMX_BUTTON_SUBMIT);
				adopt(sso, b);
				adopt(more, sso);
			}
		}
	}
	else
	{
		HtmxForm *options = gate_form("/signin/options", csrf);
		HtmxButton *find = htmx_button_new_with_label("Find sign-in options");

		adopt(options, field("Homeserver", HTMX_INPUT_TEXT, "server",
		                     self->signin_server != NULL ? self->signin_server : "matrix.org", "url"));
		htmx_button_set_button_type(find, HTMX_BUTTON_SUBMIT);
		adopt(options, find);
		adopt(more, options);
	}
	adopt(card, more);
	return finish(card);
}

/* A tab of the bar at the bottom of a narrow page: a drawing of ours and
 * its name.  lattice.css marks the one that is open. */
static HtmxA *
tab(
	const gchar *cls,
	const gchar *url,
	const gchar *label,
	const gchar *icon
){
	g_autofree gchar *classes = g_strdup_printf("tab %s", cls);
	g_autofree gchar *svg = g_strdup_printf("<svg viewBox=\"0 0 24 24\" aria-hidden=\"true\">%s</svg>", icon);
	/* the rooms are on the page already: the script shows them */
	HtmxA *link = url != NULL ? pane_link("/", url, classes, NULL) : htmx_a_new_with_href("/");
	HtmxSpan *art = span("tab-icon", NULL);

	if (url == NULL)
		dress(link, classes, NULL);
	htmx_node_set_html_content(HTMX_NODE(art), svg);
	adopt(link, art);
	adopt(link, span("tab-name", label));
	return link;
}

/*
 * lattice_web_render_page:
 *
 * The whole page: the gate, or the sidebar and the chat pane for
 * @room_id (the first room when %NULL).  @pane ("dashboard", "query",
 * "ai"; anything else is the room) puts that pane in the chat pane's
 * place, so it can be opened by its own address.
 */
gchar *
lattice_web_render_page(
	LatticeWebBackend *self,
	const gchar       *csrf,
	const gchar       *room_id,
	const gchar       *pane
){
	HtmxDiv *app;
	HtmxAside *side;
	g_autofree gchar *content = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *state = NULL;
	/* a narrow page shows one of the two: the list, unless the address
	 * names a room or a pane (lattice.css, "a phone") */
	gboolean chat_open = room_id != NULL || pane != NULL;

	state = lattice_web_gate_state(self);
	if (lattice_web_needs_gate(self))
	{
		g_autofree gchar *gate = lattice_web_render_gate(self, csrf);

		return page_shell("lattice", csrf, state, gate);
	}
	/* the first room, not a smart folder */
	if (room_id == NULL && self->rooms != NULL)
	{
		guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));
		guint i;

		for (i = 0; i < n && first == NULL; i++)
		{
			g_autoptr(LatticeRoomListItem) top = g_list_model_get_item(G_LIST_MODEL(self->rooms), i);

			if (lattice_room_list_item_get_smart_folder_id(top) == NULL)
				first = g_strdup(lattice_room_list_item_get_room_id(top));
		}
		room_id = first;
	}
	if (room_id != NULL)
		lattice_app_open_room(self->app, room_id);

	app = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(app), "app");
	dress(app, chat_open ? "app chat-open" : "app", NULL);
	side = htmx_aside_new();
	dress(side, "sidebar", NULL);
	adopt(side, dress(htmx_h1_new(), "brand", "lattice"));
	/* Dashboard, Query, and quick search over every room */
	{
		HtmxNav *nav = htmx_nav_new();
		HtmxInput *search = htmx_input_new(HTMX_INPUT_SEARCH);
		HtmxDiv *results = htmx_div_new();

		dress(nav, "side-nav", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(nav), "aria-label", "Panes");
		adopt(nav, pane_link("/", "/dashboard", "header-link", "Dashboard"));
		adopt(nav, pane_link("/", "/query", "header-link", "Query"));
		adopt(nav, pane_link("/?pane=account", "/account", "header-link", "Account"));
		adopt(side, nav);
		htmx_input_set_name(search, "q");
		htmx_element_set_id(HTMX_ELEMENT(search), "quick-search");
		dress(search, "quick-search", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(search), "placeholder", "Search messages");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "aria-label", "Search messages");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "maxlength", "512");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "autocomplete", "off");
		/* debounced: a pause in typing asks once; the server cancels the older one */
		htmx_element_set_attribute(HTMX_ELEMENT(search), "hx-get", "/query/quick");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "hx-trigger", "input changed delay:300ms, search");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "hx-target", "#quick-results");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "hx-swap", "outerHTML");
		htmx_element_set_attribute(HTMX_ELEMENT(search), "hx-sync", "this:replace");
		adopt(side, search);
		htmx_element_set_id(HTMX_ELEMENT(results), "quick-results");
		dress(results, "quick-results", NULL);
		adopt(side, results);
	}
	{
		g_autofree gchar *rooms = lattice_web_render_rooms(self, room_id, FALSE);
		HtmxDiv *holder = htmx_div_new();

		/* our own markup, rendered above */
		htmx_node_set_html_content(HTMX_NODE(holder), rooms);
		dress(holder, "rooms-holder", NULL);
		adopt(side, holder);
	}
	/* not in the iOS app: it has no terminal to copy the next link from */
#if !(defined(__APPLE__) && TARGET_OS_IPHONE)
	{
		HtmxForm *out = gate_form("/logout", csrf);
		HtmxButton *bye = htmx_button_new_with_label("Close this browser session");

		htmx_button_set_button_type(bye, HTMX_BUTTON_SUBMIT);
		dress(bye, "linkish", NULL);
		adopt(out, bye);
		dress(out, "logout", NULL);
		adopt(side, out);
	}
#endif
	adopt(app, side);
	{
		g_autofree gchar *chat = NULL;
		HtmxDiv *holder = htmx_div_new();
		HtmxA *back = htmx_a_new_with_href("/");

		/* shown on a narrow page only; a plain link without the script */
		htmx_element_set_id(HTMX_ELEMENT(back), "to-rooms");
		dress(back, "to-rooms", "\xe2\x80\xb9");
		htmx_element_set_attribute(HTMX_ELEMENT(back), "aria-label", "Back to the rooms");

		if (g_strcmp0(pane, "dashboard") == 0)
			chat = lattice_web_render_dashboard(self, NULL, TRUE, NULL);
		else if (g_strcmp0(pane, "query") == 0)
			chat = lattice_web_render_query(self, TRUE, NULL);
		else if (g_strcmp0(pane, "account") == 0)
			chat = lattice_web_render_account(self, NULL);
		else if (g_strcmp0(pane, "ai") == 0)
			chat = lattice_web_render_ai(self, TRUE);
		else
			chat = lattice_web_render_chat(self, room_id, NULL, NULL, NULL);
		htmx_node_set_html_content(HTMX_NODE(holder), chat);
		dress(holder, "chat-holder", NULL);
		adopt(app, back);
		adopt(app, holder);
	}
	/* a narrow page has these instead of the links over the rooms */
	{
		HtmxNav *bar = htmx_nav_new();

		dress(bar, "tabs", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(bar), "aria-label", "Sections");
		adopt(bar, tab("tab-chats", NULL, "Chats",
		               "<path d=\"M12 4c-5 0-9 3.2-9 7.3 0 2.4 1.4 4.5 3.5 5.8L6 21l4-2.5c.7.1 1.3.1 2 .1 "
		               "5 0 9-3.2 9-7.3S17 4 12 4Z\"/>"));
		adopt(bar, tab("tab-dashboard", "/dashboard", "Dashboard",
		               "<rect x=\"4\" y=\"4\" width=\"7\" height=\"9\" rx=\"2\"/><rect x=\"13\" y=\"4\" width=\"7\" "
		               "height=\"5\" rx=\"2\"/><rect x=\"4\" y=\"15\" width=\"7\" height=\"5\" rx=\"2\"/>"
		               "<rect x=\"13\" y=\"11\" width=\"7\" height=\"9\" rx=\"2\"/>"));
		adopt(bar, tab("tab-query", "/query", "Query",
		               "<circle cx=\"11\" cy=\"11\" r=\"6.5\"/><path d=\"m16 16 4.5 4.5\"/>"));
		{
			HtmxA *me = pane_link("/?pane=account", "/account", "tab tab-account", NULL);

			adopt(me, lattice_web_account_face(self));
			adopt(me, span("tab-name", "Account"));
			adopt(bar, me);
		}
		adopt(app, bar);
	}
	{
		g_autofree gchar *ask = lattice_web_render_verify_ask(self);
		HtmxDiv *holder = htmx_div_new();

		htmx_node_set_html_content(HTMX_NODE(holder), ask);
		adopt(app, holder);
	}
	content = finish(app);
	return page_shell("lattice", csrf, state, content);
}
