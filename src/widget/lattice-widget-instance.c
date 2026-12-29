/* lattice-widget-instance.c - one placed widget
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A widget on a dashboard or in a room's sidebar: its type, its settings,
 * its place on the grid, its room (in a sidebar), and the data it shows.
 *
 * Refreshing.  A widget renders through its provider, asynchronously; a
 * new refresh cancels the one still running, and a cancelled result is
 * dropped.  The refresh timer runs only while a frontend says the widget
 * is visible (lattice_widget_instance_set_visible()), so widgets on a
 * dashboard nobody is looking at, or in a closed sidebar, do no work.
 * Becoming visible renders at once when the data is older than the
 * interval (or there is none).
 *
 * Failing.  A failed refresh with earlier data keeps that data and goes
 * STALE (the error is still readable); one without becomes ERROR with an
 * error message as its data.  A widget whose type is gone (its plugin was
 * turned off) is UNAVAILABLE: it keeps its settings exactly as stored and
 * comes back when the type does.
 */

#include "lattice.h"
#include "widget/lattice-widget-private.h"

#include <string.h>

struct _LatticeWidgetInstance
{
	GObject                parent_instance;
	LatticeWidgetRegistry *registry;      /* ref */
	gulong                 types_changed;
	gulong                 invalidated;
	guint                  invalidate_id; /* a coalesced refresh after ::invalidated */
	gchar                 *id;
	gchar                 *type_id;
	gchar                 *room_id;
	gchar                 *title;         /* the user's, or NULL */
	LatticeWidgetType     *type;          /* ref, NULL while unavailable */
	GHashTable            *config;        /* checked when type != NULL, else as stored */
	guint                  refresh;       /* seconds, 0: by hand only */
	gboolean               own_refresh;   /* refresh was chosen, not the type's default */
	LatticeWidgetState     state;
	LatticeWidgetData     *data;          /* ref, nullable */
	gchar                 *error;
	gint64                 updated;       /* unix seconds of the last good data */
	gboolean               visible;
	guint                  timer_id;
	GCancellable          *cancellable;   /* the running refresh */
	guint                  generation;    /* bumped per refresh: older results are dropped */
	guint                  column;
	guint                  row;
	guint                  width;
	guint                  height;
};

enum
{
	PROP_0,
	PROP_STATE,
	PROP_TITLE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	SIGNAL_SETTINGS_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeWidgetInstance, lattice_widget_instance, G_TYPE_OBJECT)

static const GEnumValue state_values[] = {
	{ LATTICE_WIDGET_STATE_IDLE, "LATTICE_WIDGET_STATE_IDLE", "idle" },
	{ LATTICE_WIDGET_STATE_LOADING, "LATTICE_WIDGET_STATE_LOADING", "loading" },
	{ LATTICE_WIDGET_STATE_READY, "LATTICE_WIDGET_STATE_READY", "ready" },
	{ LATTICE_WIDGET_STATE_STALE, "LATTICE_WIDGET_STATE_STALE", "stale" },
	{ LATTICE_WIDGET_STATE_ERROR, "LATTICE_WIDGET_STATE_ERROR", "error" },
	{ LATTICE_WIDGET_STATE_UNAVAILABLE, "LATTICE_WIDGET_STATE_UNAVAILABLE", "unavailable" },
	{ 0, NULL, NULL }
};

/**
 * lattice_widget_state_get_type:
 *
 * Returns: the #GType of #LatticeWidgetState
 */
GType
lattice_widget_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeWidgetState"), state_values));
	return (GType)id;
}

static void arm_timer(LatticeWidgetInstance *self);

