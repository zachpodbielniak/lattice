/* lattice-room-sidebar.c - what a room's info sidebar shows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The room info sidebar (GTK's end pane, the terminal's right column) is
 * drawn from this model, so both frontends show the same thing and make
 * the same decisions:
 *
 *   - the header: avatar, name, topic, and the badges ("Encrypted" or "Not
 *     encrypted", who can read the history, who can join);
 *   - the Favourite switch (the room's m.favourite group);
 *   - the entries, in sections, each with a label, an icon, a count where
 *     one helps (members, threads, pins, widgets), and whether it can be
 *     used now (Invite needs the power to invite, Leave a joined room,
 *     Copy link a room id);
 *   - the room's sidebar widgets (lattice_dashboard_get_room_widgets()).
 *
 * The pages that list things lattice has a widget for (Files, Polls) are
 * that widget, made for the room (lattice_room_sidebar_create_page_widget()),
 * so the frontends draw them with their widget code.
 *
 * Everything is read from models already in memory, and a burst of
 * changes (sync, the members, the pins) becomes one update on the next
 * idle.
 */

#include "lattice.h"

#include <string.h>

/* ── entries ─────────────────────────────────────────────────────────── */

struct _LatticeRoomSidebarEntry
{
	GObject                      parent_instance;
	LatticeRoomSidebarEntryKind  kind;
	gchar                       *label;
	gchar                       *icon;
	gchar                       *key;
	gint                         count;
	gboolean                     sensitive;
	gboolean                     destructive;
	guint                        section;
};

enum
{
	ENTRY_PROP_0,
	ENTRY_PROP_LABEL,
	ENTRY_PROP_COUNT,
	ENTRY_PROP_SENSITIVE,
	ENTRY_N_PROPS
};

static GParamSpec *entry_props[ENTRY_N_PROPS];

G_DEFINE_FINAL_TYPE(LatticeRoomSidebarEntry, lattice_room_sidebar_entry, G_TYPE_OBJECT)

static const GEnumValue kind_values[] = {
	{ LATTICE_ROOM_SIDEBAR_ENTRY_INVITE, "LATTICE_ROOM_SIDEBAR_ENTRY_INVITE", "invite" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE, "LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE", "people" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_THREADS, "LATTICE_ROOM_SIDEBAR_ENTRY_THREADS", "threads" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_PINNED, "LATTICE_ROOM_SIDEBAR_ENTRY_PINNED", "pinned" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_FILES, "LATTICE_ROOM_SIDEBAR_ENTRY_FILES", "files" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS, "LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS", "extensions" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH, "LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH", "search" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK, "LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK", "copy-link" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_POLLS, "LATTICE_ROOM_SIDEBAR_ENTRY_POLLS", "polls" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT, "LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT", "export" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS, "LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS", "settings" },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE, "LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE", "leave" },
	{ 0, NULL, NULL }
};

/**
 * lattice_room_sidebar_entry_kind_get_type:
 *
 * Returns: the #GType of #LatticeRoomSidebarEntryKind
 */
GType
lattice_room_sidebar_entry_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeRoomSidebarEntryKind"),
		                                              kind_values));
	return (GType)id;
}

/* the fixed part of every entry, in order: section, label, icon, key */
static const struct
{
	LatticeRoomSidebarEntryKind  kind;
	guint                        section;
	const gchar                 *label;
	const gchar                 *icon;
	const gchar                 *key;
	gboolean                     destructive;
} entry_specs[] = {
	{ LATTICE_ROOM_SIDEBAR_ENTRY_INVITE, 0, "Invite", "contact-new-symbolic", "i", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE, 1, "People", "system-users-symbolic", "p", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_THREADS, 1, "Threads", "mail-reply-all-symbolic", "t", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_PINNED, 1, "Pinned messages", "view-pin-symbolic", "P", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_FILES, 1, "Files", "folder-documents-symbolic", "f", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS, 1, "Extensions", "view-grid-symbolic", "x", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH, 2, "Search messages", "system-search-symbolic", "/", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK, 2, "Copy link", "edit-copy-symbolic", "y", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_POLLS, 2, "Polls", "view-list-bullet-symbolic", "o", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT, 2, "Export chat", "document-save-symbolic", "e", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS, 2, "Settings", "emblem-system-symbolic", "s", FALSE },
	{ LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE, 3, "Leave room", "system-log-out-symbolic", "L", TRUE },
};

