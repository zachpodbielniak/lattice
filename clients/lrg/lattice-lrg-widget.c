/* lattice-lrg-widget.c - widgets: what is on them, their page, their settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A widget (LatticeWidgetInstance) shows text, a number, rows, a table, a
 * chart or a bar.  It is drawn on a card of the dashboard, as much of it as
 * fits, and whole on a page of its own; a room's files, polls and extensions
 * are such pages, too.
 *
 * All of it is a plugin's, a feed's or somebody's words: plain text.  What a
 * row does is the library's LatticeWidgetAction: a link opens only after the
 * whole of it was shown, and a plugin's action goes to that plugin alone.
 *
 * A widget refreshes only while it is told that somebody sees it.
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* ── what a row does ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeWidgetInstance *widget;
	LatticeWidgetAction   *action;
} Doing;

static void
on_link(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autofree gchar *uri = user_data;

	if (yes)
		lattice_lrg_open_uri(self, uri);
}

/* The rest happens when the click is over: it may take the widget away. */
static gboolean
on_doing(
	gpointer user_data
){
	Doing *d = user_data;
	LatticeLrgBackend *self = d->self;
	g_autoptr(GError) error = NULL;

	if (self->app != NULL && !lattice_lrg_is_locked(self))
	{
		switch (lattice_widget_action_get_kind(d->action))
		{
		case LATTICE_WIDGET_ACTION_OPEN_ROOM:
			lattice_lrg_close_forms(self);
			if (lattice_room_list_model_lookup(self->rooms, lattice_widget_action_get_room_id(d->action)) == NULL)
				lattice_lrg_set_status(self, "That room is not in your list");
			else
				lattice_lrg_open_room(self, lattice_widget_action_get_room_id(d->action));
			break;
		case LATTICE_WIDGET_ACTION_OPEN_EVENT:
			lattice_lrg_close_forms(self);
			lattice_lrg_reveal_event(self, lattice_widget_action_get_room_id(d->action), lattice_widget_action_get_event_id(d->action));
			break;
		case LATTICE_WIDGET_ACTION_OPEN_URI:
		{
			g_autofree gchar *text = lattice_widget_action_describe(d->action);

			lattice_lrg_ask_text(self, "Open this link?", text, "Open", on_link, g_strdup(lattice_widget_action_get_uri(d->action)),
			                     g_free);
			break;
		}
		case LATTICE_WIDGET_ACTION_RUN_COMMAND:
			lattice_lrg_close_forms(self);
			(void)lattice_commands_run(self->commands, lattice_widget_action_get_command(d->action));
			break;
		case LATTICE_WIDGET_ACTION_PLUGIN:
		default:
			if (!lattice_widget_instance_activate(d->widget, d->action, &error))
				lattice_lrg_set_status(self, error->message);
			break;
		}
	}
	lattice_widget_action_unref(d->action);
	g_object_unref(d->widget);
	g_object_unref(d->self);
	g_free(d);
	return G_SOURCE_REMOVE;
}

void
lattice_lrg_widget_do(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeWidgetAction   *action
){
	Doing *d;

	if (action == NULL)
		return;
	d = g_new0(Doing, 1);
	d->self = g_object_ref(self);
	d->widget = g_object_ref(widget);
	d->action = lattice_widget_action_ref(action);
	g_idle_add(on_doing, d);
}

/* What the @index-th thing on it does, or NULL. */
LatticeWidgetAction *
lattice_lrg_widget_action_at(
	LatticeWidgetInstance *widget,
	guint                  index
){
	LatticeWidgetData *data = lattice_widget_instance_get_data(widget);

	if (data == NULL)
		return NULL;
	if (lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_TABLE)
		return index < lattice_widget_data_get_n_rows(data) ? lattice_widget_data_get_row_action(data, index) : NULL;
	return index < lattice_widget_data_get_n_items(data)
	       ? lattice_widget_item_get_action(lattice_widget_data_get_item(data, index)) : NULL;
}