static void
emit_changed(
	LatticeWidgetInstance *self
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* something a layout stores changed (title, settings, refresh, place) */
static void
emit_settings_changed(
	LatticeWidgetInstance *self
){
	g_signal_emit(self, signals[SIGNAL_SETTINGS_CHANGED], 0);
	emit_changed(self);
}

static void
set_state(
	LatticeWidgetInstance *self,
	LatticeWidgetState     state
){
	if (self->state == state)
		return;
	self->state = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

/* a copy of a string table */
static GHashTable *
copy_table(
	GHashTable *table
){
	GHashTable *copy = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (table == NULL)
		return copy;
	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(copy, g_strdup(key), g_strdup(value));
	return copy;
}

/*
 * bind:
 *
 * Looks the type up again.  Found: the stored settings are checked (a
 * value that no longer passes falls back to the default) and the widget
 * leaves UNAVAILABLE.  Gone: it becomes UNAVAILABLE and keeps everything.
 */
static void
bind(
	LatticeWidgetInstance *self
){
	LatticeWidgetType *type = lattice_widget_registry_lookup_type(self->registry, self->type_id);
	LatticeWidgetContext want = self->room_id != NULL ? LATTICE_WIDGET_CONTEXT_ROOM : LATTICE_WIDGET_CONTEXT_DASHBOARD;
	gboolean was_bound;

	if (type != NULL && (lattice_widget_type_get_contexts(type) & want) == 0)
		type = NULL;
	/* nothing changed: the same type, or still unavailable */
	if (type == self->type && (type != NULL || self->state == LATTICE_WIDGET_STATE_UNAVAILABLE))
		return;
	if (type == NULL)
	{
		g_clear_object(&self->type);
		if (self->cancellable != NULL)
			g_cancellable_cancel(self->cancellable);
		g_clear_object(&self->cancellable);
		self->generation++;
		g_clear_handle_id(&self->timer_id, g_source_remove);
		g_clear_object(&self->data);
		set_state(self, LATTICE_WIDGET_STATE_UNAVAILABLE);
		emit_changed(self);
		return;
	}

	was_bound = self->type != NULL;
	g_clear_object(&self->type);
	self->type = g_object_ref(type);
	{
		g_autoptr(GHashTable) checked = NULL;
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		/* each stored value on its own: a bad one falls back to the default */
		checked = lattice_widget_type_check_config(type, NULL, NULL);
		g_hash_table_iter_init(&iter, self->config);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			LatticeWidgetField *field = lattice_widget_type_lookup_field(type, key);
			gchar *normalized = NULL;

			if (field != NULL && lattice_widget_field_check(field, value, &normalized, NULL))
				g_hash_table_replace(checked, g_strdup(key), normalized);
		}
		g_hash_table_unref(self->config);
		self->config = g_steal_pointer(&checked);
	}
	if (!self->own_refresh)
		self->refresh = lattice_widget_type_get_default_refresh(type);
	else if (self->refresh != 0)
		self->refresh = CLAMP(self->refresh, lattice_widget_type_get_min_refresh(type), LATTICE_WIDGET_MAX_REFRESH);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
	/* the same type listed again (another plugin changed): keep the data */
	if (was_bound)
	{
		emit_changed(self);
		return;
	}
	/* back from unavailable (or bound the first time): draw it */
	set_state(self, LATTICE_WIDGET_STATE_IDLE);
	emit_changed(self);
	if (self->visible)
		lattice_widget_instance_refresh(self);
}

static void
on_types_changed(
	LatticeWidgetRegistry *registry,
	gpointer               user_data
){
	LatticeWidgetInstance *self = user_data;

	(void)registry;
	/* bind() compares the registry's type object with ours: a provider
	 * listing its types again hands out new objects, which rebinds */
	bind(self);
}

static gboolean
on_invalidate_idle(
	gpointer data
){
	LatticeWidgetInstance *self = data;

	self->invalidate_id = 0;
	if (self->visible && self->type != NULL)
		lattice_widget_instance_refresh(self);
	return G_SOURCE_REMOVE;
}

static void
on_invalidated(
	LatticeWidgetRegistry *registry,
	const gchar           *type_id,
	gpointer               user_data
){
	LatticeWidgetInstance *self = user_data;

	(void)registry;
	/* only visible widgets of that type, and once for a burst */
	if (!self->visible || g_strcmp0(type_id, self->type_id) != 0 || self->invalidate_id != 0)
		return;
	/* 0 where the type has an interval is the user's "by hand only"; where
	 * the type has none either, it is live */
	if (self->refresh == 0 && self->type != NULL && lattice_widget_type_get_default_refresh(self->type) != 0)
		return;
	self->invalidate_id = g_idle_add(on_invalidate_idle, self);
}

static gboolean
on_timer(
	gpointer data
){
	LatticeWidgetInstance *self = data;

	self->timer_id = 0;
	lattice_widget_instance_refresh(self);
	return G_SOURCE_REMOVE;
}

/* (re)arms the refresh timer: only while visible, available and periodic */
static void
arm_timer(
	LatticeWidgetInstance *self
){
	g_clear_handle_id(&self->timer_id, g_source_remove);
	if (!self->visible || self->type == NULL || self->refresh == 0 || self->cancellable != NULL)
		return;
	self->timer_id = g_timeout_add_seconds(self->refresh, on_timer, self);
}

typedef struct
{
	LatticeWidgetInstance *self;        /* ref */
	guint                  generation;
} RenderCall;

static void
on_rendered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RenderCall *call = user_data;
	LatticeWidgetInstance *self = call->self;
	g_autoptr(GError) error = NULL;
	LatticeWidgetData *data;

	data = lattice_widget_provider_render_finish(LATTICE_WIDGET_PROVIDER(source), result, &error);

	/* cancelled, or overtaken by a newer refresh (or the type went away): drop it */
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || call->generation != self->generation ||
	    self->type == NULL)
	{
		g_clear_object(&data);
		g_object_unref(self);
		g_free(call);
		return;
	}
	g_clear_object(&self->cancellable);
	g_clear_pointer(&self->error, g_free);
	if (data != NULL && lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_ERROR)
	{
		/* the provider answered with an error: the same as pushed error data */
		g_clear_object(&self->data);
		self->data = data;
		self->error = g_strdup(lattice_widget_data_get_text(data));
		set_state(self, LATTICE_WIDGET_STATE_ERROR);
	}
	else if (data != NULL)
	{
		g_clear_object(&self->data);
		self->data = data;
		self->updated = g_get_real_time() / G_USEC_PER_SEC;
		set_state(self, LATTICE_WIDGET_STATE_READY);
	}
	else
	{
		self->error = g_strdup(error != NULL ? error->message : "the widget failed");
		if (self->data != NULL && lattice_widget_data_get_kind(self->data) != LATTICE_WIDGET_DATA_ERROR)
			set_state(self, LATTICE_WIDGET_STATE_STALE);
		else
		{
			g_clear_object(&self->data);
			self->data = lattice_widget_data_new_error(self->error);
			set_state(self, LATTICE_WIDGET_STATE_ERROR);
		}
	}
	arm_timer(self);
	emit_changed(self);
	g_object_unref(self);
	g_free(call);
}

