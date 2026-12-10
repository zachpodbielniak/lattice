/* lattice-widget-type.c - one kind of widget and its settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeWidgetType is what the "Add widget" list shows: an id
 * ("lql.query", "matrix.inbox", "plugin.gh-issue.assigned"), a name, a
 * description, an icon, where it may go (dashboard, room sidebar), how
 * often it refreshes, its default size on the grid, and its settings.
 *
 * Settings (LatticeWidgetField) are typed: text, choice, toggle, a whole
 * number in a range, an LQL query, an https URL.  Every value a placed
 * widget holds went through lattice_widget_field_check(), whether the
 * user typed it or it came from the synced layout (another device, or a
 * homeserver that is not to be trusted): one line, bounded, of the right
 * kind.  lattice_widget_type_check_config() checks a whole configuration
 * and fills in the defaults.
 */

#include "lattice.h"

#include <stdlib.h>
#include <string.h>

/* ── enums ───────────────────────────────────────────────────────────── */

static const GFlagsValue context_values[] = {
	{ LATTICE_WIDGET_CONTEXT_DASHBOARD, "LATTICE_WIDGET_CONTEXT_DASHBOARD", "dashboard" },
	{ LATTICE_WIDGET_CONTEXT_ROOM, "LATTICE_WIDGET_CONTEXT_ROOM", "room" },
	{ 0, NULL, NULL }
};

/**
 * lattice_widget_context_get_type:
 *
 * Returns: the #GType of #LatticeWidgetContext
 */
GType
lattice_widget_context_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeWidgetContext"),
		                                               context_values));
	return (GType)id;
}

static const GEnumValue field_type_values[] = {
	{ LATTICE_WIDGET_FIELD_TEXT, "LATTICE_WIDGET_FIELD_TEXT", "text" },
	{ LATTICE_WIDGET_FIELD_CHOICE, "LATTICE_WIDGET_FIELD_CHOICE", "choice" },
	{ LATTICE_WIDGET_FIELD_TOGGLE, "LATTICE_WIDGET_FIELD_TOGGLE", "toggle" },
	{ LATTICE_WIDGET_FIELD_INT, "LATTICE_WIDGET_FIELD_INT", "int" },
	{ LATTICE_WIDGET_FIELD_QUERY, "LATTICE_WIDGET_FIELD_QUERY", "query" },
	{ LATTICE_WIDGET_FIELD_URL, "LATTICE_WIDGET_FIELD_URL", "url" },
	{ 0, NULL, NULL }
};

/**
 * lattice_widget_field_type_get_type:
 *
 * Returns: the #GType of #LatticeWidgetFieldType
 */
GType
lattice_widget_field_type_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeWidgetFieldType"),
		                                              field_type_values));
	return (GType)id;
}

/* ── LatticeWidgetField ──────────────────────────────────────────────── */

struct _LatticeWidgetField
{
	gint                    ref_count;
	gchar                  *key;
	LatticeWidgetFieldType  type;
	gchar                  *label;
	gchar                  *description;
	gchar                  *placeholder;
	gchar                  *default_value;
	GStrv                   choices;
	gint64                  min;
	gint64                  max;
};

G_DEFINE_BOXED_TYPE(LatticeWidgetField, lattice_widget_field, lattice_widget_field_ref, lattice_widget_field_unref)

/* a setting key: [a-z0-9_], 1..32 bytes */
static gboolean
valid_key(
	const gchar *key
){
	const gchar *p;
	gsize len;

	if (key == NULL)
		return FALSE;
	len = strlen(key);
	if (len == 0 || len > 32)
		return FALSE;
	for (p = key; *p != '\0'; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return FALSE;
	}
	return TRUE;
}

/* @text as one line (control characters out), at most @max bytes */
static gchar *
display_line(
	const gchar *text,
	gsize        max
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	out = g_string_new(NULL);
	for (p = valid; *p != '\0' && out->len + 6 <= max; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c))
			g_string_append_c(out, ' ');
		else
			g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