/* ── on a card ────────────────────────────────────────────────────────── */

/* What is at the right of a row: its value, its badge, or when it was. */
static gchar *
beside(
	LatticeWidgetItem *item
){
	if (lattice_widget_item_get_value(item) != NULL)
		return g_strdup(lattice_widget_item_get_value(item));
	if (lattice_widget_item_get_badge(item) != NULL)
		return g_strdup(lattice_widget_item_get_badge(item));
	if (lattice_widget_item_get_time(item) > 0)
		return lattice_text_relative_label(lattice_widget_item_get_time(item), g_get_real_time() / G_USEC_PER_SEC);
	return NULL;
}

/* What a widget without data has to say. */
static gchar *
trouble(
	LatticeWidgetInstance *widget
){
	if (lattice_widget_instance_get_state(widget) == LATTICE_WIDGET_STATE_UNAVAILABLE)
		return g_strdup_printf("%s is not available here. Its plugin may be off, missing on this computer, or not allowed to show "
		                       "widgets.", lattice_widget_instance_get_type_id(widget));
	if (lattice_widget_instance_get_error(widget) != NULL)
		return g_strdup(lattice_widget_instance_get_error(widget));
	return g_strdup("Loading\xe2\x80\xa6");
}

/*
 * lattice_lrg_paint_widget:
 *
 * As much of @widget as fits.  A row that does something is a hit of
 * @hit_id whose text is the widget's id, a space, and the row's number.
 */