static void
lattice_widget_instance_dispose(
	GObject *object
){
	LatticeWidgetInstance *self = LATTICE_WIDGET_INSTANCE(object);

	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	g_clear_handle_id(&self->timer_id, g_source_remove);
	g_clear_handle_id(&self->invalidate_id, g_source_remove);
	if (self->registry != NULL && self->types_changed != 0)
		g_signal_handler_disconnect(self->registry, self->types_changed);
	if (self->registry != NULL && self->invalidated != 0)
		g_signal_handler_disconnect(self->registry, self->invalidated);
	self->types_changed = 0;
	self->invalidated = 0;
	g_clear_object(&self->registry);
	g_clear_object(&self->type);
	g_clear_object(&self->data);
	G_OBJECT_CLASS(lattice_widget_instance_parent_class)->dispose(object);
}

static void
lattice_widget_instance_finalize(
	GObject *object
){
	LatticeWidgetInstance *self = LATTICE_WIDGET_INSTANCE(object);

	g_free(self->id);
	g_free(self->type_id);
	g_free(self->room_id);
	g_free(self->title);
	g_free(self->error);
	g_hash_table_unref(self->config);
	G_OBJECT_CLASS(lattice_widget_instance_parent_class)->finalize(object);
}

static void
lattice_widget_instance_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeWidgetInstance *self = LATTICE_WIDGET_INSTANCE(object);

	switch (prop_id)
	{
	case PROP_STATE:
		g_value_set_enum(value, self->state);
		break;
	case PROP_TITLE:
		g_value_set_string(value, lattice_widget_instance_get_title(self));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_widget_instance_class_init(
	LatticeWidgetInstanceClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_widget_instance_dispose;
	object_class->finalize = lattice_widget_instance_finalize;
	object_class->get_property = lattice_widget_instance_get_property;

	/**
	 * LatticeWidgetInstance:state:
	 *
	 * Where the widget is (loading, ready, stale, …).
	 */
	props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, LATTICE_TYPE_WIDGET_STATE, LATTICE_WIDGET_STATE_IDLE,
	                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	/**
	 * LatticeWidgetInstance:title:
	 *
	 * The title to draw: the user's own, else the type's name.
	 */
	props[PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL,
	                                        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeWidgetInstance::changed:
	 * @self: the widget
	 *
	 * Anything a frontend draws changed: the data, the state, the
	 * title, the settings, the size.  Draw the widget again.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeWidgetInstance::settings-changed:
	 * @self: the widget
	 *
	 * Something its layout stores changed: the title, the settings, the
	 * refresh interval or the place on the grid (not the data).  The
	 * dashboard saves the layout on it.  #LatticeWidgetInstance::changed
	 * follows.
	 */
	signals[SIGNAL_SETTINGS_CHANGED] = g_signal_new("settings-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                                0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_widget_instance_init(
	LatticeWidgetInstance *self
){
	self->config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->width = 1;
	self->height = 1;
	self->state = LATTICE_WIDGET_STATE_IDLE;
}

/**
 * lattice_widget_instance_validate_id:
 * @id: a widget instance id
 * @error: return location for a #GError, or %NULL
 *
 * Whether @id can name a placed widget: `[A-Za-z0-9_-]`, 1 to
 * %LATTICE_WIDGET_INSTANCE_ID_MAX bytes.
 *
 * Returns: %TRUE if valid
 */
gboolean
lattice_widget_instance_validate_id(
	const gchar  *id,
	GError      **error
){
	const gchar *p;
	gsize len = id != NULL ? strlen(id) : 0;

	if (len == 0 || len > LATTICE_WIDGET_INSTANCE_ID_MAX)
		goto bad;
	for (p = id; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
			goto bad;
	}
	return TRUE;
bad:
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a widget id");
	return FALSE;
}

gchar *
lattice_widget_instance_new_id_internal(void)
{
	return g_strdup_printf("w%08x%08x", g_random_int(), g_random_int());
}

LatticeWidgetInstance *
lattice_widget_instance_new_internal(
	LatticeWidgetRegistry *registry,
	const gchar           *id,
	const gchar           *type_id,
	const gchar           *room_id,
	GHashTable            *config
){
	LatticeWidgetInstance *self;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(registry), NULL);
	g_return_val_if_fail(id != NULL && type_id != NULL, NULL);
	self = g_object_new(LATTICE_TYPE_WIDGET_INSTANCE, NULL);
	self->registry = g_object_ref(registry);
	self->id = g_strdup(id);
	self->type_id = g_strdup(type_id);
	self->room_id = g_strdup(room_id);
	g_hash_table_unref(self->config);
	self->config = copy_table(config);
	self->state = LATTICE_WIDGET_STATE_UNAVAILABLE;
	self->types_changed = g_signal_connect(registry, "types-changed", G_CALLBACK(on_types_changed), self);
	self->invalidated = g_signal_connect(registry, "invalidated", G_CALLBACK(on_invalidated), self);
	bind(self);
	return self;
}

GHashTable *
lattice_widget_instance_get_stored_config_internal(
	LatticeWidgetInstance *self
){
	return self->config;
}

void
lattice_widget_instance_push_data_internal(
	LatticeWidgetInstance *self,
	LatticeWidgetData     *data
){
	/* only an available widget shows data; a refresh running is overtaken */
	if (self->type == NULL || data == NULL)
		return;
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	self->generation++;
	g_clear_pointer(&self->error, g_free);
	g_set_object(&self->data, data);
	if (lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_ERROR)
	{
		/* data that could not be read: an error, like a failed refresh */
		self->error = g_strdup(lattice_widget_data_get_text(data));
		set_state(self, LATTICE_WIDGET_STATE_ERROR);
	}
	else
	{
		self->updated = g_get_real_time() / G_USEC_PER_SEC;
		set_state(self, LATTICE_WIDGET_STATE_READY);
	}
	arm_timer(self);
	emit_changed(self);
}

void
lattice_widget_instance_set_stored_config_internal(
	LatticeWidgetInstance *self,
	GHashTable            *config
){
	GHashTable *copy = copy_table(config);

	/* checked against the type when there is one; kept as read when not */
	if (self->type != NULL)
	{
		GHashTable *checked = lattice_widget_type_check_config(self->type, NULL, NULL);
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		g_hash_table_iter_init(&iter, copy);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			LatticeWidgetField *field = lattice_widget_type_lookup_field(self->type, key);
			gchar *normalized = NULL;

			if (field != NULL && lattice_widget_field_check(field, value, &normalized, NULL))
				g_hash_table_replace(checked, g_strdup(key), normalized);
		}
		g_hash_table_unref(copy);
		copy = checked;
	}
	g_hash_table_unref(self->config);
	self->config = copy;
	emit_changed(self);
}

gboolean
lattice_widget_instance_has_own_refresh_internal(
	LatticeWidgetInstance *self
){
	return self->own_refresh;
}

void
lattice_widget_instance_set_stored_refresh_internal(
	LatticeWidgetInstance *self,
	guint                  seconds
){
	self->own_refresh = TRUE;
	self->refresh = seconds == 0 ? 0 : CLAMP(seconds, LATTICE_WIDGET_MIN_REFRESH, LATTICE_WIDGET_MAX_REFRESH);
	if (self->type != NULL && self->refresh != 0)
		self->refresh = MAX(self->refresh, lattice_widget_type_get_min_refresh(self->type));
	arm_timer(self);
}

/* the title as one line of at most LATTICE_WIDGET_TITLE_MAX bytes, NULL when empty */
static gchar *
clean_title(
	const gchar *title
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (title == NULL)
		return NULL;
	valid = g_utf8_make_valid(title, -1);
	g_strstrip(valid);
	if (valid[0] == '\0')
		return NULL;
	out = g_string_new(NULL);
	for (p = valid; *p != '\0' && out->len + 6 <= LATTICE_WIDGET_TITLE_MAX; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(out, g_unichar_iscntrl(c) ? ' ' : c);
	}
	return g_string_free(out, FALSE);
}

void
lattice_widget_instance_set_stored_title_internal(
	LatticeWidgetInstance *self,
	const gchar           *title
){
	g_free(self->title);
	self->title = clean_title(title);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
}

/**
 * lattice_widget_instance_get_id:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: the widget's id, unique within its layout
 */
const gchar *
lattice_widget_instance_get_id(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->id;
}

/**
 * lattice_widget_instance_get_type_id:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: the widget's type id (also while the type is unavailable)
 */
const gchar *
lattice_widget_instance_get_type_id(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->type_id;
}

/**
 * lattice_widget_instance_get_widget_type:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (transfer none) (nullable): the type, or %NULL while it is
 *   unavailable
 */
LatticeWidgetType *
lattice_widget_instance_get_widget_type(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->type;
}

/**
 * lattice_widget_instance_get_room_id:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (nullable): the room of a sidebar widget; %NULL on a dashboard
 */
const gchar *
lattice_widget_instance_get_room_id(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->room_id;
}

/**
 * lattice_widget_instance_get_title:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: the title to draw: the user's own, else the type's name, else
 *   the type id (while unavailable)
 */
const gchar *
lattice_widget_instance_get_title(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	if (self->title != NULL)
		return self->title;
	if (self->type != NULL)
		return lattice_widget_type_get_name(self->type);
	return self->type_id;
}

/**
 * lattice_widget_instance_get_custom_title:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (nullable): the title the user gave, or %NULL
 */
const gchar *
lattice_widget_instance_get_custom_title(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->title;
}

/**
 * lattice_widget_instance_set_title:
 * @self: a #LatticeWidgetInstance
 * @title: (nullable): the user's title; %NULL or blank for the type's name
 * @error: return location for a #GError, or %NULL
 *
 * Renames the widget.  A title longer than %LATTICE_WIDGET_TITLE_MAX
 * bytes is %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_widget_instance_set_title(
	LatticeWidgetInstance  *self,
	const gchar            *title,
	GError                **error
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), FALSE);
	if (title != NULL && strlen(title) > LATTICE_WIDGET_TITLE_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a widget title is at most %u bytes",
		            LATTICE_WIDGET_TITLE_MAX);
		return FALSE;
	}
	lattice_widget_instance_set_stored_title_internal(self, title);
	emit_settings_changed(self);
	return TRUE;
}

/**
 * lattice_widget_instance_get_config:
 * @self: a #LatticeWidgetInstance
 * @key: a setting key
 *
 * Returns: (nullable): the setting's value (its default when not set)
 */
const gchar *
lattice_widget_instance_get_config(
	LatticeWidgetInstance *self,
	const gchar           *key
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return key != NULL ? g_hash_table_lookup(self->config, key) : NULL;
}

/**
 * lattice_widget_instance_dup_config:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (transfer full) (element-type utf8 utf8): a copy of the
 *   settings, to edit and give back to
 *   lattice_widget_instance_set_config()
 */
GHashTable *
lattice_widget_instance_dup_config(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return copy_table(self->config);
}

/**
 * lattice_widget_instance_set_config:
 * @self: a #LatticeWidgetInstance
 * @config: (element-type utf8 utf8): the new settings
 * @error: return location for a #GError, or %NULL
 *
 * Replaces the settings (checked against the type, defaults filled in)
 * and refreshes.  While the type is unavailable the settings cannot be
 * changed (%LATTICE_ERROR_NOT_FOUND); a bad value is
 * %LATTICE_ERROR_INVALID and changes nothing.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_widget_instance_set_config(
	LatticeWidgetInstance  *self,
	GHashTable             *config,
	GError                **error
){
	GHashTable *checked;

	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), FALSE);
	if (self->type == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s is not available", self->type_id);
		return FALSE;
	}
	checked = lattice_widget_type_check_config(self->type, config, error);
	if (checked == NULL)
		return FALSE;
	g_hash_table_unref(self->config);
	self->config = checked;
	emit_settings_changed(self);
	lattice_widget_instance_refresh(self);
	return TRUE;
}

/**
 * lattice_widget_instance_get_refresh:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: seconds between refreshes while visible (0: by hand only)
 */
guint
lattice_widget_instance_get_refresh(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), 0);
	return self->refresh;
}