/**
 * lattice_widget_field_new:
 * @key: the setting's key (`[a-z0-9_]`, at most 32 bytes)
 * @type: the kind of value
 * @label: what the settings form calls it
 * @error: return location for a #GError, or %NULL
 *
 * A widget setting.  An integer field starts with the range 0 to
 * %G_MAXINT32; a bad key is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the field, or %NULL on error
 */
LatticeWidgetField *
lattice_widget_field_new(
	const gchar            *key,
	LatticeWidgetFieldType  type,
	const gchar            *label,
	GError                **error
){
	LatticeWidgetField *self;

	if (!valid_key(key))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget setting key \"%s\" is not [a-z0-9_]",
		            key != NULL ? key : "");
		return NULL;
	}
	if ((guint)type > LATTICE_WIDGET_FIELD_URL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "unknown widget setting type");
		return NULL;
	}
	self = g_new0(LatticeWidgetField, 1);
	self->ref_count = 1;
	self->key = g_strdup(key);
	self->type = type;
	self->label = display_line(label != NULL ? label : key, 128);
	self->min = 0;
	self->max = G_MAXINT32;
	if (type == LATTICE_WIDGET_FIELD_TOGGLE)
		self->default_value = g_strdup("false");
	return self;
}

/**
 * lattice_widget_field_ref:
 * @self: a #LatticeWidgetField
 *
 * Returns: (transfer full): @self
 */
LatticeWidgetField *
lattice_widget_field_ref(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lattice_widget_field_unref:
 * @self: (transfer full): a #LatticeWidgetField
 *
 * Drops a reference; the last one frees the field.
 */
void
lattice_widget_field_unref(
	LatticeWidgetField *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->key);
	g_free(self->label);
	g_free(self->description);
	g_free(self->placeholder);
	g_free(self->default_value);
	g_strfreev(self->choices);
	g_free(self);
}

/**
 * lattice_widget_field_set_description:
 * @self: a #LatticeWidgetField
 * @description: (nullable): a line under the label in the form
 *
 * Sets the help text.
 */
void
lattice_widget_field_set_description(
	LatticeWidgetField *self,
	const gchar        *description
){
	g_return_if_fail(self != NULL);
	g_free(self->description);
	self->description = display_line(description, 512);
}

/**
 * lattice_widget_field_set_placeholder:
 * @self: a #LatticeWidgetField
 * @placeholder: (nullable): grey text in an empty entry
 *
 * Sets the placeholder.
 */
void
lattice_widget_field_set_placeholder(
	LatticeWidgetField *self,
	const gchar        *placeholder
){
	g_return_if_fail(self != NULL);
	g_free(self->placeholder);
	self->placeholder = display_line(placeholder, 256);
}

/**
 * lattice_widget_field_set_default:
 * @self: a #LatticeWidgetField
 * @value: (nullable): the default; must pass lattice_widget_field_check()
 * @error: return location for a #GError, or %NULL
 *
 * Sets the value a new widget starts with.  Set the choices or the range
 * first: the default is checked against them.
 *
 * Returns: %TRUE if it was valid
 */
gboolean
lattice_widget_field_set_default(
	LatticeWidgetField  *self,
	const gchar         *value,
	GError             **error
){
	g_autofree gchar *normalized = NULL;

	g_return_val_if_fail(self != NULL, FALSE);
	if (value != NULL && !lattice_widget_field_check(self, value, &normalized, error))
		return FALSE;
	g_free(self->default_value);
	self->default_value = g_steal_pointer(&normalized);
	return TRUE;
}

/**
 * lattice_widget_field_set_choices:
 * @self: a choice #LatticeWidgetField
 * @choices: (array zero-terminated=1): the choices (at most 32, each one
 *   line of at most 128 bytes)
 *
 * Sets the choices; the first is the default unless one is set.
 */