static void
lattice_room_sidebar_entry_finalize(
	GObject *object
){
	LatticeRoomSidebarEntry *self = LATTICE_ROOM_SIDEBAR_ENTRY(object);

	g_free(self->label);
	g_free(self->icon);
	g_free(self->key);
	G_OBJECT_CLASS(lattice_room_sidebar_entry_parent_class)->finalize(object);
}

static void
lattice_room_sidebar_entry_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeRoomSidebarEntry *self = LATTICE_ROOM_SIDEBAR_ENTRY(object);

	switch (prop_id)
	{
	case ENTRY_PROP_LABEL:
		g_value_set_string(value, self->label);
		break;
	case ENTRY_PROP_COUNT:
		g_value_set_int(value, self->count);
		break;
	case ENTRY_PROP_SENSITIVE:
		g_value_set_boolean(value, self->sensitive);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_room_sidebar_entry_class_init(
	LatticeRoomSidebarEntryClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = lattice_room_sidebar_entry_finalize;
	object_class->get_property = lattice_room_sidebar_entry_get_property;

	/**
	 * LatticeRoomSidebarEntry:label:
	 *
	 * What the row says.
	 */
	entry_props[ENTRY_PROP_LABEL] = g_param_spec_string("label", NULL, NULL, NULL,
	                                                    G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRoomSidebarEntry:count:
	 *
	 * The number drawn at the row's end, or -1 for none.
	 */
	entry_props[ENTRY_PROP_COUNT] = g_param_spec_int("count", NULL, NULL, -1, G_MAXINT, -1,
	                                                 G_PARAM_READABLE | G_PARAM_STATIC_STRINGS |
	                                                 G_PARAM_EXPLICIT_NOTIFY);
	/**
	 * LatticeRoomSidebarEntry:sensitive:
	 *
	 * Whether the row can be used now.
	 */
	entry_props[ENTRY_PROP_SENSITIVE] = g_param_spec_boolean("sensitive", NULL, NULL, TRUE,
	                                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS |
	                                                         G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, ENTRY_N_PROPS, entry_props);
}

static void
lattice_room_sidebar_entry_init(
	LatticeRoomSidebarEntry *self
){
	self->count = -1;
	self->sensitive = TRUE;
}

static void
entry_set_count(
	LatticeRoomSidebarEntry *self,
	gint                     count
){
	if (self->count == count)
		return;
	self->count = count;
	g_object_notify_by_pspec(G_OBJECT(self), entry_props[ENTRY_PROP_COUNT]);
}

static void
entry_set_sensitive(
	LatticeRoomSidebarEntry *self,
	gboolean                 sensitive
){
	sensitive = sensitive != FALSE;
	if (self->sensitive == sensitive)
		return;
	self->sensitive = sensitive;
	g_object_notify_by_pspec(G_OBJECT(self), entry_props[ENTRY_PROP_SENSITIVE]);
}

/**
 * lattice_room_sidebar_entry_get_kind:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: what the row is
 */
LatticeRoomSidebarEntryKind
lattice_room_sidebar_entry_get_kind(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE);
	return self->kind;
}

/**
 * lattice_room_sidebar_entry_get_label:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: what the row says
 */
const gchar *
lattice_room_sidebar_entry_get_label(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), NULL);
	return self->label;
}

/**
 * lattice_room_sidebar_entry_get_icon:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: a symbolic icon name for the row
 */
const gchar *
lattice_room_sidebar_entry_get_icon(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), NULL);
	return self->icon;
}

/**
 * lattice_room_sidebar_entry_get_count:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: the number to draw at the row's end, or -1 for none
 */
gint
lattice_room_sidebar_entry_get_count(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), -1);
	return self->count;
}

/**
 * lattice_room_sidebar_entry_get_sensitive:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: whether the row can be used now
 */
gboolean
lattice_room_sidebar_entry_get_sensitive(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), FALSE);
	return self->sensitive;
}

/**
 * lattice_room_sidebar_entry_get_destructive:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: whether the row does something that cannot be undone (Leave):
 *   drawn in the destructive colour, and asked about first
 */
gboolean
lattice_room_sidebar_entry_get_destructive(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), FALSE);
	return self->destructive;
}

/**
 * lattice_room_sidebar_entry_get_section:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: the group the row belongs to (0 top, 3 bottom): frontends draw
 *   a separator between groups
 */
guint
lattice_room_sidebar_entry_get_section(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), 0);
	return self->section;
}