void
lattice_lrg_paint_widget(
	LatticeLrgView        *view,
	LrgPaintList          *list,
	LatticeWidgetInstance *widget,
	gfloat                 x,
	gfloat                 y,
	gfloat                 width,
	gfloat                 height,
	gint                   hit_id
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	LatticeWidgetData *data = lattice_widget_instance_get_data(widget);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	g_autofree gchar *text = NULL;
	const gchar *footer = data != NULL ? lattice_widget_data_get_footer(data) : NULL;
	gfloat bottom = y + height;
	guint i;

	lrg_paint_list_push_clip(list, x, y, width, height);
	if (footer != NULL && height > 60.0f)
	{
		lattice_lrg_paint_label(self, list, footer, x, bottom - 16.0f, width, 11.5f, LRG_FACE_REGULAR, &dim);
		bottom -= 22.0f;
	}
	if (data == NULL)
		text = trouble(widget);
	else
		switch (lattice_widget_data_get_kind(data))
		{
		case LATTICE_WIDGET_DATA_STAT:
		{
			const gchar *delta = lattice_widget_data_get_stat_delta(data);
			gint trend = lattice_widget_data_get_stat_trend(data);
			GrlColor c = lattice_lrg_color(trend > 0 ? p->success : trend < 0 ? p->error : p->dim, 1.0);
			gfloat w = lattice_lrg_paint_label(self, list, lattice_widget_data_get_text(data), x, y + 6.0f, width, 34.0f, LRG_FACE_BOLD,
			                                   &hot);

			if (delta != NULL)
				lattice_lrg_paint_label(self, list, delta, x + w + 10.0f, y + 24.0f, width - w - 10.0f, 13.0f, LRG_FACE_BOLD, &c);
			if (lattice_widget_data_get_stat_label(data) != NULL)
				lattice_lrg_paint_label(self, list, lattice_widget_data_get_stat_label(data), x, y + 52.0f, width, 13.0f, LRG_FACE_REGULAR,
				                        &dim);
			break;
		}
		case LATTICE_WIDGET_DATA_LIST:
		case LATTICE_WIDGET_DATA_KEY_VALUE:
		case LATTICE_WIDGET_DATA_LINKS:
		{
			gfloat at = y;
			guint n = lattice_widget_data_get_n_items(data);

			for (i = 0; i < n; i++)
			{
				LatticeWidgetItem *item = lattice_widget_data_get_item(data, i);
				const gchar *under = lattice_widget_item_get_subtitle(item);
				gfloat h = under != NULL ? 40.0f : 26.0f;
				g_autofree gchar *right = beside(item);
				g_autofree gchar *hit = g_strdup_printf("%s %u", lattice_widget_instance_get_id(widget), i);
				gfloat w = right != NULL ? MIN(width * 0.5f, lattice_lrg_label_width(self, right, 12.0f, LRG_FACE_REGULAR)) : 0.0f;

				/* never half a row: how many more there are */
				if (at + h > bottom || (i + 1 < n && at + h + 18.0f > bottom))
				{
					g_autofree gchar *more = g_strdup_printf("%u more", n - i);

					if (bottom - at > 12.0f)
						lattice_lrg_paint_label(self, list, more, x, at + 1.0f, width, 11.5f, LRG_FACE_REGULAR, &dim);
					break;
				}
				if (lattice_widget_item_get_action(item) != NULL &&
				    lattice_lrg_view_hit(view, x - 6.0f, at, width + 12.0f, h - 2.0f, hit_id, hit))
					lattice_lrg_paint_selection(self, list, x - 6.0f, at, width + 12.0f, h - 2.0f, 0.4);
				lattice_lrg_paint_label(self, list, lattice_widget_item_get_title(item), x, at + 4.0f, width - w - 10.0f, 13.5f,
				                        under != NULL ? LRG_FACE_BOLD : LRG_FACE_REGULAR, &fg);
				if (right != NULL)
					lattice_lrg_paint_label(self, list, right, x + width - w, at + 5.0f, w + 1.0f, 12.0f, LRG_FACE_REGULAR, &hot);
				if (under != NULL)
					lattice_lrg_paint_label(self, list, under, x, at + 21.0f, width, 12.0f, LRG_FACE_REGULAR, &dim);
				at += h;
			}
			break;
		}
		case LATTICE_WIDGET_DATA_TABLE:
		{
			guint cols = lattice_widget_data_get_n_columns(data);
			guint rows = lattice_widget_data_get_n_rows(data);
			gfloat w = cols > 0 ? width / (gfloat)cols : width;
			guint c;

			for (c = 0; c < cols; c++)
				lattice_lrg_paint_label(self, list, lattice_widget_data_get_column(data, c), x + (gfloat)c * w, y + 2.0f, w - 8.0f, 12.0f,
				                        LRG_FACE_BOLD, &hot);
			for (i = 0; i < rows && y + 24.0f + (gfloat)(i + 1) * 22.0f <= bottom; i++)
			{
				gfloat at = y + 24.0f + (gfloat)i * 22.0f;
				g_autofree gchar *hit = g_strdup_printf("%s %u", lattice_widget_instance_get_id(widget), i);

				if (lattice_widget_data_get_row_action(data, i) != NULL &&
				    lattice_lrg_view_hit(view, x - 6.0f, at, width + 12.0f, 21.0f, hit_id, hit))
					lattice_lrg_paint_selection(self, list, x - 6.0f, at, width + 12.0f, 21.0f, 0.4);
				for (c = 0; c < cols; c++)
					lattice_lrg_paint_label(self, list, lattice_widget_data_get_cell(data, i, c), x + (gfloat)c * w, at + 3.0f, w - 8.0f,
					                        12.5f, LRG_FACE_REGULAR, &fg);
			}
			break;
		}
		case LATTICE_WIDGET_DATA_CHART:
			lattice_lrg_paint_chart(self, list, data, x, y + 4.0f, width, bottom - y - 4.0f);
			break;
		case LATTICE_WIDGET_DATA_PROGRESS:
		{
			gfloat part = (gfloat)CLAMP(lattice_widget_data_get_fraction(data), 0.0, 1.0);
			GrlColor track = lattice_lrg_color(p->dim, 0.3);
			g_autofree gchar *percent = g_strdup_printf("%.0f %%", (gdouble)part * 100.0);

			lattice_lrg_paint_label(self, list, percent, x, y + 4.0f, width, 24.0f, LRG_FACE_BOLD, &hot);
			lrg_paint_list_rect(list, x, y + 40.0f, width, 8.0f, 4.0f, &track);
			lrg_paint_list_rect(list, x, y + 40.0f, MAX(8.0f, width * part), 8.0f, 4.0f, &hot);
			if (lattice_widget_data_get_text(data) != NULL)
				lattice_lrg_paint_label(self, list, lattice_widget_data_get_text(data), x, y + 56.0f, width, 13.0f, LRG_FACE_REGULAR,
				                        &dim);
			break;
		}
		default:
			text = g_strdup(lattice_widget_data_get_text(data));
			break;
		}
	if (text != NULL)
	{
		g_autoptr(LrgTextLayout) layout = lrg_text_layout_new(text);
		gboolean plain = data != NULL && lattice_widget_data_get_kind(data) == LATTICE_WIDGET_DATA_TEXT;

		lrg_text_layout_set_fonts(layout, self->faces[LRG_FACE_REGULAR], self->faces[LRG_FACE_BOLD], NULL, self->faces[LRG_FACE_MONO]);
		lrg_text_layout_set_font_size(layout, 13.5f);
		lrg_text_layout_set_width(layout, width);
		lrg_text_layout_paint(layout, list, x, y + 2.0f, plain ? &fg : &dim);
	}
	lrg_paint_list_pop_clip(list);
}

