/* lattice-widget-matrix.c - widgets over what lattice already knows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Widget types drawn from the models lattice keeps in memory (the room
 * list, timelines, room state) and, for files, the search engine:
 *
 *   matrix.inbox         rooms with unread messages, mentions first
 *   matrix.mentions      rooms where someone mentioned you
 *   matrix.invites       invitations waiting for an answer
 *   matrix.stats         rooms, direct chats, unread, mentions, invites,
 *                        encrypted rooms, at a glance
 *   matrix.calls         rooms with a call going on
 *   matrix.files         recent files (in a room: that room's)
 *   matrix.polls         a room's polls (the history loaded so far)
 *   matrix.room-widgets  a room's own m.widget links (Jitsi, Etherpad, ...)
 *
 * Nothing here talks to the homeserver.  The lists are live: the provider
 * watches the room list and says its types changed
 * (lattice_widget_provider_invalidate(), at most once a second), so a
 * visible widget redraws when a message arrives, without a timer.
 *
 * Room widgets are a room's state, written by any member with the power
 * to: their names are cleaned like any text, and their URLs are filled
 * (lattice_widget_expand_matrix_url()) and kept only when they come out
 * as https; opening one is always confirmed by the frontend.  They are
 * never embedded.
 */

#include "lattice.h"
#include "widget/lattice-widget-private.h"
#include "core/lattice-app-groups-private.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"

#include <string.h>

/* the soonest the provider tells widgets again that rooms changed */
#define INVALIDATE_DELAY_MS (1000)

/* rows a list widget shows at most */
#define LIST_MAX (50)

#define LATTICE_TYPE_WIDGET_MATRIX_PROVIDER (lattice_widget_matrix_provider_get_type())
G_DECLARE_FINAL_TYPE(LatticeWidgetMatrixProvider, lattice_widget_matrix_provider, LATTICE, WIDGET_MATRIX_PROVIDER,
                     GObject)

struct _LatticeWidgetMatrixProvider
{
	GObject               parent_instance;
	LatticeApp           *app;          /* weak */
	LatticeRoomListModel *rooms;        /* ref, the list watched now */
	gulong                rooms_changed;
	gulong                app_rooms_changed;
	guint                 invalidate_id;
};

static void provider_iface_init(LatticeWidgetProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeWidgetMatrixProvider, lattice_widget_matrix_provider, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_WIDGET_PROVIDER, provider_iface_init))

/* ── types ───────────────────────────────────────────────────────────── */

static LatticeWidgetType *
make_type(
	const gchar          *id,
	const gchar          *name,
	const gchar          *description,
	const gchar          *icon,
	LatticeWidgetContext  contexts,
	guint                 width,
	guint                 height,
	guint                 refresh
){
	LatticeWidgetType *type = lattice_widget_type_new(id, name, description, contexts, NULL);

	lattice_widget_type_set_icon(type, icon);
	lattice_widget_type_set_source(type, "Built in");
	lattice_widget_type_set_size(type, width, height);
	lattice_widget_type_set_refresh(type, refresh, LATTICE_WIDGET_MIN_REFRESH);
	return type;
}

static void
add_limit_field(
	LatticeWidgetType *type,
	guint              def
){
	g_autoptr(LatticeWidgetField) limit = lattice_widget_field_new("limit", LATTICE_WIDGET_FIELD_INT, "Rows", NULL);
	g_autofree gchar *text = g_strdup_printf("%u", def);

	lattice_widget_field_set_range(limit, 1, LIST_MAX);
	lattice_widget_field_set_default(limit, text, NULL);
	lattice_widget_type_add_field(type, limit);
}

