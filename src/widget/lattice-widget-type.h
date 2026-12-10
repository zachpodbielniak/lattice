/* lattice-widget-type.h - one kind of widget and its settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_TYPE_H
#define LATTICE_WIDGET_TYPE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* the most settings one widget type declares */
#define LATTICE_WIDGET_TYPE_MAX_FIELDS (16)

/* the longest setting value, in bytes (an LQL query is the long one) */
#define LATTICE_WIDGET_FIELD_VALUE_MAX (4096)

/* the shortest refresh interval any widget may ask for, in seconds */
#define LATTICE_WIDGET_MIN_REFRESH (15)

/* the longest refresh interval, in seconds (a day) */
#define LATTICE_WIDGET_MAX_REFRESH (86400)

/* the widest and tallest a widget may be, in grid cells */
#define LATTICE_WIDGET_MAX_SPAN (12)

/**
 * LatticeWidgetContext:
 * @LATTICE_WIDGET_CONTEXT_DASHBOARD: the widget can sit on a dashboard
 * @LATTICE_WIDGET_CONTEXT_ROOM: the widget can sit in a room's sidebar
 *   (it is given the room)
 *
 * Where a widget type can be placed.  Values are append-only.
 */
typedef enum /*< flags >*/
{
	LATTICE_WIDGET_CONTEXT_DASHBOARD = 1 << 0,
	LATTICE_WIDGET_CONTEXT_ROOM = 1 << 1
} LatticeWidgetContext;

GType
lattice_widget_context_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_WIDGET_CONTEXT (lattice_widget_context_get_type ())

/**
 * LatticeWidgetFieldType:
 * @LATTICE_WIDGET_FIELD_TEXT: one line of text
 * @LATTICE_WIDGET_FIELD_CHOICE: one of a list of choices
 * @LATTICE_WIDGET_FIELD_TOGGLE: "true" or "false"
 * @LATTICE_WIDGET_FIELD_INT: a whole number in a range
 * @LATTICE_WIDGET_FIELD_QUERY: an LQL query (frontends offer the query
 *   editor: checking, completion, highlighting)
 * @LATTICE_WIDGET_FIELD_URL: an https:// URL
 *
 * The kind of value a widget setting holds.  Values are append-only.
 */
typedef enum
{
	LATTICE_WIDGET_FIELD_TEXT,
	LATTICE_WIDGET_FIELD_CHOICE,
	LATTICE_WIDGET_FIELD_TOGGLE,
	LATTICE_WIDGET_FIELD_INT,
	LATTICE_WIDGET_FIELD_QUERY,
	LATTICE_WIDGET_FIELD_URL
} LatticeWidgetFieldType;

GType
lattice_widget_field_type_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_WIDGET_FIELD_TYPE (lattice_widget_field_type_get_type ())

/* ── LatticeWidgetField ──────────────────────────────────────────────── */

#define LATTICE_TYPE_WIDGET_FIELD (lattice_widget_field_get_type ())

typedef struct _LatticeWidgetField LatticeWidgetField;

GType
lattice_widget_field_get_type(void) G_GNUC_CONST;

LatticeWidgetField *
lattice_widget_field_new(
	const gchar            *key,
	LatticeWidgetFieldType  type,
	const gchar            *label,
	GError                **error
);

LatticeWidgetField *
lattice_widget_field_ref(
	LatticeWidgetField *self
);

void
lattice_widget_field_unref(
	LatticeWidgetField *self
);

void
lattice_widget_field_set_description(
	LatticeWidgetField *self,
	const gchar        *description
);

void
lattice_widget_field_set_placeholder(
	LatticeWidgetField *self,
	const gchar        *placeholder
);

gboolean
lattice_widget_field_set_default(
	LatticeWidgetField  *self,
	const gchar         *value,
	GError             **error
);

void
lattice_widget_field_set_choices(
	LatticeWidgetField  *self,
	const gchar * const *choices
);

void
lattice_widget_field_set_range(
	LatticeWidgetField *self,
	gint64              min,
	gint64              max
);

const gchar *
lattice_widget_field_get_key(
	LatticeWidgetField *self
);

LatticeWidgetFieldType
lattice_widget_field_get_field_type(
	LatticeWidgetField *self
);

const gchar *
lattice_widget_field_get_label(
	LatticeWidgetField *self
);

const gchar *
lattice_widget_field_get_description(
	LatticeWidgetField *self
);

const gchar *
lattice_widget_field_get_placeholder(
	LatticeWidgetField *self
);

const gchar *
lattice_widget_field_get_default(
	LatticeWidgetField *self
);

const gchar * const *
lattice_widget_field_get_choices(
	LatticeWidgetField *self
);

gint64
lattice_widget_field_get_min(
	LatticeWidgetField *self
);

gint64
lattice_widget_field_get_max(
	LatticeWidgetField *self
);

gboolean
lattice_widget_field_check(
	LatticeWidgetField  *self,
	const gchar         *value,
	gchar              **normalized,
	GError             **error
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeWidgetField, lattice_widget_field_unref)

/* ── LatticeWidgetType ───────────────────────────────────────────────── */

#define LATTICE_TYPE_WIDGET_TYPE (lattice_widget_type_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWidgetType, lattice_widget_type, LATTICE, WIDGET_TYPE, GObject)

LatticeWidgetType *
lattice_widget_type_new(
	const gchar           *id,
	const gchar           *name,
	const gchar           *description,
	LatticeWidgetContext   contexts,
	GError               **error
);

gboolean
lattice_widget_type_validate_id(
	const gchar  *id,
	GError      **error
);

void
lattice_widget_type_set_icon(
	LatticeWidgetType *self,
	const gchar       *icon
);

void
lattice_widget_type_set_refresh(
	LatticeWidgetType *self,
	guint              default_seconds,
	guint              min_seconds
);

void
lattice_widget_type_set_size(
	LatticeWidgetType *self,
	guint              width,
	guint              height
);

void
lattice_widget_type_set_source(
	LatticeWidgetType *self,
	const gchar       *source
);

gboolean
lattice_widget_type_add_field(
	LatticeWidgetType  *self,
	LatticeWidgetField *field
);

const gchar *
lattice_widget_type_get_id(
	LatticeWidgetType *self
);

const gchar *
lattice_widget_type_get_name(
	LatticeWidgetType *self
);

const gchar *
lattice_widget_type_get_description(
	LatticeWidgetType *self
);

const gchar *
lattice_widget_type_get_icon(
	LatticeWidgetType *self
);

const gchar *
lattice_widget_type_get_source(
	LatticeWidgetType *self
);

LatticeWidgetContext
lattice_widget_type_get_contexts(
	LatticeWidgetType *self
);

guint
lattice_widget_type_get_default_refresh(
	LatticeWidgetType *self
);

guint
lattice_widget_type_get_min_refresh(
	LatticeWidgetType *self
);

guint
lattice_widget_type_get_default_width(
	LatticeWidgetType *self
);

guint
lattice_widget_type_get_default_height(
	LatticeWidgetType *self
);

guint
lattice_widget_type_get_n_fields(
	LatticeWidgetType *self
);

LatticeWidgetField *
lattice_widget_type_get_field(
	LatticeWidgetType *self,
	guint              index
);

LatticeWidgetField *
lattice_widget_type_lookup_field(
	LatticeWidgetType *self,
	const gchar       *key
);

GHashTable *
lattice_widget_type_check_config(
	LatticeWidgetType  *self,
	GHashTable         *config,
	GError            **error
);

G_END_DECLS

#endif /* LATTICE_WIDGET_TYPE_H */