/* ── a page of one widget ─────────────────────────────────────────────── */

typedef struct
{
	LatticeWidgetInstance *widget;
	gulong                 changed_id;
} WidgetPage;

static void
page_free(
	gpointer data
){
	WidgetPage *p = data;

	g_object_unref(p->widget);
	g_free(p);
}

static void
page_closed(
	LatticeLrgForm *form
){
	WidgetPage *p = form->data;

	g_clear_signal_handler(&p->changed_id, p->widget);
	lattice_widget_instance_set_visible(p->widget, FALSE);
	lattice_lrg_dashboard_forget(form->self, p->widget);
}

static void
page_fill(
	LatticeLrgForm *form
){
	WidgetPage *p = form->data;
	LatticeWidgetData *data = lattice_widget_instance_get_data(p->widget);
	LatticeLrgFormRow *row;
	guint i;
	guint c;

	if (data == NULL)
	{
		g_autofree gchar *text = trouble(p->widget);

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, text, NULL);
	}
	else
		switch (lattice_widget_data_get_kind(data))
		{
		case LATTICE_WIDGET_DATA_LIST:
		case LATTICE_WIDGET_DATA_KEY_VALUE:
		case LATTICE_WIDGET_DATA_LINKS:
			for (i = 0; i < lattice_widget_data_get_n_items(data); i++)
			{
				LatticeWidgetItem *item = lattice_widget_data_get_item(data, i);
				g_autofree gchar *id = g_strdup_printf("at:%u", i);
				g_autofree gchar *right = beside(item);

				lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_widget_item_get_title(item),
				                     lattice_widget_item_get_subtitle(item), right)->enabled = lattice_widget_item_get_action(item) != NULL;
			}
			break;
		case LATTICE_WIDGET_DATA_TABLE:
		{
			guint cols = lattice_widget_data_get_n_columns(data);
			gdouble each = cols > 0 ? 1.0 / (gdouble)cols : 1.0;

			g_array_set_size(form->weights, 0);
			for (c = 0; c < cols; c++)
				g_array_append_val(form->weights, each);
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "columns", NULL, NULL);
			row->height = 30.0;
			for (i = 0; i < lattice_widget_data_get_n_rows(data); i++)
			{
				g_autofree gchar *id = g_strdup_printf("at:%u", i);

				row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, NULL, NULL);
				row->cells = g_new0(gchar *, cols + 1);
				for (c = 0; c < cols; c++)
					row->cells[c] = g_strdup(lattice_widget_data_get_cell(data, i, c) != NULL ? lattice_widget_data_get_cell(data, i, c) : "");
			}
			break;
		}
		case LATTICE_WIDGET_DATA_CHART:
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "whole", NULL, NULL);
			row->height = lattice_lrg_chart_height(data) + 60.0;
			break;
		case LATTICE_WIDGET_DATA_STAT:
		case LATTICE_WIDGET_DATA_PROGRESS:
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "whole", NULL, NULL);
			row->height = 90.0;
			break;
		default:
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, lattice_widget_data_get_text(data), NULL);
			break;
		}
	if (data != NULL && lattice_widget_data_get_footer(data) != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, lattice_widget_data_get_footer(data), NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "refresh", "Look again", NULL,
	                           lattice_widget_instance_get_state(p->widget) == LATTICE_WIDGET_STATE_LOADING ? "Loading\xe2\x80\xa6" : "Refresh");
}