static GPtrArray *
list_types(
	LatticeWidgetProvider *provider
){
	GPtrArray *types = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeWidgetType *t;

	(void)provider;
	/* live from the room list: no timer (0), refreshed when rooms change */
	t = make_type("matrix.inbox", "Unread rooms", "Rooms with unread messages, mentions first",
	              "mail-unread-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD, 2, 2, 0);
	add_limit_field(t, 10);
	g_ptr_array_add(types, t);
	t = make_type("matrix.mentions", "Mentions", "Rooms where someone mentioned you", "user-available-symbolic",
	              LATTICE_WIDGET_CONTEXT_DASHBOARD, 2, 1, 0);
	add_limit_field(t, 5);
	g_ptr_array_add(types, t);
	g_ptr_array_add(types, make_type("matrix.invites", "Invites", "Invitations waiting for an answer",
	                                 "mail-message-new-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD, 1, 1, 0));
	g_ptr_array_add(types, make_type("matrix.stats", "At a glance",
	                                 "Rooms, direct chats, unread, mentions, invites and encrypted rooms",
	                                 "view-list-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD, 1, 1, 0));
	g_ptr_array_add(types, make_type("matrix.calls", "Calls now", "Rooms with a call going on",
	                                 "call-start-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD, 1, 1, 0));
	/* files: a search, on a timer (and in a room, that room's) */
	t = make_type("matrix.files", "Recent files", "The newest files sent to your rooms (in a room's sidebar, that room)",
	              "folder-documents-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM, 2, 2,
	              300);
	add_limit_field(t, 10);
	g_ptr_array_add(types, t);
	g_ptr_array_add(types, make_type("matrix.polls", "Polls", "The room's polls, newest first",
	                                 "view-list-bullet-symbolic", LATTICE_WIDGET_CONTEXT_ROOM, 1, 2, 0));
	g_ptr_array_add(types, make_type("matrix.room-widgets", "Room widgets",
	                                 "The room's own widgets (m.widget): links to open, never embedded",
	                                 "view-grid-symbolic", LATTICE_WIDGET_CONTEXT_ROOM, 1, 1, 0));
	/* AI: never on a timer; it asks a model only when you press it */
	if (lattice_ai_is_supported())
		g_ptr_array_add(types, make_type("ai.catch_up", "What did I miss (AI)",
		                                 "The last AI digest of your unread rooms; asks again only when you say",
		                                 "starred-symbolic", LATTICE_WIDGET_CONTEXT_DASHBOARD, 2, 2, 0));
	return types;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

static guint
config_limit(
	LatticeWidgetInstance *instance,
	guint                  def
){
	guint64 value;

	if (!g_ascii_string_to_unsigned(lattice_widget_instance_get_config(instance, "limit") != NULL
	                                ? lattice_widget_instance_get_config(instance, "limit") : "", 10, 1, LIST_MAX,
	                                &value, NULL))
		return def;
	return (guint)value;
}

/* every room row, as a new array (refs) */
static GPtrArray *
room_items(
	LatticeWidgetMatrixProvider *self
){
	GPtrArray *items = g_ptr_array_new_with_free_func(g_object_unref);
	GListModel *rooms = self->app != NULL ? G_LIST_MODEL(lattice_app_get_rooms(self->app)) : NULL;
	guint n = rooms != NULL ? g_list_model_get_n_items(rooms) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		GObject *item = g_list_model_get_item(rooms, i);

		/* the list may hold group headers and smart folders too: rooms only */
		if (LATTICE_IS_ROOM_LIST_ITEM(item) &&
		    lattice_room_list_item_get_smart_folder_id(LATTICE_ROOM_LIST_ITEM(item)) == NULL)
			g_ptr_array_add(items, item);
		else
			g_object_unref(item);
	}
	return items;
}

/* most mentions, then most unread, then newest first */
static gint
compare_unread(
	gconstpointer a,
	gconstpointer b
){
	LatticeRoomListItem *ra = *(LatticeRoomListItem * const *)a;
	LatticeRoomListItem *rb = *(LatticeRoomListItem * const *)b;
	guint ha = lattice_room_list_item_get_highlight_count(ra);
	guint hb = lattice_room_list_item_get_highlight_count(rb);
	gint64 ta;
	gint64 tb;

	if (ha != hb)
		return ha > hb ? -1 : 1;
	ta = lattice_room_list_item_get_last_activity(ra);
	tb = lattice_room_list_item_get_last_activity(rb);
	return ta > tb ? -1 : ta < tb ? 1 : 0;
}

/* a room row as a widget row: name, last message, a badge, time, open */
static LatticeWidgetItem *
room_row(
	LatticeRoomListItem *room,
	const gchar         *badge
){
	LatticeWidgetItem *item = lattice_widget_item_new(lattice_room_list_item_get_name(room));
	g_autoptr(LatticeWidgetAction) action = lattice_widget_action_new_open_room(
		lattice_room_list_item_get_room_id(room), NULL);
	LatticeRoomFlags flags = lattice_room_list_item_get_flags(room);

	lattice_widget_item_set_subtitle(item, lattice_room_list_item_get_last_message(room));
	lattice_widget_item_set_badge(item, badge);
	lattice_widget_item_set_time(item, lattice_room_list_item_get_last_activity(room) / 1000);
	lattice_widget_item_set_icon(item, (flags & LATTICE_ROOM_FLAGS_DM) != 0 ? "avatar-default-symbolic"
	                                                                        : "system-users-symbolic");
	lattice_widget_item_set_action(item, action);
	return item;
}

static gchar *
count_text(
	guint n
){
	return n > 99 ? g_strdup("99+") : g_strdup_printf("%u", n);
}

/* ── the room list widgets ───────────────────────────────────────────── */

static LatticeWidgetData *
render_rooms(
	LatticeWidgetMatrixProvider *self,
	const gchar                 *type_id,
	LatticeWidgetInstance       *instance
){
	g_autoptr(GPtrArray) items = room_items(self);
	g_autoptr(GPtrArray) chosen = g_ptr_array_new();
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LIST);
	gboolean inbox = strcmp(type_id, "matrix.inbox") == 0;
	gboolean mentions = strcmp(type_id, "matrix.mentions") == 0;
	gboolean invites = strcmp(type_id, "matrix.invites") == 0;
	guint limit = config_limit(instance, inbox ? 10 : 5);
	guint i;

	for (i = 0; i < items->len; i++)
	{
		LatticeRoomListItem *room = g_ptr_array_index(items, i);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(room);

		if ((flags & LATTICE_ROOM_FLAGS_SPACE) != 0)
			continue;
		if (invites ? (flags & LATTICE_ROOM_FLAGS_INVITE) != 0
		    : mentions ? lattice_room_list_item_get_highlight_count(room) > 0 && (flags & LATTICE_ROOM_FLAGS_INVITE) == 0
		    : inbox ? lattice_room_list_item_get_unread_count(room) > 0 && (flags & LATTICE_ROOM_FLAGS_INVITE) == 0
		    : (flags & LATTICE_ROOM_FLAGS_CALL) != 0)
			g_ptr_array_add(chosen, room);
	}
	g_ptr_array_sort(chosen, compare_unread);
	for (i = 0; i < chosen->len && i < limit; i++)
	{
		LatticeRoomListItem *room = g_ptr_array_index(chosen, i);
		g_autofree gchar *badge = NULL;
		g_autoptr(LatticeWidgetItem) row = NULL;

		if (mentions)
			badge = count_text(lattice_room_list_item_get_highlight_count(room));
		else if (inbox)
			badge = count_text(lattice_room_list_item_get_unread_count(room));
		else if (invites)
			badge = g_strdup("invite");
		else
			badge = g_strdup("call");
		row = room_row(room, badge);
		if (inbox && lattice_room_list_item_get_highlight_count(room) > 0)
			lattice_widget_item_set_icon(row, "user-available-symbolic");
		lattice_widget_data_add_item(data, row);
	}
	if (chosen->len == 0)
		return lattice_widget_data_new_empty(inbox ? "All caught up" : mentions ? "No mentions"
		                                     : invites ? "No invitations" : "No calls right now");
	if (chosen->len > limit)
	{
		g_autofree gchar *footer = g_strdup_printf("%u more", chosen->len - limit);

		lattice_widget_data_set_footer(data, footer);
	}
	return g_steal_pointer(&data);
}

static LatticeWidgetData *
render_stats(
	LatticeWidgetMatrixProvider *self
){
	g_autoptr(GPtrArray) items = room_items(self);
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_KEY_VALUE);
	guint counts[6] = { 0, 0, 0, 0, 0, 0 };
	static const gchar * const names[6] = { "Rooms", "Direct chats", "Unread", "Mentions", "Invites", "Encrypted" };
	guint i;

	for (i = 0; i < items->len; i++)
	{
		LatticeRoomListItem *room = g_ptr_array_index(items, i);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(room);

		if ((flags & LATTICE_ROOM_FLAGS_SPACE) != 0)
			continue;
		if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
		{
			counts[4]++;
			continue;
		}
		counts[(flags & LATTICE_ROOM_FLAGS_DM) != 0 ? 1 : 0]++;
		if (lattice_room_list_item_get_unread_count(room) > 0)
			counts[2]++;
		if (lattice_room_list_item_get_highlight_count(room) > 0)
			counts[3]++;
		if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
			counts[5]++;
	}
	for (i = 0; i < G_N_ELEMENTS(names); i++)
	{
		g_autoptr(LatticeWidgetItem) row = lattice_widget_item_new(names[i]);
		g_autofree gchar *value = g_strdup_printf("%u", counts[i]);

		lattice_widget_item_set_value(row, value);
		lattice_widget_data_add_item(data, row);
	}
	return g_steal_pointer(&data);
}

/* ── polls ───────────────────────────────────────────────────────────── */

static LatticeWidgetData *
render_polls(
	LatticeWidgetMatrixProvider *self,
	LatticeWidgetInstance       *instance
){
	const gchar *room_id = lattice_widget_instance_get_room_id(instance);
	LatticeTimelineModel *timeline = self->app != NULL && room_id != NULL ? lattice_app_get_timeline(self->app,
	                                                                                                room_id) : NULL;
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LIST);
	guint n = timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(timeline)) : 0;
	guint i;

	/* newest first */
	for (i = n; i > 0 && lattice_widget_data_get_n_items(data) < LIST_MAX; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i - 1);
		LatticePoll *poll = LATTICE_IS_TIMELINE_ITEM(item) ? lattice_timeline_item_get_poll(item) : NULL;
		g_autoptr(LatticeWidgetItem) row = NULL;
		g_autoptr(LatticeWidgetAction) action = NULL;
		g_autofree gchar *subtitle = NULL;
		guint voters;

		if (poll == NULL)
			continue;
		voters = lattice_poll_get_n_voters(poll);
		row = lattice_widget_item_new(lattice_poll_get_question(poll));
		subtitle = g_strdup_printf("%s · %u %s", lattice_timeline_item_get_sender_name(item), voters,
		                           voters == 1 ? "vote" : "votes");
		lattice_widget_item_set_subtitle(row, subtitle);
		lattice_widget_item_set_badge(row, lattice_poll_get_ended(poll) ? "ended" : "open");
		lattice_widget_item_set_icon(row, "view-list-bullet-symbolic");
		lattice_widget_item_set_time(row, lattice_timeline_item_get_timestamp(item) / 1000);
		action = lattice_widget_action_new_open_event(room_id, lattice_timeline_item_get_event_id(item), NULL);
		lattice_widget_item_set_action(row, action);
		lattice_widget_data_add_item(data, row);
	}
	if (lattice_widget_data_get_n_items(data) == 0)
		return lattice_widget_data_new_empty("No polls in the history loaded so far");
	return g_steal_pointer(&data);
}

/* ── room widgets (m.widget state) ───────────────────────────────────── */

/* the widget's own `data` strings, plus the standard variables */
static GHashTable *
widget_values(
	JsonObject  *content,
	const gchar *room_id,
	const gchar *user_id,
	const gchar *display_name,
	const gchar *widget_id
){
	GHashTable *values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	JsonNode *node = json_object_get_member(content, "data");

	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *data = json_node_get_object(node);
		g_autoptr(GList) keys = json_object_get_members(data);
		GList *l;
		guint n = 0;

		for (l = keys; l != NULL && n < 32; l = l->next, n++)
		{
			JsonNode *v = json_object_get_member(data, l->data);

			if (JSON_NODE_HOLDS_VALUE(v) && json_node_get_value_type(v) == G_TYPE_STRING && strlen(l->data) <= 64)
				g_hash_table_replace(values, g_strdup(l->data), g_strdup(json_node_get_string(v)));
		}
	}
	/* the standard ones win over the room's own */
	g_hash_table_replace(values, g_strdup("matrix_room_id"), g_strdup(room_id));
	if (user_id != NULL)
		g_hash_table_replace(values, g_strdup("matrix_user_id"), g_strdup(user_id));
	if (display_name != NULL)
		g_hash_table_replace(values, g_strdup("matrix_display_name"), g_strdup(display_name));
	if (widget_id != NULL)
		g_hash_table_replace(values, g_strdup("matrix_widget_id"), g_strdup(widget_id));
	return values;
}

static const gchar *
json_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* one widget state event as a link row, or NULL when it is not usable */
static LatticeWidgetItem *
room_widget_row(
	MatrixEvent *event,
	const gchar *room_id,
	const gchar *user_id
){
	JsonObject *content = matrix_event_get_content(event);
	const gchar *url = content != NULL ? json_string(content, "url") : NULL;
	const gchar *name = content != NULL ? json_string(content, "name") : NULL;
	const gchar *type = content != NULL ? json_string(content, "type") : NULL;
	const gchar *widget_id = matrix_event_get_state_key(event);
	g_autoptr(GHashTable) values = NULL;
	g_autofree gchar *expanded = NULL;
	g_autoptr(LatticeWidgetAction) action = NULL;
	g_autoptr(GUri) uri = NULL;
	LatticeWidgetItem *row;

	/* removed widgets are empty content */
	if (url == NULL)
		return NULL;
	values = widget_values(content, room_id, user_id, NULL, widget_id);
	expanded = lattice_widget_expand_matrix_url(url, values, NULL);
	if (expanded == NULL)
		return NULL;
	action = lattice_widget_action_new_open_uri(expanded, NULL);
	if (action == NULL)
		return NULL;
	row = lattice_widget_item_new(name != NULL && name[0] != '\0' ? name : type != NULL ? type : "Widget");
	uri = g_uri_parse(expanded, G_URI_FLAGS_NONE, NULL);
	lattice_widget_item_set_subtitle(row, uri != NULL ? g_uri_get_host(uri) : NULL);
	lattice_widget_item_set_badge(row, type);
	lattice_widget_item_set_icon(row, "web-browser-symbolic");
	lattice_widget_item_set_action(row, action);
	return row;
}

/* The room's details came: once more, with them. */
static void
on_room_details(
	LatticeRoom *room,
	gpointer     instance
){
	if (!lattice_room_get_ready(room))
		return;
	g_signal_handlers_disconnect_by_func(room, on_room_details, instance);
	lattice_widget_instance_refresh(instance);
}

static LatticeWidgetData *
render_room_widgets(
	LatticeWidgetMatrixProvider *self,
	LatticeWidgetInstance       *instance
){
	static const gchar * const event_types[] = { "m.widget", "im.vector.modular.widgets", NULL };
	const gchar *room_id = lattice_widget_instance_get_room_id(instance);
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LINKS);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	LatticeAccount *account = NULL;
	MatrixClient *client = NULL;
	MatrixRoom *room = NULL;
	guint t;

	if (self->app != NULL && lattice_app_get_demo_source_internal(self->app) == NULL)
		account = lattice_app_get_active_account(self->app);
	if (account != NULL)
		client = lattice_account_get_client_internal(account);
	if (client != NULL && room_id != NULL)
		room = matrix_client_get_room(client, room_id);
	if (account != NULL && room_id != NULL && lattice_account_get_remote_internal(account) != NULL)
	{
		/* a client of the daemon: the same events, in the room's details */
		LatticeRoom *remote = lattice_account_get_room(account, room_id);
		JsonArray *list = remote != NULL ? lattice_ipc_get_array(lattice_room_get_details_internal(remote), "widgets") : NULL;

		if (remote != NULL && !lattice_room_get_ready(remote))
			g_signal_connect_object(remote, "changed", G_CALLBACK(on_room_details), instance, 0);
		for (t = 0; list != NULL && t < json_array_get_length(list); t++)
		{
			JsonNode *node = json_array_get_element(list, t);
			g_autoptr(MatrixEvent) event = JSON_NODE_HOLDS_VALUE(node)
				? matrix_event_new_from_string(json_node_get_string(node), room_id, NULL) : NULL;

			if (event != NULL)
				g_ptr_array_add(all, g_steal_pointer(&event));
		}
	}
	for (t = 0; room != NULL && event_types[t] != NULL; t++)
	{
		g_autoptr(GListModel) events = matrix_room_get_state_events(room, event_types[t]);
		guint n = events != NULL ? g_list_model_get_n_items(events) : 0;
		guint i;

		for (i = 0; i < n; i++)
			g_ptr_array_add(all, g_list_model_get_item(events, i));
	}
	for (t = 0; t < all->len && lattice_widget_data_get_n_items(data) < LIST_MAX; t++)
	{
		MatrixEvent *event = all->pdata[t];
		const gchar *key = matrix_event_get_state_key(event);
		g_autoptr(LatticeWidgetItem) row = NULL;

		/* the same widget under both types: the standard one wins */
		if (key == NULL || g_hash_table_contains(seen, key))
			continue;
		row = room_widget_row(event, room_id, lattice_account_get_user_id(account));
		if (row == NULL)
			continue;
		g_hash_table_add(seen, (gpointer)key);
		lattice_widget_data_add_item(data, row);
	}
	if (lattice_widget_data_get_n_items(data) == 0)
		return lattice_widget_data_new_empty("This room has no widgets of its own");
	return g_steal_pointer(&data);
}