/**
 * lattice_room_sidebar_entry_get_key:
 * @self: a #LatticeRoomSidebarEntry
 *
 * Returns: the key that picks the row in the sidebar's normal state (the
 *   terminal shows it; GTK binds it while the sidebar has focus)
 */
const gchar *
lattice_room_sidebar_entry_get_key(
	LatticeRoomSidebarEntry *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR_ENTRY(self), NULL);
	return self->key;
}

/* ── the sidebar ─────────────────────────────────────────────────────── */

struct _LatticeRoomSidebar
{
	GObject                parent_instance;
	LatticeApp            *app;          /* ref */
	gchar                 *room_id;
	LatticeRoom           *room;         /* ref, nullable */
	LatticeRoomListModel  *rooms;        /* ref, nullable */
	LatticePinnedMessages *pinned;       /* ref */
	GListModel            *threads;      /* ref, nullable */
	GListModel            *widgets;      /* the dashboard's, ref */
	GListStore            *entries;      /* LatticeRoomSidebarEntry */
	gchar                 *name;
	gchar                 *topic;
	gchar                 *avatar;
	gchar                 *alias;
	gboolean               encrypted;
	gboolean               direct;
	gboolean               favourite;
	gboolean               can_set_topic;
	gchar                 *history_label;
	gchar                 *join_label;
	guint                  idle_id;
};

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeRoomSidebar, lattice_room_sidebar, G_TYPE_OBJECT)

static void refresh(LatticeRoomSidebar *self);

static gboolean
on_idle(
	gpointer data
){
	LatticeRoomSidebar *self = data;

	self->idle_id = 0;
	refresh(self);
	return G_SOURCE_REMOVE;
}

static void
refresh_soon(
	LatticeRoomSidebar *self
){
	if (self->idle_id == 0)
		self->idle_id = g_idle_add(on_idle, self);
}

static void
on_changed(
	gpointer user_data
){
	refresh_soon(user_data);
}

static void
on_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	refresh_soon(user_data);
}

/* @value into *@slot; whether it changed */
static gboolean
take_string(
	gchar       **slot,
	const gchar  *value
){
	if (g_strcmp0(*slot, value) == 0)
		return FALSE;
	g_free(*slot);
	*slot = g_strdup(value);
	return TRUE;
}

static const gchar *
history_label(
	LatticeHistoryVisibility visibility
){
	switch (visibility)
	{
	case LATTICE_HISTORY_VISIBILITY_WORLD_READABLE:
		return "Anyone can read the history";
	case LATTICE_HISTORY_VISIBILITY_SHARED:
		return "Members see all history";
	case LATTICE_HISTORY_VISIBILITY_INVITED:
		return "Members see history from their invite";
	case LATTICE_HISTORY_VISIBILITY_JOINED:
	default:
		return "New members don't see history";
	}
}

static const gchar *
join_label(
	LatticeJoinRule rule
){
	switch (rule)
	{
	case LATTICE_JOIN_RULE_PUBLIC:
		return "Public";
	case LATTICE_JOIN_RULE_KNOCK:
	case LATTICE_JOIN_RULE_KNOCK_RESTRICTED:
		return "Ask to join";
	case LATTICE_JOIN_RULE_RESTRICTED:
		return "Space members";
	case LATTICE_JOIN_RULE_INVITE:
	case LATTICE_JOIN_RULE_PRIVATE:
	case LATTICE_JOIN_RULE_UNKNOWN:
	default:
		return "Invite only";
	}
}

/*
 * refresh:
 *
 * Reads the room again: the header, the favourite, and each entry's
 * count and sensitivity.  Emits ::changed once.
 */