/**
 * lattice_widget_instance_set_refresh:
 * @self: a #LatticeWidgetInstance
 * @seconds: seconds between refreshes, or 0 for by hand only
 * @error: return location for a #GError, or %NULL
 *
 * Sets how often the widget refreshes while visible.  Below the type's
 * minimum (lattice_widget_type_get_min_refresh()) or above a day is
 * %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_widget_instance_set_refresh(
	LatticeWidgetInstance  *self,
	guint                   seconds,
	GError                **error
){
	guint min;

	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), FALSE);
	min = self->type != NULL ? lattice_widget_type_get_min_refresh(self->type) : LATTICE_WIDGET_MIN_REFRESH;
	if (seconds != 0 && (seconds < min || seconds > LATTICE_WIDGET_MAX_REFRESH))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "refresh every %u to %u seconds, or 0 for by hand only", min, LATTICE_WIDGET_MAX_REFRESH);
		return FALSE;
	}
	self->own_refresh = TRUE;
	self->refresh = seconds;
	arm_timer(self);
	emit_settings_changed(self);
	return TRUE;
}

/**
 * lattice_widget_instance_get_state:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: where the widget is
 */
LatticeWidgetState
lattice_widget_instance_get_state(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), LATTICE_WIDGET_STATE_ERROR);
	return self->state;
}