static void
page_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	WidgetPage *p = form->data;
	LatticeWidgetData *data = lattice_widget_instance_get_data(p->widget);
	LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, id);

	if (data == NULL || row == NULL)
		return;
	if (strcmp(id, "whole") == 0)
		lattice_lrg_paint_widget(view, list, p->widget, x, y + 4.0f, width, (gfloat)row->height - 8.0f, -1);
	else
	{
		guint cols = lattice_widget_data_get_n_columns(data);
		g_auto(GStrv) names = g_new0(gchar *, cols + 1);
		GrlColor hot = lattice_lrg_color(view->lattice->palette.highlight, 1.0);
		guint c;

		for (c = 0; c < cols; c++)
			names[c] = g_strdup(lattice_widget_data_get_column(data, c) != NULL ? lattice_widget_data_get_column(data, c) : "");
		lattice_lrg_form_paint_cells(form, list, names, x, y + 6.0f, width, 12.5f, LRG_FACE_BOLD, &hot);
	}
}

static void
page_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	WidgetPage *p = form->data;

	if (strcmp(id, "refresh") == 0)
		lattice_widget_instance_refresh(p->widget);
	else if (g_str_has_prefix(id, "at:"))
		lattice_lrg_widget_do(form->self, p->widget, lattice_lrg_widget_action_at(p->widget, (guint)atoi(id + 3)));
}

static const LatticeLrgFormFuncs page_funcs = {
	.name = "widget", .fill = page_fill, .act = page_act, .draw = page_draw, .closed = page_closed
};

/* Whether a page of @widget is open: somebody looks at it there. */
gboolean
lattice_lrg_widget_has_page(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
){
	guint i;

	for (i = 0; self->forms != NULL && i < self->forms->len; i++)
	{
		LatticeLrgForm *form = g_ptr_array_index(self->forms, i);

		if (form->funcs == &page_funcs && !form->closed && ((WidgetPage *)form->data)->widget == widget)
			return TRUE;
	}
	return FALSE;
}

void
lattice_lrg_open_widget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
){
	WidgetPage *p = g_new0(WidgetPage, 1);
	LatticeLrgForm *form;

	p->widget = g_object_ref(widget);
	form = lattice_lrg_open_form(self, &page_funcs, lattice_widget_instance_get_title(widget), p, page_free);
	if (form == NULL)
		return;
	p->changed_id = g_signal_connect_swapped(widget, "changed", G_CALLBACK(lattice_lrg_form_update), form);
	lattice_widget_instance_set_visible(widget, TRUE);
	lattice_lrg_form_update(form);
}

/* ── its settings ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeWidgetInstance *widget;
	GHashTable            *config;     /* as it would be */
	gchar                 *title;
	gchar                 *refresh;
	gchar                 *room_id;    /* whose sidebar it is in, or NULL */
} Settings;

static void
settings_free(
	gpointer data
){
	Settings *s = data;

	g_object_unref(s->widget);
	g_hash_table_unref(s->config);
	g_free(s->title);
	g_free(s->refresh);
	g_free(s->room_id);
	g_free(s);
}