void
lattice_widget_field_set_choices(
	LatticeWidgetField  *self,
	const gchar * const *choices
){
	GStrvBuilder *builder;
	guint i;

	g_return_if_fail(self != NULL);
	builder = g_strv_builder_new();
	for (i = 0; choices != NULL && choices[i] != NULL && i < 32; i++)
	{
		g_autofree gchar *choice = display_line(choices[i], 128);

		g_strv_builder_add(builder, choice);
	}
	g_strfreev(self->choices);
	self->choices = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	if ((self->default_value == NULL || !g_strv_contains((const gchar * const *)self->choices, self->default_value)) &&
	    self->choices[0] != NULL)
	{
		g_free(self->default_value);
		self->default_value = g_strdup(self->choices[0]);
	}
}

/**
 * lattice_widget_field_set_range:
 * @self: an integer #LatticeWidgetField
 * @min: the smallest value
 * @max: the largest value (at least @min)
 *
 * Sets the range an integer must fall in.
 */
void
lattice_widget_field_set_range(
	LatticeWidgetField *self,
	gint64              min,
	gint64              max
){
	g_return_if_fail(self != NULL);
	g_return_if_fail(min <= max);
	self->min = min;
	self->max = max;
}

/**
 * lattice_widget_field_get_key:
 * @self: a #LatticeWidgetField
 *
 * Returns: the key
 */
const gchar *
lattice_widget_field_get_key(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->key;
}

/**
 * lattice_widget_field_get_field_type:
 * @self: a #LatticeWidgetField
 *
 * Returns: the kind of value
 */
LatticeWidgetFieldType
lattice_widget_field_get_field_type(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, LATTICE_WIDGET_FIELD_TEXT);
	return self->type;
}

/**
 * lattice_widget_field_get_label:
 * @self: a #LatticeWidgetField
 *
 * Returns: the label
 */
const gchar *
lattice_widget_field_get_label(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->label;
}

/**
 * lattice_widget_field_get_description:
 * @self: a #LatticeWidgetField
 *
 * Returns: (nullable): the help text
 */
const gchar *
lattice_widget_field_get_description(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->description;
}

/**
 * lattice_widget_field_get_placeholder:
 * @self: a #LatticeWidgetField
 *
 * Returns: (nullable): the placeholder
 */
const gchar *
lattice_widget_field_get_placeholder(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->placeholder;
}

/**
 * lattice_widget_field_get_default:
 * @self: a #LatticeWidgetField
 *
 * Returns: (nullable): the default value
 */
const gchar *
lattice_widget_field_get_default(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->default_value;
}

/**
 * lattice_widget_field_get_choices:
 * @self: a #LatticeWidgetField
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   choices of a choice field
 */
const gchar * const *
lattice_widget_field_get_choices(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->choices;
}

/**
 * lattice_widget_field_get_min:
 * @self: a #LatticeWidgetField
 *
 * Returns: the smallest integer value
 */
gint64
lattice_widget_field_get_min(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->min;
}

/**
 * lattice_widget_field_get_max:
 * @self: a #LatticeWidgetField
 *
 * Returns: the largest integer value
 */
gint64
lattice_widget_field_get_max(
	LatticeWidgetField *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->max;
}

/**
 * lattice_widget_field_check:
 * @self: a #LatticeWidgetField
 * @value: a value from the user or the synced layout
 * @normalized: (out) (optional) (transfer full): the value as stored
 *   (an integer without leading zeros, a toggle as "true"/"false")
 * @error: return location for a #GError, or %NULL
 *
 * Checks a value: valid UTF-8, at most %LATTICE_WIDGET_FIELD_VALUE_MAX
 * bytes; one line except for a query (which may span lines); one of the
 * choices; "true"/"false" (also "yes"/"no", "on"/"off", "1"/"0") for a
 * toggle; a whole number in range; an https:// URL with a host.  A bad
 * value is %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE if @value is valid
 */