static void
refresh(
	LatticeRoomSidebar *self
){
	LatticeRoomListItem *item = self->rooms != NULL ? lattice_room_list_model_lookup(self->rooms, self->room_id)
	                                                : NULL;
	LatticeRoomFlags flags = item != NULL ? lattice_room_list_item_get_flags(item) : LATTICE_ROOM_FLAGS_NONE;
	gboolean joined = self->room != NULL && lattice_room_get_membership(self->room) == LATTICE_MEMBERSHIP_JOIN;
	g_autofree gchar *permalink = NULL;
	guint n;
	guint i;

	/* the header */
	if (self->room != NULL)
	{
		take_string(&self->name, lattice_room_get_display_name(self->room));
		take_string(&self->topic, lattice_room_get_topic(self->room));
		take_string(&self->avatar, lattice_room_get_avatar_mxc(self->room));
		take_string(&self->alias, lattice_room_get_canonical_alias(self->room));
		self->encrypted = lattice_room_get_encrypted(self->room);
		self->direct = lattice_room_get_is_direct(self->room);
		self->can_set_topic = lattice_room_can(self->room, LATTICE_ROOM_PERMISSION_SET_TOPIC);
		take_string(&self->history_label, history_label(lattice_room_get_history_visibility(self->room)));
		take_string(&self->join_label, join_label(lattice_room_get_join_rule(self->room)));
	}
	else if (item != NULL)
	{
		/* the demo has list rows, not LatticeRoom objects, for some rooms */
		take_string(&self->name, lattice_room_list_item_get_name(item));
		self->encrypted = (flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0;
		self->direct = (flags & LATTICE_ROOM_FLAGS_DM) != 0;
	}
	if (self->name == NULL)
		self->name = g_strdup(self->room_id);
	self->favourite = (flags & LATTICE_ROOM_FLAGS_FAVOURITE) != 0;

	/* the entries */
	permalink = lattice_room_sidebar_get_permalink(self);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->entries));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) e = g_list_model_get_item(G_LIST_MODEL(self->entries), i);

		switch (e->kind)
		{
		case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
			entry_set_sensitive(e, self->room != NULL && joined &&
			                       lattice_room_can(self->room, LATTICE_ROOM_PERMISSION_INVITE));
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
			entry_set_count(e, self->room != NULL ? (gint)lattice_room_get_joined_member_count(self->room) : -1);
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
			entry_set_count(e, self->threads != NULL ? (gint)g_list_model_get_n_items(self->threads) : -1);
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
			entry_set_count(e, (gint)lattice_pinned_messages_get_n_pinned(self->pinned));
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
			entry_set_count(e, self->widgets != NULL ? (gint)g_list_model_get_n_items(self->widgets) : -1);
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
			entry_set_sensitive(e, permalink != NULL);
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
			entry_set_sensitive(e, self->room != NULL && joined);
			break;
		case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
		case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
		case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		default:
			break;
		}
	}
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
lattice_room_sidebar_dispose(
	GObject *object
){
	LatticeRoomSidebar *self = LATTICE_ROOM_SIDEBAR(object);

	g_clear_handle_id(&self->idle_id, g_source_remove);
	if (self->room != NULL)
		g_signal_handlers_disconnect_by_data(self->room, self);
	if (self->rooms != NULL)
		g_signal_handlers_disconnect_by_data(self->rooms, self);
	if (self->pinned != NULL)
		g_signal_handlers_disconnect_by_data(self->pinned, self);
	if (self->threads != NULL)
		g_signal_handlers_disconnect_by_data(self->threads, self);
	if (self->widgets != NULL)
		g_signal_handlers_disconnect_by_data(self->widgets, self);
	g_clear_object(&self->room);
	g_clear_object(&self->rooms);
	g_clear_object(&self->pinned);
	g_clear_object(&self->threads);
	g_clear_object(&self->widgets);
	g_clear_object(&self->app);
	G_OBJECT_CLASS(lattice_room_sidebar_parent_class)->dispose(object);
}

static void
lattice_room_sidebar_finalize(
	GObject *object
){
	LatticeRoomSidebar *self = LATTICE_ROOM_SIDEBAR(object);

	g_clear_object(&self->entries);
	g_free(self->room_id);
	g_free(self->name);
	g_free(self->topic);
	g_free(self->avatar);
	g_free(self->alias);
	g_free(self->history_label);
	g_free(self->join_label);
	G_OBJECT_CLASS(lattice_room_sidebar_parent_class)->finalize(object);
}