/* ── files (a search) ────────────────────────────────────────────────── */

static const gchar *
kind_icon(
	const gchar *kind
){
	if (g_strcmp0(kind, "image") == 0)
		return "image-x-generic-symbolic";
	if (g_strcmp0(kind, "video") == 0)
		return "video-x-generic-symbolic";
	if (g_strcmp0(kind, "audio") == 0)
		return "audio-x-generic-symbolic";
	return "text-x-generic-symbolic";
}

static const gchar *
cell(
	LatticeQueryResult *result,
	guint               row,
	const gchar        *column
){
	gint c = lattice_query_result_find_column(result, column);

	return c >= 0 ? lattice_query_result_get_cell(result, row, (guint)c) : NULL;
}

static void
on_files_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	LatticeWidgetInstance *instance = g_task_get_task_data(task);
	g_autoptr(LatticeQueryResult) answer = NULL;
	g_autoptr(LatticeWidgetData) data = NULL;
	GError *error = NULL;
	guint n;
	guint r;

	answer = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (answer == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	n = lattice_query_result_get_n_rows(answer);
	if (n == 0)
	{
		g_task_return_pointer(task, lattice_widget_data_new_empty("No files yet"), g_object_unref);
		g_object_unref(task);
		return;
	}
	data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LIST);
	for (r = 0; r < n; r++)
	{
		g_autoptr(LatticeWidgetItem) row = lattice_widget_item_new(cell(answer, r, "filename"));
		g_autoptr(LatticeWidgetAction) action = NULL;
		g_autofree gchar *subtitle = NULL;
		const gchar *room_id = lattice_query_result_get_row_room_id(answer, r);
		const gchar *event_id = lattice_query_result_get_row_event_id(answer, r);
		gdouble ts = 0;
		gint ts_col = lattice_query_result_find_column(answer, "ts");

		/* in a room's sidebar the room is known: the sender alone */
		if (lattice_widget_instance_get_room_id(instance) != NULL)
			subtitle = g_strdup(cell(answer, r, "sender_name"));
		else
			subtitle = g_strdup_printf("%s · %s", cell(answer, r, "room"), cell(answer, r, "sender_name"));
		lattice_widget_item_set_subtitle(row, subtitle);
		lattice_widget_item_set_icon(row, kind_icon(cell(answer, r, "kind")));
		lattice_widget_item_set_badge(row, cell(answer, r, "kind"));
		if (ts_col >= 0 && lattice_query_result_get_number(answer, r, (guint)ts_col, &ts) && ts > 0)
			lattice_widget_item_set_time(row, (gint64)(ts > 1e11 ? ts / 1000.0 : ts));
		if (room_id != NULL && event_id != NULL)
			action = lattice_widget_action_new_open_event(room_id, event_id, NULL);
		lattice_widget_item_set_action(row, action);
		lattice_widget_data_add_item(data, row);
	}
	g_task_return_pointer(task, g_steal_pointer(&data), g_object_unref);
	g_object_unref(task);
}