gboolean
lattice_widget_field_check(
	LatticeWidgetField  *self,
	const gchar         *value,
	gchar              **normalized,
	GError             **error
){
	const gchar *p;
	gsize len;

	if (normalized != NULL)
		*normalized = NULL;
	g_return_val_if_fail(self != NULL, FALSE);

	/* bounded text without control characters (newlines and tabs only in a query) */
	len = value != NULL ? strlen(value) : 0;
	if (value == NULL || len > LATTICE_WIDGET_FIELD_VALUE_MAX || !g_utf8_validate(value, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: not text of at most %u bytes", self->label,
		            LATTICE_WIDGET_FIELD_VALUE_MAX);
		return FALSE;
	}
	for (p = value; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (self->type == LATTICE_WIDGET_FIELD_QUERY && (c == '\n' || c == '\t'))
			continue;
		if (g_unichar_iscntrl(c))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: must be one line", self->label);
			return FALSE;
		}
	}

	switch (self->type)
	{
	case LATTICE_WIDGET_FIELD_CHOICE:
		if (self->choices == NULL || !g_strv_contains((const gchar * const *)self->choices, value))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: not one of the choices", self->label);
			return FALSE;
		}
		break;
	case LATTICE_WIDGET_FIELD_TOGGLE:
		if (g_ascii_strcasecmp(value, "true") == 0 || g_ascii_strcasecmp(value, "yes") == 0 ||
		    g_ascii_strcasecmp(value, "on") == 0 || strcmp(value, "1") == 0)
			value = "true";
		else if (g_ascii_strcasecmp(value, "false") == 0 || g_ascii_strcasecmp(value, "no") == 0 ||
		         g_ascii_strcasecmp(value, "off") == 0 || strcmp(value, "0") == 0)
			value = "false";
		else
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: must be true or false", self->label);
			return FALSE;
		}
		break;
	case LATTICE_WIDGET_FIELD_INT:
	{
		gint64 number;

		if (!g_ascii_string_to_signed(value, 10, self->min, self->max, &number, NULL))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			            "%s: must be a whole number from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT, self->label,
			            self->min, self->max);
			return FALSE;
		}
		if (normalized != NULL)
			*normalized = g_strdup_printf("%" G_GINT64_FORMAT, number);
		return TRUE;
	}
	case LATTICE_WIDGET_FIELD_URL:
	{
		g_autoptr(GUri) uri = value[0] != '\0' ? g_uri_parse(value, G_URI_FLAGS_NONE, NULL) : NULL;

		if (value[0] != '\0' && (uri == NULL || g_strcmp0(g_uri_get_scheme(uri), "https") != 0 ||
		                         g_uri_get_host(uri) == NULL || g_uri_get_host(uri)[0] == '\0' ||
		                         strchr(value, ' ') != NULL))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: must be an https:// URL", self->label);
			return FALSE;
		}
		break;
	}
	case LATTICE_WIDGET_FIELD_TEXT:
	case LATTICE_WIDGET_FIELD_QUERY:
	default:
		break;
	}
	if (normalized != NULL)
		*normalized = g_strdup(value);
	return TRUE;
}

/* ── LatticeWidgetType ───────────────────────────────────────────────── */

struct _LatticeWidgetType
{
	GObject               parent_instance;
	gchar                *id;
	gchar                *name;
	gchar                *description;
	gchar                *icon;
	gchar                *source;
	LatticeWidgetContext  contexts;
	guint                 default_refresh;
	guint                 min_refresh;
	guint                 width;
	guint                 height;
	GPtrArray            *fields;  /* LatticeWidgetField */
};

G_DEFINE_FINAL_TYPE(LatticeWidgetType, lattice_widget_type, G_TYPE_OBJECT)

static void
lattice_widget_type_finalize(
	GObject *object
){
	LatticeWidgetType *self = LATTICE_WIDGET_TYPE(object);

	g_free(self->id);
	g_free(self->name);
	g_free(self->description);
	g_free(self->icon);
	g_free(self->source);
	g_ptr_array_unref(self->fields);
	G_OBJECT_CLASS(lattice_widget_type_parent_class)->finalize(object);
}