/**
 * lattice_widget_instance_get_data:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (transfer none) (nullable): what to draw: the latest data (or
 *   an error message), %NULL before the first refresh and while
 *   unavailable
 */
LatticeWidgetData *
lattice_widget_instance_get_data(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->data;
}

/**
 * lattice_widget_instance_get_error:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: (nullable): why the last refresh failed, or %NULL
 */
const gchar *
lattice_widget_instance_get_error(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), NULL);
	return self->error;
}

/**
 * lattice_widget_instance_get_updated:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: when the data was last refreshed, in seconds since 1970 (0:
 *   never)
 */
gint64
lattice_widget_instance_get_updated(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), 0);
	return self->updated;
}

/**
 * lattice_widget_instance_refresh:
 * @self: a #LatticeWidgetInstance
 *
 * Renders the widget again now, cancelling a refresh still running.  Does
 * nothing while the type is unavailable.  The result arrives through
 * #LatticeWidgetInstance::changed.
 */
void
lattice_widget_instance_refresh(
	LatticeWidgetInstance *self
){
	LatticeWidgetProvider *provider;
	RenderCall *call;

	g_return_if_fail(LATTICE_IS_WIDGET_INSTANCE(self));
	if (self->type == NULL)
		return;
	provider = lattice_widget_registry_lookup_provider(self->registry, self->type_id);
	if (provider == NULL)
		return;
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	g_clear_handle_id(&self->timer_id, g_source_remove);
	self->cancellable = g_cancellable_new();
	self->generation++;
	call = g_new0(RenderCall, 1);
	call->self = g_object_ref(self);
	call->generation = self->generation;
	set_state(self, LATTICE_WIDGET_STATE_LOADING);
	emit_changed(self);
	lattice_widget_provider_render_async(provider, self->type, self, self->cancellable, on_rendered, call);
}