static void
render_files(
	LatticeWidgetMatrixProvider *self,
	LatticeWidgetInstance       *instance,
	GTask                       *task
){
	const gchar *room_id = lattice_widget_instance_get_room_id(instance);
	g_autofree gchar *query = NULL;

	query = g_strdup_printf("attachments%s | sort ts DESC | limit %u"
	                        " | fields filename, kind, room, sender_name, ts, room_id, event_id",
	                        room_id != NULL ? " | filter room_id == here()" : "", config_limit(instance, 10));
	g_task_set_task_data(task, g_object_ref(instance), g_object_unref);
	lattice_query_engine_run_in_room_async(lattice_app_get_query_engine(self->app), query, room_id,
	                                       g_task_get_cancellable(task), on_files_done, task);
}

/* ── ai.catch_up: the last digest, kept by LatticeAi ─────────────────── */

/*
 * Rendering never calls a model: it shows the digest the last
 * `ai-catch-up` made (in memory, gone when the app lock closes), and a
 * row that runs `ai-catch-up` again -- through the command, so the
 * room switches and the remote-AI agreements apply as anywhere else.
 */
static LatticeWidgetData *
render_catch_up(
	LatticeWidgetMatrixProvider *self
){
	g_autoptr(LatticeWidgetData) data = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LIST);
	g_autoptr(LatticeWidgetItem) ask = lattice_widget_item_new("Catch up now");
	g_autoptr(LatticeWidgetAction) run = lattice_widget_action_new_run_command("ai-catch-up", NULL);
	g_autoptr(LatticeAiResult) digest = NULL;
	gint64 at = 0;

	lattice_widget_item_set_icon(ask, "view-refresh-symbolic");
	lattice_widget_item_set_action(ask, run);
	if (lattice_account_manager_get_content_locked_internal(lattice_app_get_accounts(self->app)))
	{
		lattice_widget_item_set_subtitle(ask, "lattice is locked");
		lattice_widget_data_add_item(data, ask);
		return g_steal_pointer(&data);
	}
	digest = lattice_ai_get_last_catch_up(lattice_app_get_ai(self->app), &at);
	lattice_widget_item_set_subtitle(ask, digest == NULL ? "Ask AI what happened in your unread rooms"
	                                                     : "Ask again");
	/* the "Catch up now" row carries when the digest below was made */
	if (digest != NULL)
		lattice_widget_item_set_time(ask, at / G_USEC_PER_SEC);
	lattice_widget_data_add_item(data, ask);
	if (digest != NULL)
	{
		g_auto(GStrv) lines = g_strsplit(lattice_ai_result_get_text(digest), "\n", -1);
		g_autofree gchar *footer = g_strdup_printf("via %s%s%s (%s)", lattice_ai_result_get_provider(digest),
		                                           lattice_ai_result_get_model(digest) != NULL ? " \xc2\xb7 " : "",
		                                           lattice_ai_result_get_model(digest) != NULL
		                                           ? lattice_ai_result_get_model(digest) : "",
		                                           lattice_ai_result_get_remote(digest) ? "remote" : "local");
		guint i;

		/* one row per line of the digest (blank lines dropped) */
		for (i = 0; lines[i] != NULL; i++)
		{
			g_autoptr(LatticeWidgetItem) line = NULL;

			if (*g_strstrip(lines[i]) == '\0')
				continue;
			line = lattice_widget_item_new(lines[i]);
			if (!lattice_widget_data_add_item(data, line))
				break;
		}
		lattice_widget_data_set_footer(data, footer);
	}
	return g_steal_pointer(&data);
}