static void
lattice_widget_type_class_init(
	LatticeWidgetTypeClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_widget_type_finalize;
}

static void
lattice_widget_type_init(
	LatticeWidgetType *self
){
	self->fields = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_widget_field_unref);
	self->default_refresh = 300;
	self->min_refresh = 60;
	self->width = 1;
	self->height = 1;
}

/**
 * lattice_widget_type_validate_id:
 * @id: a widget type id
 * @error: return location for a #GError, or %NULL
 *
 * Whether @id is a widget type id: `[a-z0-9._-]`, 3 to 128 bytes, with a
 * `.` between a namespace and a name ("lql.query", "matrix.inbox",
 * "plugin.feed.headlines").
 *
 * Returns: %TRUE if valid
 */
gboolean
lattice_widget_type_validate_id(
	const gchar  *id,
	GError      **error
){
	const gchar *p;
	gsize len;

	len = id != NULL ? strlen(id) : 0;
	if (len < 3 || len > 128 || id[0] == '.' || id[len - 1] == '.' || strchr(id, '.') == NULL)
		goto bad;
	for (p = id; *p != '\0'; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '.' && *p != '_' && *p != '-')
			goto bad;
	}
	return TRUE;
bad:
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "\"%s\" is not a widget type id",
	            id != NULL ? id : "");
	return FALSE;
}

/**
 * lattice_widget_type_new:
 * @id: the type id (lattice_widget_type_validate_id())
 * @name: what the "Add widget" list calls it
 * @description: (nullable): one line about it
 * @contexts: where it may be placed (at least one)
 * @error: return location for a #GError, or %NULL
 *
 * A widget type: refreshes every 300 s (at least every 60 s), 1×1 cells,
 * no settings, until set otherwise.
 *
 * Returns: (transfer full) (nullable): the type, or %NULL on error
 */
LatticeWidgetType *
lattice_widget_type_new(
	const gchar           *id,
	const gchar           *name,
	const gchar           *description,
	LatticeWidgetContext   contexts,
	GError               **error
){
	LatticeWidgetType *self;

	if (!lattice_widget_type_validate_id(id, error))
		return NULL;
	if ((contexts & (LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM)) == 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: a widget must fit somewhere", id);
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_WIDGET_TYPE, NULL);
	self->id = g_strdup(id);
	self->name = display_line(name != NULL && name[0] != '\0' ? name : id, 128);
	self->description = display_line(description, 512);
	self->contexts = contexts & (LATTICE_WIDGET_CONTEXT_DASHBOARD | LATTICE_WIDGET_CONTEXT_ROOM);
	return self;
}

/**
 * lattice_widget_type_set_icon:
 * @self: a #LatticeWidgetType
 * @icon: (nullable): a symbolic icon name (`[a-z0-9-]`); others dropped
 *
 * Sets the icon.
 */
void
lattice_widget_type_set_icon(
	LatticeWidgetType *self,
	const gchar       *icon
){
	const gchar *p;
	gboolean ok = icon != NULL && icon[0] != '\0' && strlen(icon) <= 64;

	g_return_if_fail(LATTICE_IS_WIDGET_TYPE(self));
	for (p = icon; ok && *p != '\0'; p++)
		ok = g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '-';
	g_free(self->icon);
	self->icon = ok ? g_strdup(icon) : NULL;
}

/**
 * lattice_widget_type_set_refresh:
 * @self: a #LatticeWidgetType
 * @default_seconds: how often a new widget refreshes (0: never on its own)
 * @min_seconds: the shortest interval the user may pick
 *
 * Sets the refresh intervals.  Both are clamped to
 * %LATTICE_WIDGET_MIN_REFRESH .. %LATTICE_WIDGET_MAX_REFRESH (a default of
 * 0 stays 0), and the default is never below the minimum.
 */