static void
lattice_room_sidebar_class_init(
	LatticeRoomSidebarClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_room_sidebar_dispose;
	object_class->finalize = lattice_room_sidebar_finalize;

	/**
	 * LatticeRoomSidebar::changed:
	 * @self: the sidebar
	 *
	 * The room changed (name, topic, badges, favourite, counts): draw
	 * the header again.  Entries notify their own properties too.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_room_sidebar_init(
	LatticeRoomSidebar *self
){
	guint i;

	self->entries = g_list_store_new(LATTICE_TYPE_ROOM_SIDEBAR_ENTRY);
	for (i = 0; i < G_N_ELEMENTS(entry_specs); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) e = g_object_new(LATTICE_TYPE_ROOM_SIDEBAR_ENTRY, NULL);

		e->kind = entry_specs[i].kind;
		e->section = entry_specs[i].section;
		e->label = g_strdup(entry_specs[i].label);
		e->icon = g_strdup(entry_specs[i].icon);
		e->key = g_strdup(entry_specs[i].key);
		e->destructive = entry_specs[i].destructive;
		g_list_store_append(self->entries, e);
	}
}

/**
 * lattice_room_sidebar_new:
 * @app: the #LatticeApp
 * @room_id: a room
 *
 * The info sidebar of @room_id, kept up to date while the object lives.
 *
 * Returns: (transfer full): the sidebar
 */
LatticeRoomSidebar *
lattice_room_sidebar_new(
	LatticeApp  *app,
	const gchar *room_id
){
	LatticeRoomSidebar *self;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_ROOM_SIDEBAR, NULL);
	self->app = g_object_ref(app);
	self->room_id = g_strdup(room_id);

	/* the room, its row in the list, its pins, threads and widgets */
	self->room = lattice_app_get_room(app, room_id);
	if (self->room != NULL)
	{
		g_object_ref(self->room);
		g_signal_connect_swapped(self->room, "changed", G_CALLBACK(on_changed), self);
	}
	self->rooms = lattice_app_get_rooms(app);
	if (self->rooms != NULL)
	{
		g_object_ref(self->rooms);
		g_signal_connect(self->rooms, "items-changed", G_CALLBACK(on_items_changed), self);
	}
	self->pinned = lattice_pinned_messages_new(app, room_id);
	g_signal_connect_swapped(self->pinned, "changed", G_CALLBACK(on_changed), self);
	self->threads = lattice_app_get_threads(app, room_id);
	if (self->threads != NULL)
	{
		g_object_ref(self->threads);
		g_signal_connect(self->threads, "items-changed", G_CALLBACK(on_items_changed), self);
	}
	self->widgets = g_object_ref(lattice_dashboard_get_room_widgets(lattice_app_get_dashboard(app), room_id));
	g_signal_connect(self->widgets, "items-changed", G_CALLBACK(on_items_changed), self);
	refresh(self);
	return self;
}

/**
 * lattice_room_sidebar_get_room_id:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: the room
 */
const gchar *
lattice_room_sidebar_get_room_id(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->room_id;
}

/**
 * lattice_room_sidebar_get_name:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: the room's name as the room list shows it
 */
const gchar *
lattice_room_sidebar_get_name(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->name;
}

/**
 * lattice_room_sidebar_get_topic:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (nullable): the topic (plain text), or %NULL ("Add topic"
 *   when lattice_room_sidebar_get_can_set_topic())
 */
const gchar *
lattice_room_sidebar_get_topic(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->topic != NULL && self->topic[0] != '\0' ? self->topic : NULL;
}

/**
 * lattice_room_sidebar_get_avatar_mxc:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (nullable): the avatar's mxc:// URI
 */
const gchar *
lattice_room_sidebar_get_avatar_mxc(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->avatar;
}

/**
 * lattice_room_sidebar_get_alias:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (nullable): the room's canonical alias
 */
const gchar *
lattice_room_sidebar_get_alias(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->alias;
}

/**
 * lattice_room_sidebar_get_encrypted:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: whether the room is end-to-end encrypted
 */
gboolean
lattice_room_sidebar_get_encrypted(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_room_sidebar_get_encryption_label:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: the encryption badge: "Encrypted" or "Not encrypted"
 */
const gchar *
lattice_room_sidebar_get_encryption_label(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->encrypted ? "Encrypted" : "Not encrypted";
}

/**
 * lattice_room_sidebar_get_history_label:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (nullable): the history badge ("New members don't see
 *   history", ...)
 */
const gchar *
lattice_room_sidebar_get_history_label(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->history_label;
}

/**
 * lattice_room_sidebar_get_join_label:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (nullable): who can join ("Public", "Invite only", ...)
 */
const gchar *
lattice_room_sidebar_get_join_label(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->join_label;
}

/**
 * lattice_room_sidebar_get_direct:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: whether the room is a direct chat
 */
gboolean
lattice_room_sidebar_get_direct(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), FALSE);
	return self->direct;
}

/**
 * lattice_room_sidebar_get_can_set_topic:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: whether the user may set the topic (offer "Add topic")
 */
gboolean
lattice_room_sidebar_get_can_set_topic(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), FALSE);
	return self->can_set_topic;
}