/**
 * lattice_widget_instance_set_visible:
 * @self: a #LatticeWidgetInstance
 * @visible: whether a frontend shows the widget now
 *
 * Tells the widget whether anyone can see it.  Only a visible widget
 * refreshes on its timer; becoming visible refreshes at once when there
 * is no data yet or it is older than the refresh interval.
 */
void
lattice_widget_instance_set_visible(
	LatticeWidgetInstance *self,
	gboolean               visible
){
	gint64 now;

	g_return_if_fail(LATTICE_IS_WIDGET_INSTANCE(self));
	visible = visible != FALSE;
	if (self->visible == visible)
		return;
	self->visible = visible;
	if (!visible)
	{
		g_clear_handle_id(&self->timer_id, g_source_remove);
		return;
	}
	if (self->type == NULL || self->cancellable != NULL)
		return;
	now = g_get_real_time() / G_USEC_PER_SEC;
	if (self->data == NULL || self->state == LATTICE_WIDGET_STATE_ERROR ||
	    (self->refresh != 0 && now - self->updated >= (gint64)self->refresh))
		lattice_widget_instance_refresh(self);
	else
		arm_timer(self);
}

/**
 * lattice_widget_instance_get_visible:
 * @self: a #LatticeWidgetInstance
 *
 * Returns: whether a frontend said it shows the widget
 */