void
lattice_widget_type_set_refresh(
	LatticeWidgetType *self,
	guint              default_seconds,
	guint              min_seconds
){
	g_return_if_fail(LATTICE_IS_WIDGET_TYPE(self));
	self->min_refresh = CLAMP(min_seconds, LATTICE_WIDGET_MIN_REFRESH, LATTICE_WIDGET_MAX_REFRESH);
	if (default_seconds == 0)
		self->default_refresh = 0;
	else
		self->default_refresh = CLAMP(MAX(default_seconds, self->min_refresh), LATTICE_WIDGET_MIN_REFRESH,
		                              LATTICE_WIDGET_MAX_REFRESH);
}

/**
 * lattice_widget_type_set_size:
 * @self: a #LatticeWidgetType
 * @width: grid columns a new widget takes (1 .. %LATTICE_WIDGET_MAX_SPAN)
 * @height: grid rows (1 .. %LATTICE_WIDGET_MAX_SPAN)
 *
 * Sets the default size on a dashboard.
 */
void
lattice_widget_type_set_size(
	LatticeWidgetType *self,
	guint              width,
	guint              height
){
	g_return_if_fail(LATTICE_IS_WIDGET_TYPE(self));
	self->width = CLAMP(width, 1, LATTICE_WIDGET_MAX_SPAN);
	self->height = CLAMP(height, 1, LATTICE_WIDGET_MAX_SPAN);
}

/**
 * lattice_widget_type_set_source:
 * @self: a #LatticeWidgetType
 * @source: (nullable): who provides it ("Built in", a plugin's name)
 *
 * Sets the provider's name, shown in the "Add widget" list.
 */
void
lattice_widget_type_set_source(
	LatticeWidgetType *self,
	const gchar       *source
){
	g_return_if_fail(LATTICE_IS_WIDGET_TYPE(self));
	g_free(self->source);
	self->source = display_line(source, 128);
}

/**
 * lattice_widget_type_add_field:
 * @self: a #LatticeWidgetType
 * @field: a setting
 *
 * Adds a setting.  A second field with the same key, or more than
 * %LATTICE_WIDGET_TYPE_MAX_FIELDS, is refused.
 *
 * Returns: %TRUE if it was added
 */
gboolean
lattice_widget_type_add_field(
	LatticeWidgetType  *self,
	LatticeWidgetField *field
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), FALSE);
	g_return_val_if_fail(field != NULL, FALSE);
	if (self->fields->len >= LATTICE_WIDGET_TYPE_MAX_FIELDS ||
	    lattice_widget_type_lookup_field(self, lattice_widget_field_get_key(field)) != NULL)
		return FALSE;
	g_ptr_array_add(self->fields, lattice_widget_field_ref(field));
	return TRUE;
}

/**
 * lattice_widget_type_get_id:
 * @self: a #LatticeWidgetType
 *
 * Returns: the id
 */
const gchar *
lattice_widget_type_get_id(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return self->id;
}

/**
 * lattice_widget_type_get_name:
 * @self: a #LatticeWidgetType
 *
 * Returns: the name
 */
const gchar *
lattice_widget_type_get_name(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return self->name;
}

/**
 * lattice_widget_type_get_description:
 * @self: a #LatticeWidgetType
 *
 * Returns: (nullable): the description
 */
const gchar *
lattice_widget_type_get_description(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return self->description;
}

/**
 * lattice_widget_type_get_icon:
 * @self: a #LatticeWidgetType
 *
 * Returns: (nullable): the symbolic icon name
 */
const gchar *
lattice_widget_type_get_icon(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return self->icon;
}

/**
 * lattice_widget_type_get_source:
 * @self: a #LatticeWidgetType
 *
 * Returns: (nullable): who provides it
 */
const gchar *
lattice_widget_type_get_source(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return self->source;
}