static void
on_caught_up(
	LatticeAi *ai,
	gpointer   user_data
){
	(void)ai;
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(user_data), "ai.catch_up");
}

/* ── the provider ────────────────────────────────────────────────────── */

static void
render_async(
	LatticeWidgetProvider *provider,
	LatticeWidgetType     *type,
	LatticeWidgetInstance *instance,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
){
	LatticeWidgetMatrixProvider *self = LATTICE_WIDGET_MATRIX_PROVIDER(provider);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	const gchar *id = lattice_widget_type_get_id(type);
	LatticeWidgetData *data;

	if (self->app == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "lattice is shutting down");
		g_object_unref(task);
		return;
	}
	if (strcmp(id, "matrix.files") == 0)
	{
		render_files(self, instance, task);
		return;
	}
	if (strcmp(id, "matrix.stats") == 0)
		data = render_stats(self);
	else if (strcmp(id, "matrix.polls") == 0)
		data = render_polls(self, instance);
	else if (strcmp(id, "matrix.room-widgets") == 0)
		data = render_room_widgets(self, instance);
	else if (strcmp(id, "ai.catch_up") == 0)
		data = render_catch_up(self);
	else
		data = render_rooms(self, id, instance);
	g_task_return_pointer(task, data, g_object_unref);
	g_object_unref(task);
}