static void
settings_fill(
	LatticeLrgForm *form
){
	Settings *s = form->data;
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(s->widget);
	LatticeLrgFormRow *row;
	guint i;

	/* read by the button only: what is typed is kept without an Enter */
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "title", "Title", "Its own when this is empty.", s->title)->draft = TRUE;
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "refresh", "Refresh every", "Seconds; 0 for its own time.",
	                     s->refresh)->draft = TRUE;
	for (i = 0; type != NULL && i < lattice_widget_type_get_n_fields(type); i++)
	{
		LatticeWidgetField *field = lattice_widget_type_get_field(type, i);
		const gchar *key = lattice_widget_field_get_key(field);
		const gchar *value = g_hash_table_lookup(s->config, key);
		g_autofree gchar *id = g_strconcat("field:", key, NULL);
		LatticeLrgFormRowKind kind = LATTICE_LRG_FORM_ENTRY;

		if (lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_TOGGLE)
			kind = LATTICE_LRG_FORM_SWITCH;
		else if (lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_CHOICE)
			kind = LATTICE_LRG_FORM_CHOICE;
		row = lattice_lrg_form_row(form->rows, kind, NULL, id, lattice_widget_field_get_label(field),
		                           lattice_widget_field_get_description(field) != NULL ? lattice_widget_field_get_description(field)
		                                                                               : lattice_widget_field_get_placeholder(field),
		                           value != NULL ? value : lattice_widget_field_get_default(field));
		row->draft = kind == LATTICE_LRG_FORM_ENTRY;
		if (kind == LATTICE_LRG_FORM_CHOICE)
			row->choices = g_strdupv((gchar **)lattice_widget_field_get_choices(field));
		if (lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_QUERY)
			row->lines = 2;
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "save", "Save", NULL, "Save");
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "remove", "Take this widget away", NULL, "Remove");
	row->danger = TRUE;
}

static void
settings_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Settings *s = form->data;

	if (strcmp(id, "title") == 0)
	{
		g_free(s->title);
		s->title = g_strdup(value);
	}
	else if (strcmp(id, "refresh") == 0)
	{
		g_free(s->refresh);
		s->refresh = g_strdup(value);
	}
	else if (g_str_has_prefix(id, "field:"))
		g_hash_table_insert(s->config, g_strdup(id + 6), g_strdup(value));
	lattice_lrg_form_update(form);
}

static void
settings_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Settings *s = form->data;
	LatticeDashboard *dashboard = lattice_app_get_dashboard(form->self->app);
	g_autoptr(GError) error = NULL;
	guint64 seconds = 0;

	if (strcmp(id, "remove") == 0)
	{
		if (s->room_id != NULL)
			(void)lattice_dashboard_remove_room_widget(dashboard, s->room_id, lattice_widget_instance_get_id(s->widget));
		else
			(void)lattice_dashboard_board_remove(lattice_dashboard_get_active(dashboard), lattice_widget_instance_get_id(s->widget));
		lattice_lrg_close_form(form);
		return;
	}
	/* the library checks each field and says which one it will not have */
	if ((*s->refresh != '\0' && !g_ascii_string_to_unsigned(s->refresh, 10, 0, G_MAXUINT, &seconds, &error)) ||
	    !lattice_widget_instance_set_config(s->widget, s->config, &error) ||
	    !lattice_widget_instance_set_title(s->widget, *s->title != '\0' ? s->title : NULL, &error) ||
	    !lattice_widget_instance_set_refresh(s->widget, (guint)seconds, &error))
	{
		lattice_lrg_form_say(form, error->message);
		return;
	}
	lattice_widget_instance_refresh(s->widget);
	lattice_lrg_close_form(form);
}

static const LatticeLrgFormFuncs settings_funcs = {
	.name = "widget-settings", .fill = settings_fill, .set = settings_set, .act = settings_act
};