/**
 * lattice_widget_type_get_contexts:
 * @self: a #LatticeWidgetType
 *
 * Returns: where it may be placed
 */
LatticeWidgetContext
lattice_widget_type_get_contexts(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), 0);
	return self->contexts;
}

/**
 * lattice_widget_type_get_default_refresh:
 * @self: a #LatticeWidgetType
 *
 * Returns: seconds between refreshes of a new widget (0: never)
 */
guint
lattice_widget_type_get_default_refresh(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), 0);
	return self->default_refresh;
}

/**
 * lattice_widget_type_get_min_refresh:
 * @self: a #LatticeWidgetType
 *
 * Returns: the shortest refresh interval allowed, in seconds
 */
guint
lattice_widget_type_get_min_refresh(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), LATTICE_WIDGET_MIN_REFRESH);
	return self->min_refresh;
}

/**
 * lattice_widget_type_get_default_width:
 * @self: a #LatticeWidgetType
 *
 * Returns: grid columns a new widget takes
 */
guint
lattice_widget_type_get_default_width(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), 1);
	return self->width;
}

/**
 * lattice_widget_type_get_default_height:
 * @self: a #LatticeWidgetType
 *
 * Returns: grid rows a new widget takes
 */
guint
lattice_widget_type_get_default_height(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), 1);
	return self->height;
}

/**
 * lattice_widget_type_get_n_fields:
 * @self: a #LatticeWidgetType
 *
 * Returns: how many settings
 */
guint
lattice_widget_type_get_n_fields(
	LatticeWidgetType *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), 0);
	return self->fields->len;
}

/**
 * lattice_widget_type_get_field:
 * @self: a #LatticeWidgetType
 * @index: a setting, in form order
 *
 * Returns: (transfer none) (nullable): the setting, or %NULL out of range
 */
LatticeWidgetField *
lattice_widget_type_get_field(
	LatticeWidgetType *self,
	guint              index
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	return index < self->fields->len ? g_ptr_array_index(self->fields, index) : NULL;
}

/**
 * lattice_widget_type_lookup_field:
 * @self: a #LatticeWidgetType
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): the setting, or %NULL
 */
LatticeWidgetField *
lattice_widget_type_lookup_field(
	LatticeWidgetType *self,
	const gchar       *key
){
	guint i;

	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	for (i = 0; key != NULL && i < self->fields->len; i++)
	{
		LatticeWidgetField *field = g_ptr_array_index(self->fields, i);

		if (strcmp(field->key, key) == 0)
			return field;
	}
	return NULL;
}

/**
 * lattice_widget_type_check_config:
 * @self: a #LatticeWidgetType
 * @config: (nullable) (element-type utf8 utf8): setting values by key
 * @error: return location for a #GError, or %NULL
 *
 * Checks a widget's configuration against the type's settings and fills
 * in the defaults.  Keys the type does not declare are dropped (the type
 * may have changed since the layout was saved); a value that does not
 * pass lattice_widget_field_check() is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable) (element-type utf8 utf8): the
 *   checked configuration, or %NULL on error
 */
GHashTable *
lattice_widget_type_check_config(
	LatticeWidgetType  *self,
	GHashTable         *config,
	GError            **error
){
	g_autoptr(GHashTable) out = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_WIDGET_TYPE(self), NULL);
	out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (i = 0; i < self->fields->len; i++)
	{
		LatticeWidgetField *field = g_ptr_array_index(self->fields, i);
		const gchar *value = config != NULL ? g_hash_table_lookup(config, field->key) : NULL;
		gchar *normalized = NULL;

		if (value == NULL)
		{
			if (field->default_value != NULL)
				g_hash_table_insert(out, g_strdup(field->key), g_strdup(field->default_value));
			continue;
		}
		if (!lattice_widget_field_check(field, value, &normalized, error))
			return NULL;
		g_hash_table_insert(out, g_strdup(field->key), normalized);
	}
	return g_steal_pointer(&out);
}