gboolean
lattice_widget_instance_get_visible(
	LatticeWidgetInstance *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), FALSE);
	return self->visible;
}

/**
 * lattice_widget_instance_get_geometry:
 * @self: a #LatticeWidgetInstance
 * @column: (out) (optional): the first grid column (from 0)
 * @row: (out) (optional): the first grid row (from 0)
 * @width: (out) (optional): columns spanned
 * @height: (out) (optional): rows spanned
 *
 * Where the widget sits on its dashboard's grid.
 */
void
lattice_widget_instance_get_geometry(
	LatticeWidgetInstance *self,
	guint                 *column,
	guint                 *row,
	guint                 *width,
	guint                 *height
){
	g_return_if_fail(LATTICE_IS_WIDGET_INSTANCE(self));
	if (column != NULL)
		*column = self->column;
	if (row != NULL)
		*row = self->row;
	if (width != NULL)
		*width = self->width;
	if (height != NULL)
		*height = self->height;
}

/**
 * lattice_widget_instance_set_geometry:
 * @self: a #LatticeWidgetInstance
 * @column: the first grid column
 * @row: the first grid row
 * @width: columns spanned (1 .. %LATTICE_WIDGET_MAX_SPAN)
 * @height: rows spanned (1 .. %LATTICE_WIDGET_MAX_SPAN)
 *
 * Places the widget on the grid.  Use the dashboard's own functions
 * (lattice_dashboard_board_move()) on a dashboard: they keep widgets from
 * overlapping and save the layout.
 */