/* @room_id: the room whose sidebar has it, or NULL for the dashboard's */
void
lattice_lrg_open_widget_settings(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget,
	const gchar           *room_id
){
	Settings *s = g_new0(Settings, 1);
	const gchar *title = lattice_widget_instance_get_custom_title(widget);
	guint refresh = lattice_widget_instance_get_refresh(widget);
	LatticeLrgForm *form;

	s->widget = g_object_ref(widget);
	s->config = lattice_widget_instance_dup_config(widget);
	s->title = g_strdup(title != NULL ? title : "");
	s->refresh = refresh > 0 ? g_strdup_printf("%u", refresh) : g_strdup("");
	s->room_id = g_strdup(room_id);
	form = lattice_lrg_open_form(self, &settings_funcs, lattice_widget_instance_get_title(widget), s, settings_free);
	if (form != NULL)
		form->small = TRUE;
}

/* ── one more ─────────────────────────────────────────────────────────── */

typedef struct
{
	gchar    *room_id;       /* NULL: for the dashboard */
	gboolean  every_room;
} Adder;

static void
adder_free(
	gpointer data
){
	g_free(((Adder *)data)->room_id);
	g_free(data);
}

static void
adder_fill(
	LatticeLrgForm *form
){
	Adder *a = form->data;
	g_autoptr(GPtrArray) types = lattice_widget_registry_list_types(lattice_app_get_widget_registry(form->self->app),
	                                                                a->room_id != NULL ? LATTICE_WIDGET_CONTEXT_ROOM
	                                                                                   : LATTICE_WIDGET_CONTEXT_DASHBOARD);
	const gchar *source = NULL;
	guint i;

	if (a->room_id != NULL)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "every", "In every room", "Off: in this room only.",
		                           a->every_room ? "true" : "false");
	for (i = 0; i < types->len; i++)
	{
		LatticeWidgetType *type = g_ptr_array_index(types, i);
		g_autofree gchar *id = g_strconcat("type:", lattice_widget_type_get_id(type), NULL);

		/* who makes it: lattice, or which plugin */
		if (i == 0 || g_strcmp0(source, lattice_widget_type_get_source(type)) != 0)
		{
			source = lattice_widget_type_get_source(type);
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, source != NULL ? source : "Other", NULL);
		}
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_widget_type_get_name(type),
		                           lattice_widget_type_get_description(type), "add");
	}
}

static void
adder_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	if (strcmp(id, "every") == 0)
		((Adder *)form->data)->every_room = strcmp(value, "true") == 0;
	lattice_lrg_form_update(form);
}

static void
adder_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Adder *a = form->data;
	LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room = g_strdup(a->room_id);
	LatticeWidgetType *type;
	LatticeWidgetInstance *made;

	if (!g_str_has_prefix(id, "type:"))
		return;
	type = lattice_widget_registry_lookup_type(lattice_app_get_widget_registry(self->app), id + 5);
	made = room != NULL ? lattice_dashboard_add_room_widget(dashboard, room, a->every_room, id + 5, NULL, &error)
	       : lattice_dashboard_add_widget(dashboard, lattice_dashboard_get_active(dashboard), id + 5, NULL, &error);
	if (made == NULL)
	{
		lattice_lrg_form_say(form, error->message);
		return;
	}
	lattice_lrg_close_form(form);
	/* one that has something to set shows what */
	if (type != NULL && lattice_widget_type_get_n_fields(type) > 0)
		lattice_lrg_open_widget_settings(self, made, room);
}

static const LatticeLrgFormFuncs adder_funcs = {
	.name = "widget-add", .fill = adder_fill, .set = adder_set, .act = adder_act
};

/* @room_id: a room's sidebar, or NULL for the dashboard */
void
lattice_lrg_open_widget_add(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	Adder *a = g_new0(Adder, 1);

	a->room_id = g_strdup(room_id);
	(void)lattice_lrg_open_form(self, &adder_funcs, room_id != NULL ? "Add a widget to this room" : "Add a widget", a, adder_free);
}