static LatticeWidgetData *
render_finish(
	LatticeWidgetProvider  *provider,
	GAsyncResult           *result,
	GError                **error
){
	(void)provider;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
provider_iface_init(
	LatticeWidgetProviderInterface *iface
){
	iface->list_types = list_types;
	iface->render_async = render_async;
	iface->render_finish = render_finish;
}

static gboolean
on_invalidate_timeout(
	gpointer data
){
	LatticeWidgetMatrixProvider *self = data;

	self->invalidate_id = 0;
	lattice_widget_provider_invalidate(LATTICE_WIDGET_PROVIDER(self), NULL);
	return G_SOURCE_REMOVE;
}

/* the room list changed: tell widgets, at most once a second */
static void
on_rooms_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWidgetMatrixProvider *self = user_data;

	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	if (self->invalidate_id == 0)
		self->invalidate_id = g_timeout_add(INVALIDATE_DELAY_MS, on_invalidate_timeout, self);
}

/* follows the app's room list (it is a new one after a sign-in or the demo) */
static void
watch_rooms(
	LatticeWidgetMatrixProvider *self
){
	LatticeRoomListModel *rooms = self->app != NULL ? lattice_app_get_rooms(self->app) : NULL;

	if (rooms == self->rooms)
		return;
	if (self->rooms != NULL)
		g_clear_signal_handler(&self->rooms_changed, self->rooms);
	g_clear_object(&self->rooms);
	if (rooms != NULL)
	{
		self->rooms = g_object_ref(rooms);
		self->rooms_changed = g_signal_connect(rooms, "items-changed", G_CALLBACK(on_rooms_items_changed), self);
	}
	on_rooms_items_changed(NULL, 0, 0, 0, self);
}