/**
 * lattice_room_sidebar_get_favourite:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: whether the room is in Favourites
 */
gboolean
lattice_room_sidebar_get_favourite(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), FALSE);
	return self->favourite;
}

/**
 * lattice_room_sidebar_set_favourite:
 * @self: a #LatticeRoomSidebar
 * @favourite: %TRUE to move the room to Favourites, %FALSE to take it out
 *   (back to People or Rooms)
 * @error: return location for a #GError, or %NULL
 *
 * The Favourite switch (lattice_app_set_room_group()).  The switch follows
 * the room list once the change lands.
 *
 * Returns: %TRUE if the move was started
 */
gboolean
lattice_room_sidebar_set_favourite(
	LatticeRoomSidebar  *self,
	gboolean             favourite,
	GError             **error
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), FALSE);
	if ((favourite != FALSE) == self->favourite)
		return TRUE;
	return lattice_app_set_room_group(self->app, self->room_id, favourite ? LATTICE_ROOM_GROUP_FAVOURITES : NULL,
	                                  error);
}

/**
 * lattice_room_sidebar_get_permalink:
 * @self: a #LatticeRoomSidebar
 *
 * The room's matrix.to link for "Copy link" (lattice_permalink_for_room():
 * the alias when it has one).
 *
 * Returns: (transfer full) (nullable): the link
 */
gchar *
lattice_room_sidebar_get_permalink(
	LatticeRoomSidebar *self
){
	LatticeAccount *account;
	const gchar *users[2] = { NULL, NULL };

	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	account = lattice_app_get_active_account(self->app);
	if (account != NULL)
		users[0] = lattice_account_get_user_id(account);
	return lattice_permalink_for_room(self->room_id, self->alias, users);
}

/**
 * lattice_room_sidebar_get_entries:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (transfer none): a #GListModel of #LatticeRoomSidebarEntry,
 *   in the order to draw them
 */
GListModel *
lattice_room_sidebar_get_entries(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return G_LIST_MODEL(self->entries);
}

/**
 * lattice_room_sidebar_lookup_entry:
 * @self: a #LatticeRoomSidebar
 * @kind: an entry kind
 *
 * Returns: (transfer none) (nullable): the entry of that kind
 */
LatticeRoomSidebarEntry *
lattice_room_sidebar_lookup_entry(
	LatticeRoomSidebar          *self,
	LatticeRoomSidebarEntryKind  kind
){
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->entries));
	for (i = 0; i < n; i++)
	{
		LatticeRoomSidebarEntry *e = g_list_model_get_item(G_LIST_MODEL(self->entries), i);

		g_object_unref(e);  /* the store keeps it */
		if (e->kind == kind)
			return e;
	}
	return NULL;
}

/**
 * lattice_room_sidebar_get_widgets:
 * @self: a #LatticeRoomSidebar
 *
 * Returns: (transfer none): the room's sidebar widgets (a #GListModel of
 *   #LatticeWidgetInstance; lattice_dashboard_get_room_widgets())
 */
GListModel *
lattice_room_sidebar_get_widgets(
	LatticeRoomSidebar *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	return self->widgets;
}

/**
 * lattice_room_sidebar_create_page_widget:
 * @self: a #LatticeRoomSidebar
 * @kind: %LATTICE_ROOM_SIDEBAR_ENTRY_FILES, %LATTICE_ROOM_SIDEBAR_ENTRY_POLLS
 *   or %LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS
 *
 * The widget a page is made of, for this room: the room's files
 * (`matrix.room-files`), its polls (`matrix.room-polls`), or its own
 * `m.widget` links (`matrix.room-widgets`).  Not part of any layout; the
 * frontend drops it when the page closes.
 *
 * Returns: (transfer full) (nullable): the widget, or %NULL for another
 *   kind or when the type is not registered
 */
LatticeWidgetInstance *
lattice_room_sidebar_create_page_widget(
	LatticeRoomSidebar          *self,
	LatticeRoomSidebarEntryKind  kind
){
	const gchar *type;

	g_return_val_if_fail(LATTICE_IS_ROOM_SIDEBAR(self), NULL);
	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
		type = "matrix.room-files";
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
		type = "matrix.room-polls";
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		type = "matrix.room-widgets";
		break;
	default:
		return NULL;
	}
	return lattice_widget_registry_create_instance(lattice_app_get_widget_registry(self->app), type, self->room_id,
	                                               NULL, NULL);
}