void
lattice_widget_instance_set_geometry(
	LatticeWidgetInstance *self,
	guint                  column,
	guint                  row,
	guint                  width,
	guint                  height
){
	g_return_if_fail(LATTICE_IS_WIDGET_INSTANCE(self));
	width = CLAMP(width, 1, LATTICE_WIDGET_MAX_SPAN);
	height = CLAMP(height, 1, LATTICE_WIDGET_MAX_SPAN);
	column = MIN(column, 1023);
	row = MIN(row, 1023);
	if (self->column == column && self->row == row && self->width == width && self->height == height)
		return;
	self->column = column;
	self->row = row;
	self->width = width;
	self->height = height;
	emit_settings_changed(self);
}

/**
 * lattice_widget_instance_activate:
 * @self: a #LatticeWidgetInstance
 * @action: an action from this widget's data
 * @error: return location for a #GError, or %NULL
 *
 * Carries out a %LATTICE_WIDGET_ACTION_PLUGIN action (the provider's
 * job).  The other kinds are the frontend's (open a room, a message, a
 * link after asking, run a command) and are refused here with
 * %LATTICE_ERROR_NOT_SUPPORTED, as is any action while the type is
 * unavailable (%LATTICE_ERROR_NOT_FOUND).
 *
 * Returns: %TRUE if it was handled
 */
gboolean
lattice_widget_instance_activate(
	LatticeWidgetInstance  *self,
	LatticeWidgetAction    *action,
	GError                **error
){
	LatticeWidgetProvider *provider;

	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(self), FALSE);
	g_return_val_if_fail(action != NULL, FALSE);
	if (lattice_widget_action_get_kind(action) != LATTICE_WIDGET_ACTION_PLUGIN)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the frontend carries this action out");
		return FALSE;
	}
	provider = self->type != NULL ? lattice_widget_registry_lookup_provider(self->registry, self->type_id) : NULL;
	if (provider == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s is not available", self->type_id);
		return FALSE;
	}
	return lattice_widget_provider_activate(provider, self->type, self, action, error);
}