static void
on_app_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	watch_rooms(user_data);
}

static void
lattice_widget_matrix_provider_dispose(
	GObject *object
){
	LatticeWidgetMatrixProvider *self = LATTICE_WIDGET_MATRIX_PROVIDER(object);

	g_clear_handle_id(&self->invalidate_id, g_source_remove);
	if (self->rooms != NULL)
		g_clear_signal_handler(&self->rooms_changed, self->rooms);
	g_clear_object(&self->rooms);
	if (self->app != NULL)
	{
		g_clear_signal_handler(&self->app_rooms_changed, self->app);
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
		self->app = NULL;
	}
	G_OBJECT_CLASS(lattice_widget_matrix_provider_parent_class)->dispose(object);
}

static void
lattice_widget_matrix_provider_class_init(
	LatticeWidgetMatrixProviderClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_widget_matrix_provider_dispose;
}

static void
lattice_widget_matrix_provider_init(
	LatticeWidgetMatrixProvider *self
){
	(void)self;
}

LatticeWidgetProvider *
lattice_widget_matrix_provider_new_internal(
	LatticeApp *app
){
	LatticeWidgetMatrixProvider *self = g_object_new(LATTICE_TYPE_WIDGET_MATRIX_PROVIDER, NULL);

	self->app = app;
	g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	self->app_rooms_changed = g_signal_connect(app, "rooms-changed", G_CALLBACK(on_app_rooms_changed), self);
	watch_rooms(self);
	if (lattice_ai_is_supported())
		g_signal_connect_object(lattice_app_get_ai(app), "caught-up", G_CALLBACK(on_caught_up), self, 0);
	return LATTICE_WIDGET_PROVIDER(self);
}
