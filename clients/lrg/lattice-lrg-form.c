/* lattice-lrg-form.c - pages made of rows: settings, devices, room info
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One view shows every form: sections on the left, a search, rows with a
 * switch, a slider, a choice, an entry or a button each.  A form is a table
 * of functions (LatticeLrgFormFuncs): fill() says what its rows are, set()
 * takes a new value, act() a button or an item.  Forms lie on each other as
 * a stack; Escape goes back one.
 *
 * Questions, the lock and texts are pages (lattice-lrg-dialog.c) and lie
 * over it, so a form comes back as it was after them.  There is one entry,
 * put over the row being edited.  A masked row's text is taken with
 * lattice_lrg_take_secret() and is never kept in a row.
 *
 * A form is counted by reference: an answer from the network that comes
 * after it was closed finds form->closed set and leaves it at that.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define HEAD      (62.0f)
#define NAV_WIDTH (190.0f)
#define NAV_ROW   (34.0f)
#define PAD       (18.0f)
#define CONTROL   (230.0f)
#define WIDE      (760.0f)

enum
{
	HIT_ROW = 1000,      /* and up: a place in the visible rows */
	HIT_LEFT = 100000,   /* the same, a step to the left */
	HIT_RIGHT = 200000,
	HIT_SLIDE = 300000,
	HIT_NAV = 400000,
	HIT_BACK = 1,
	HIT_CLOSE,
	HIT_SHEET
};

/* ── the forms ────────────────────────────────────────────────────────── */

LatticeLrgForm *
lattice_lrg_form_top(
	LatticeLrgBackend *self
){
	return self->forms != NULL && self->forms->len > 0 ? g_ptr_array_index(self->forms, self->forms->len - 1) : NULL;
}

LatticeLrgForm *
lattice_lrg_form_ref(
	LatticeLrgForm *form
){
	form->refs++;
	return form;
}

void
lattice_lrg_form_unref(
	LatticeLrgForm *form
){
	guint i;

	if (--form->refs > 0)
		return;
	for (i = 0; i < form->layouts->len; i++)
		g_clear_object(&g_ptr_array_index(form->layouts, i));
	g_ptr_array_unref(form->layouts);
	g_ptr_array_unref(form->rows);
	g_ptr_array_unref(form->sections);
	g_clear_pointer(&form->visible, g_array_unref);
	g_array_unref(form->weights);
	g_clear_object(&form->lines);
	if (form->destroy != NULL)
		form->destroy(form->data);
	g_cancellable_cancel(form->cancel);
	g_object_unref(form->cancel);
	g_free(form->title);
	g_free(form->section);
	g_free(form->selected);
	g_free(form->editing_id);
	g_free(form->note);
	g_free(form->query);
	g_free(form->pressed_id);
	g_object_unref(form->self);
	g_free(form);
}

/* A section, for the list on the left. */
void
lattice_lrg_form_section(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *title
){
	guint i;

	for (i = 0; i + 1 < form->sections->len; i += 2)
		if (strcmp(g_ptr_array_index(form->sections, i), id) == 0)
			return;
	g_ptr_array_add(form->sections, g_strdup(id));
	g_ptr_array_add(form->sections, g_strdup(title));
	if (form->section == NULL)
		form->section = g_strdup(id);
}

static const gchar *
query_of(
	LatticeLrgForm *form
){
	/* the entry is the front form's; one behind it has kept its own */
	const gchar *text = lattice_lrg_form_top(form->self) == form ? lrg_text_input_get_text(form->self->form_search) : form->query;

	return text != NULL ? text : "";
}

static LatticeLrgFormRow *
row_at(
	LatticeLrgForm *form,
	guint           place
){
	return g_ptr_array_index(form->rows, g_array_index(form->visible, guint, place));
}

/* The selected row's place among those shown, or -1. */
static gint
selected_place(
	LatticeLrgForm *form
){
	guint i;

	for (i = 0; form->selected != NULL && i < form->visible->len; i++)
		if (strcmp(row_at(form, i)->id, form->selected) == 0)
			return (gint)i;
	return -1;
}

static void stop_editing(LatticeLrgBackend *self);
static void commit_editing(LatticeLrgBackend *self);
static void show_in_list(LatticeLrgForm *form);

/* The place of the row @id among those shown, or -1. */
static gint
place_of(
	LatticeLrgForm *form,
	const gchar    *id
){
	guint i;

	for (i = 0; id != NULL && *id != '\0' && i < form->visible->len; i++)
		if (strcmp(row_at(form, i)->id, id) == 0)
			return (gint)i;
	return -1;
}

static void
select_place(
	LatticeLrgForm *form,
	gint            place
){
	if (place < 0 || (guint)place >= form->visible->len)
		return;
	if (form->editing && g_strcmp0(row_at(form, (guint)place)->id, form->editing_id) != 0)
		stop_editing(form->self);
	g_free(form->selected);
	form->selected = g_strdup(row_at(form, (guint)place)->id);
	form->chosen = TRUE;
	form->reveal = TRUE;
}

gboolean
lattice_lrg_form_is_first(
	LatticeLrgForm *form
){
	guint i;

	for (i = 0; i < form->visible->len; i++)
	{
		const LatticeLrgFormRow *row = row_at(form, i);

		if (row->kind != LATTICE_LRG_FORM_TEXT && row->kind != LATTICE_LRG_FORM_HEADING && row->kind != LATTICE_LRG_FORM_DRAWN && row->enabled)
			return g_strcmp0(row->id, form->selected) == 0;
	}
	return TRUE;
}

/* For a page with keys of its own: they are at the row @id now. */
void
lattice_lrg_form_select(
	LatticeLrgForm *form,
	const gchar    *id
){
	select_place(form, place_of(form, id));
	lattice_lrg_wake(form->self);
}

/* Which rows are shown: after a search, another section, other rows. */
static void
refresh_visible(
	LatticeLrgForm *form
){
	g_clear_pointer(&form->visible, g_array_unref);
	form->visible = lattice_lrg_form_visible(form->rows, form->sections->len > 0 ? form->section : NULL, query_of(form));
	/* what is typed never passes to another row */
	if (form->editing)
	{
		guint i;

		for (i = 0; i < form->visible->len; i++)
			if (g_strcmp0(row_at(form, i)->id, form->editing_id) == 0)
				break;
		if (i == form->visible->len)
			stop_editing(form->self);
	}
	if (selected_place(form) < 0)
	{
		/*
		 * The row that was selected went away under the user's hands: a
		 * Return on its way must not press whatever button takes its place
		 */
		gint first = lattice_lrg_form_step(form->rows, form->visible, -1, 1);

		g_clear_pointer(&form->selected, g_free);
		if (first >= 0 && !(form->chosen && (row_at(form, (guint)first)->kind == LATTICE_LRG_FORM_BUTTON ||
		                             row_at(form, (guint)first)->kind == LATTICE_LRG_FORM_ITEM)))
			select_place(form, first);
	}
	form->width = -1.0f;
	lattice_lrg_wake(form->self);
}

static void
stop_editing(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = lattice_lrg_form_top(self);

	if (form != NULL)
	{
		form->editing = FALSE;
		g_clear_pointer(&form->editing_id, g_free);
	}
	if (lrg_text_input_get_password_mode(self->form_editor))
		lattice_secret_free(lattice_lrg_take_secret(self->form_editor));
	lrg_widget_set_visible(LRG_WIDGET(self->form_editor), FALSE);
	lrg_widget_set_visible(LRG_WIDGET(self->form_area), FALSE);
	if (lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->form_editor) ||
	    lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->form_area))
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_form_update:
 *
 * Asks the form for its rows again; what is selected and how far it is
 * scrolled stay.  An entry being edited is left alone while its row is
 * still there.
 */
void
lattice_lrg_form_update(
	LatticeLrgForm *form
){
	guint i;

	if (form->closed)
		return;
	for (i = 0; i < form->layouts->len; i++)
		g_clear_object(&g_ptr_array_index(form->layouts, i));
	g_ptr_array_set_size(form->layouts, 0);
	g_ptr_array_set_size(form->rows, 0);
	g_ptr_array_set_size(form->sections, 0);
	form->funcs->fill(form);
	/* a section that is gone */
	if (form->sections->len > 0)
	{
		for (i = 0; i + 1 < form->sections->len; i += 2)
			if (g_strcmp0(g_ptr_array_index(form->sections, i), form->section) == 0)
				break;
		if (i >= form->sections->len)
		{
			g_free(form->section);
			form->section = g_strdup(g_ptr_array_index(form->sections, 0));
		}
	}
	refresh_visible(form);
	show_in_list(form);
}

static gboolean
on_update_later(
	gpointer user_data
){
	LatticeLrgForm *form = user_data;

	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
	return G_SOURCE_REMOVE;
}

/* For who is just being drawn: the rows are made anew after it. */
void
lattice_lrg_form_update_later(
	LatticeLrgForm *form
){
	g_idle_add(on_update_later, lattice_lrg_form_ref(form));
}

/* A line at the bottom of the form: an error, or what was done. */
void
lattice_lrg_form_say(
	LatticeLrgForm *form,
	const gchar    *text
){
	g_free(form->note);
	form->note = text != NULL ? g_utf8_make_valid(text, -1) : NULL;
	if (form->closed && text != NULL && form->self->app != NULL)
		lattice_lrg_set_status(form->self, text);
	lattice_lrg_wake(form->self);
}

static void on_search_changed(LrgTextInput *entry, gpointer user_data);

/* Puts @text into the search without searching: where the form was, and
 * which row was chosen, stay. */
static void
set_search(
	LatticeLrgBackend *self,
	const gchar       *text
){
	g_signal_handlers_block_by_func(self->form_search, on_search_changed, self);
	lrg_text_input_set_text(self->form_search, text);
	g_signal_handlers_unblock_by_func(self->form_search, on_search_changed, self);
}

LatticeLrgForm *
lattice_lrg_open_form(
	LatticeLrgBackend         *self,
	const LatticeLrgFormFuncs *funcs,
	const gchar               *title,
	gpointer                   data,
	GDestroyNotify             destroy
){
	/* it may be a row's, and those are made anew when a value is given */
	g_autofree gchar *own_title = g_strdup(title);
	LatticeLrgForm *form;

	if (lattice_lrg_is_locked(self))
	{
		if (destroy != NULL)
			destroy(data);
		return NULL;
	}
	lattice_lrg_close_menu(self);
	lattice_lrg_close_picker(self);
	lattice_lrg_close_viewer(self);
	if (lattice_lrg_form_top(self) != NULL)
	{
		LatticeLrgForm *below;

		commit_editing(self);
		/* what is searched for there is there again when this one closes */
		below = lattice_lrg_form_top(self);
		if (below != NULL)
		{
			g_free(below->query);
			below->query = g_strdup(lrg_text_input_get_text(self->form_search));
		}
	}
	form = g_new0(LatticeLrgForm, 1);
	form->refs = 1;
	form->self = g_object_ref(self);
	form->funcs = funcs;
	form->title = g_steal_pointer(&own_title);
	form->data = data;
	form->destroy = destroy;
	form->rows = lattice_lrg_form_rows_new();
	form->layouts = g_ptr_array_new();
	form->sections = g_ptr_array_new_with_free_func(g_free);
	form->visible = g_array_new(FALSE, FALSE, sizeof(guint));
	form->weights = g_array_new(FALSE, FALSE, sizeof(gdouble));
	form->cancel = g_cancellable_new();
	form->width = -1.0f;
	g_ptr_array_add(self->forms, form);
	set_search(self, "");
	lattice_lrg_form_update(form);
	lrg_widget_set_visible(LRG_WIDGET(self->form_view), TRUE);
	if (self->page == LRG_PAGE_NONE)
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_shell_relayout(self);
	return form;
}

/* Closes @form and what was opened from it. */
void
lattice_lrg_close_form(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = g_object_ref(form->self);
	gboolean found = FALSE;
	guint i;

	for (i = 0; i < self->forms->len; i++)
		found |= g_ptr_array_index(self->forms, i) == form;
	stop_editing(self);
	while (found && self->forms->len > 0)
	{
		LatticeLrgForm *top = g_ptr_array_steal_index(self->forms, self->forms->len - 1);

		found = top != form;
		top->closed = TRUE;
		if (top->funcs->closed != NULL)
			top->funcs->closed(top);
		lattice_lrg_form_unref(top);
	}
	lattice_lrg_dialog_forms_closed(self);
	if (self->form_search != NULL)
	{
		LatticeLrgForm *top = lattice_lrg_form_top(self);

		set_search(self, top != NULL && top->query != NULL ? top->query : "");
	}
	if (lattice_lrg_form_top(self) != NULL)
		lattice_lrg_form_update(lattice_lrg_form_top(self));
	else
	{
		lrg_widget_set_visible(LRG_WIDGET(self->form_view), FALSE);
		if (self->page == LRG_PAGE_NONE)
			lrg_canvas_set_focused_widget(self->canvas, self->pane->controller != NULL && !lattice_keymap_is_modal(self->keymap)
			                              ? LRG_WIDGET(self->pane->entry) : NULL);
		lattice_lrg_timeline_seen(self->pane);
	}
	lattice_lrg_shell_relayout(self);
	g_object_unref(self);
}

/* Closes it as the user asks to: it may have something to say first. */
static void
leave(
	LatticeLrgForm *form
){
	if (form->funcs->may_close == NULL || form->funcs->may_close(form))
		lattice_lrg_close_form(form);
}

void
lattice_lrg_close_forms(
	LatticeLrgBackend *self
){
	if (self->forms != NULL && self->forms->len > 0)
		lattice_lrg_close_form(g_ptr_array_index(self->forms, 0));
}

/* ── changing a value ─────────────────────────────────────────────────── */

static void
give_value(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	g_autofree gchar *own_id = g_strdup(id);
	g_autofree gchar *own = g_strdup(value);

	/* it may close the form, or fill it again */
	(void)lattice_lrg_form_ref(form);
	g_clear_pointer(&form->note, g_free);
	if (form->funcs->set != NULL)
		form->funcs->set(form, own_id, own);
	lattice_lrg_form_unref(form);
}

/*
 * commit_editing:
 *
 * An entry is left without Return: something else was pressed, or the keys
 * went on.  What was typed for a button to read is kept; an entry that does
 * something by itself (a room's name, a preference) waits for Return, and a
 * secret is never kept.  Giving the value makes the rows anew: no row, and
 * no place among them, is good after this.
 */
static void
commit_editing(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	LatticeLrgFormRow *row = form != NULL && form->editing ? lattice_lrg_form_find(form->rows, form->editing_id) : NULL;

	if (row != NULL && row->draft && row->enabled && row->kind != LATTICE_LRG_FORM_SECRET)
	{
		const gchar *text = row->lines > 0 ? lrg_text_area_get_text(self->form_area) : lrg_text_input_get_text(self->form_editor);
		g_autofree gchar *value = g_strstrip(g_strdup(text != NULL ? text : ""));

		if (strcmp(value, row->value != NULL ? row->value : "") != 0)
		{
			g_autofree gchar *id = g_strdup(row->id);

			stop_editing(self);
			give_value(form, id, value);
			return;
		}
	}
	if (form != NULL && form->editing)
		stop_editing(self);
}

/* The entry of several lines in the colours its page gives it. */
static void
style_area(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	LrgTextLayout *layout = lrg_text_area_get_layout(self->form_area);

	lrg_text_layout_clear_spans(layout);
	if (form->funcs->style != NULL)
		form->funcs->style(form, form->editing_id, layout);
	lrg_text_area_layout_changed(self->form_area);
}

static void
on_area_changed(
	LrgTextArea *area,
	gpointer     user_data
){
	LatticeLrgForm *form = lattice_lrg_form_top(user_data);

	(void)area;
	if (form != NULL && form->editing)
		style_area(form);
	lattice_lrg_wake(user_data);
}

static void
begin_editing(
	LatticeLrgForm *form,
	gint            place
){
	LatticeLrgBackend *self = form->self;
	LatticeLrgFormRow *row = row_at(form, (guint)place);
	gboolean secret = row->kind == LATTICE_LRG_FORM_SECRET;

	select_place(form, place);
	form->editing = TRUE;
	g_free(form->editing_id);
	form->editing_id = g_strdup(row->id);
	if (row->lines > 0)
	{
		lrg_text_area_set_text(self->form_area, row->value != NULL ? row->value : "");
		lrg_text_area_set_cursor(self->form_area, strlen(lrg_text_area_get_text(self->form_area)));
		lrg_widget_set_visible(LRG_WIDGET(self->form_area), TRUE);
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->form_area));
		style_area(form);
		lrg_widget_queue_layout(LRG_WIDGET(self->form_view));
		lattice_lrg_wake(self);
		return;
	}
	lrg_text_input_set_password_mode(self->form_editor, secret);
	lrg_text_input_set_placeholder(self->form_editor, secret ? "Type it here" : "");
	lrg_text_input_set_text(self->form_editor, secret || row->value == NULL ? "" : row->value);
	lrg_widget_set_visible(LRG_WIDGET(self->form_editor), TRUE);
	lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->form_editor));
	if (!secret)
		lrg_text_input_select_all(self->form_editor);
	lrg_widget_queue_layout(LRG_WIDGET(self->form_view));
	lattice_lrg_wake(self);
}

/* ── a value from a list ──────────────────────────────────────────────── */

/* The form a choice or a list opens; its answer goes to the one below. */
typedef struct
{
	LatticeLrgForm *below;    /* a reference */
	gchar          *id;
	gchar          *value;    /* a list: its entries, a line each */
	GStrv           choices;
	GStrv           labels;
	gboolean        typed;
} Pick;

static void
pick_free(
	gpointer data
){
	Pick *p = data;

	lattice_lrg_form_unref(p->below);
	g_free(p->id);
	g_free(p->value);
	g_strfreev(p->choices);
	g_strfreev(p->labels);
	g_free(p);
}

static void
choose_fill(
	LatticeLrgForm *form
){
	Pick *p = form->data;
	guint i;

	if (p->typed)
	{
		LatticeLrgFormRow *row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "=", "Something else", NULL);

		row->value = g_strdup(p->value);
	}
	for (i = 0; p->choices != NULL && p->choices[i] != NULL; i++)
	{
		g_autofree gchar *id = g_strconcat("+", p->choices[i], NULL);
		const gchar *label = p->labels != NULL ? p->labels[i] : p->choices[i];
		LatticeLrgFormRow *row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id,
		                                              *label != '\0' ? label : "(default)", NULL);

		if (g_strcmp0(p->choices[i], p->value) == 0)
		{
			row->value = g_strdup("now");
			if (form->selected == NULL)
				form->selected = g_strdup(id);
		}
	}
}

/* Hands the answer down and goes. */
static void
choose_done(
	LatticeLrgForm *form,
	const gchar    *value
){
	Pick *p = form->data;
	LatticeLrgForm *below = lattice_lrg_form_ref(p->below);
	g_autofree gchar *id = g_strdup(p->id);

	lattice_lrg_close_form(form);
	if (!below->closed)
		give_value(below, id, value);
	lattice_lrg_form_unref(below);
}

static void
choose_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	(void)id;
	choose_done(form, value);
}

static void
choose_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	choose_done(form, id + 1);
}

static const LatticeLrgFormFuncs choose_funcs = {
	.name = "choose", .fill = choose_fill, .set = choose_set, .act = choose_act
};

/* Lets the user pick one of @choices for the row @id of @form. */
void
lattice_lrg_form_choose(
	LatticeLrgForm      *form,
	const gchar         *id,
	const gchar * const *choices,
	const gchar * const *labels,
	gboolean             typed
){
	LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, id);
	LatticeLrgForm *above;
	Pick *p;

	if (row == NULL || form->closed)
		return;
	p = g_new0(Pick, 1);
	p->below = lattice_lrg_form_ref(form);
	p->id = g_strdup(id);
	p->value = g_strdup(row->value);
	p->choices = g_strdupv((gchar **)choices);
	p->labels = labels != NULL ? g_strdupv((gchar **)labels) : NULL;
	p->typed = typed;
	above = lattice_lrg_open_form(form->self, &choose_funcs, row->title, p, pick_free);
	/* where the one below was */
	if (above != NULL)
		above->clear = form->clear;
}

static void
list_fill(
	LatticeLrgForm *form
){
	Pick *p = form->data;
	LatticeLrgFormRow *row = p->below->closed ? NULL : lattice_lrg_form_find(p->below->rows, p->id);
	g_auto(GStrv) lines = NULL;
	guint i;

	/* what is in force: a change may have waited for an answer */
	if (row != NULL && row->value != NULL)
	{
		g_free(p->value);
		p->value = g_strdup(row->value);
	}
	lines = *p->value != '\0' ? g_strsplit(p->value, "\n", -1) : NULL;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "=", "Add", "Return adds it to the list.");
	for (i = 0; lines != NULL && lines[i] != NULL; i++)
	{
		g_autofree gchar *id = g_strdup_printf("%u", i);

		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, id, lines[i], NULL, "Remove");
		row->danger = TRUE;
	}
	if (lines == NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "The list is empty.", NULL);
}

/* The list below gets the new entries; it may refuse them. */
static void
list_give(
	LatticeLrgForm *form,
	gchar          *value
){
	Pick *p = form->data;
	LatticeLrgFormRow *row;

	if (!p->below->closed)
	{
		give_value(p->below, p->id, value);
		row = lattice_lrg_form_find(p->below->rows, p->id);
		g_free(p->value);
		p->value = g_strdup(row != NULL && row->value != NULL ? row->value : value);
		lattice_lrg_form_say(form, p->below->note);
	}
	g_free(value);
	lattice_lrg_form_update(form);
}

static void
list_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Pick *p = form->data;

	(void)id;
	if (*value != '\0')
		list_give(form, *p->value != '\0' ? g_strconcat(p->value, "\n", value, NULL) : g_strdup(value));
}

static void
list_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Pick *p = form->data;
	g_auto(GStrv) lines = g_strsplit(p->value, "\n", -1);
	guint at = (guint)g_ascii_strtoull(id, NULL, 10);
	g_autoptr(GPtrArray) kept = g_ptr_array_new();
	guint i;

	for (i = 0; lines[i] != NULL; i++)
		if (i != at)
			g_ptr_array_add(kept, lines[i]);
	g_ptr_array_add(kept, NULL);
	list_give(form, g_strjoinv("\n", (gchar **)kept->pdata));
}

static const LatticeLrgFormFuncs list_funcs = { .name = "list", .fill = list_fill, .set = list_set, .act = list_act };

/* The rows of @form changed: a list that lies over it and is one of them
 * follows, and says what became of it.  A change may have waited for an
 * answer, long after list_give(). */
static void
show_in_list(
	LatticeLrgForm *form
){
	LatticeLrgForm *top = lattice_lrg_form_top(form->self);

	if (top == NULL || top == form || top->funcs != &list_funcs || ((Pick *)top->data)->below != form)
		return;
	if (form->note != NULL)
		lattice_lrg_form_say(top, form->note);
	lattice_lrg_form_update(top);
}

static void
open_list(
	LatticeLrgForm    *form,
	LatticeLrgFormRow *row
){
	Pick *p = g_new0(Pick, 1);

	p->below = lattice_lrg_form_ref(form);
	p->id = g_strdup(row->id);
	p->value = g_strdup(row->value != NULL ? row->value : "");
	(void)lattice_lrg_open_form(form->self, &list_funcs, row->title, p, pick_free);
}

/* ── doing what a row does ────────────────────────────────────────────── */

static void
activate(
	LatticeLrgForm *form,
	gint            place
){
	LatticeLrgFormRow *row;
	g_autofree gchar *value = NULL;
	g_autofree gchar *id = NULL;

	if (place < 0 || (guint)place >= form->visible->len || !lattice_lrg_form_accepts(row_at(form, (guint)place)))
		return;
	row = row_at(form, (guint)place);
	select_place(form, place);
	switch (row->kind)
	{
	case LATTICE_LRG_FORM_SWITCH:
		value = lattice_lrg_form_nudge(row, 1);
		give_value(form, row->id, value);
		break;
	case LATTICE_LRG_FORM_CHOICE:
		lattice_lrg_form_choose(form, row->id, (const gchar * const *)row->choices, (const gchar * const *)row->labels,
		                        row->typed);
		break;
	case LATTICE_LRG_FORM_LIST:
		open_list(form, row);
		break;
	case LATTICE_LRG_FORM_NUMBER:
	case LATTICE_LRG_FORM_ENTRY:
	case LATTICE_LRG_FORM_SECRET:
		begin_editing(form, place);
		break;
	default:
		id = g_strdup(row->id);
		(void)lattice_lrg_form_ref(form);
		g_clear_pointer(&form->note, g_free);
		/* the file chooser, for the entry above */
		if (g_str_has_prefix(id, "choose:"))
			lattice_lrg_choose_for(form, id + 7, strcmp(id, "choose:path") == 0 ? LATTICE_LRG_CHOOSE_SAVE
			                       : strcmp(id, "choose:theme") == 0 ? LATTICE_LRG_CHOOSE_THEME : LATTICE_LRG_CHOOSE_PICTURE,
			                       strcmp(id, "choose:path") == 0 ? "Where to write it"
			                       : strcmp(id, "choose:theme") == 0 ? "Import a theme" : "Choose a picture", NULL);
		else if (form->funcs->act != NULL)
			form->funcs->act(form, id);
		lattice_lrg_form_unref(form);
		break;
	}
}

static void
nudge(
	LatticeLrgForm *form,
	gint            place,
	gint            dir
){
	LatticeLrgFormRow *row;
	g_autofree gchar *value = NULL;

	if (place < 0 || (guint)place >= form->visible->len)
		return;
	row = row_at(form, (guint)place);
	select_place(form, place);
	/* not a value to pass through on the way to another */
	if (row->picks && lattice_lrg_form_accepts(row))
	{
		lattice_lrg_form_choose(form, row->id, (const gchar * const *)row->choices, (const gchar * const *)row->labels, row->typed);
		return;
	}
	value = lattice_lrg_form_accepts(row) ? lattice_lrg_form_nudge(row, dir) : NULL;
	if (value != NULL)
		give_value(form, row->id, value);
}

static void
show_section(
	LatticeLrgForm *form,
	guint           index
){
	commit_editing(form->self);
	g_free(form->section);
	form->section = g_strdup(g_ptr_array_index(form->sections, index * 2));
	form->scroll = 0.0f;
	form->chosen = FALSE;
	g_clear_pointer(&form->selected, g_free);
	lrg_text_input_set_text(form->self->form_search, "");
	refresh_visible(form);
}

static void
turn_section(
	LatticeLrgForm *form,
	gint            dir
){
	gint n = (gint)form->sections->len / 2;
	gint i;

	for (i = 0; i < n; i++)
		if (g_strcmp0(g_ptr_array_index(form->sections, i * 2), form->section) == 0)
			break;
	if (n > 1)
		show_section(form, (guint)((i + dir + n) % n));
}

/* The same for the one of several lines. */
static void
on_area_submitted(
	LrgTextArea *area,
	gpointer     user_data
){
	LatticeLrgForm *form = lattice_lrg_form_top(user_data);
	g_autofree gchar *id = NULL;
	g_autofree gchar *value = NULL;

	if (form == NULL || !form->editing || form->editing_id == NULL)
		return;
	id = g_strdup(form->editing_id);
	value = g_strstrip(g_strdup(lrg_text_area_get_text(area)));
	(void)lattice_lrg_form_ref(form);
	stop_editing(form->self);
	give_value(form, id, value);
	lattice_lrg_form_unref(form);
}

/* Puts the caret into the entry @id, when the page has it. */
void
lattice_lrg_form_edit(
	LatticeLrgForm *form,
	const gchar    *id
){
	g_autofree gchar *own_id = g_strdup(id);
	gint place;

	if (lattice_lrg_form_top(form->self) == form)
		commit_editing(form->self);
	place = place_of(form, own_id);
	if (place >= 0 && lattice_lrg_form_accepts(row_at(form, (guint)place)))
		begin_editing(form, place);
}

/* The entry's Return: its text is the row's new value. */
static void
on_editor_submitted(
	LrgTextInput *entry,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	g_autofree gchar *id = NULL;

	if (form == NULL || !form->editing || form->editing_id == NULL)
		return;
	id = g_strdup(form->editing_id);
	(void)lattice_lrg_form_ref(form);
	if (lrg_text_input_get_password_mode(entry))
	{
		gchar *secret = lattice_lrg_take_secret(entry);

		stop_editing(self);
		/* not through give_value(), which copies */
		if (form->funcs->set != NULL)
			form->funcs->set(form, id, secret);
		lattice_secret_free(secret);
	}
	else
	{
		const gchar *text = lrg_text_input_get_text(entry);
		g_autofree gchar *value = g_strstrip(g_strdup(text != NULL ? text : ""));

		stop_editing(self);
		give_value(form, id, value);
	}
	lattice_lrg_form_unref(form);
}

static void
on_search_changed(
	LrgTextInput *entry,
	gpointer      user_data
){
	LatticeLrgForm *form = lattice_lrg_form_top(user_data);

	(void)entry;
	if (form == NULL)
		return;
	/* the search may take its row away */
	commit_editing(user_data);
	form->scroll = 0.0f;
	form->chosen = FALSE;
	g_clear_pointer(&form->selected, g_free);
	refresh_visible(form);
}

static void
on_search_submitted(
	LrgTextInput *entry,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;

	(void)entry;
	lrg_canvas_set_focused_widget(self->canvas, NULL);
}

/*
 * leave_entry:
 *
 * Tab and the arrows in an entry whose text a button reads: it is kept, and
 * they go on to the next row, Tab right into its entry.  In every other
 * entry they do nothing, for leaving it would throw away what is typed.
 */
static gboolean
leave_entry(
	LatticeLrgForm *form,
	const gchar    *key
){
	LatticeLrgBackend *self = form->self;
	LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, form->editing_id);
	gboolean tab = strcmp(key, "TAB") == 0 || strcmp(key, "S-TAB") == 0;
	gint dir = strcmp(key, "TAB") == 0 || strcmp(key, "Down") == 0 ? 1 : strcmp(key, "S-TAB") == 0 || strcmp(key, "Up") == 0 ? -1 : 0;
	g_autofree gchar *id = NULL;
	gint at;
	gint to;

	/* in one of several lines the arrows move the caret */
	if (dir == 0 || row == NULL || !row->draft || (row->lines > 0 && !tab))
		return FALSE;
	id = g_strdup(row->id);
	(void)lattice_lrg_form_ref(form);
	commit_editing(self);
	at = !form->closed && lattice_lrg_form_top(self) == form ? place_of(form, id) : -1;
	to = at >= 0 ? lattice_lrg_form_step(form->rows, form->visible, at, dir) : -1;
	if (to >= 0)
	{
		select_place(form, to);
		if (tab && to != at && row_at(form, (guint)to)->draft && lattice_lrg_form_accepts(row_at(form, (guint)to)))
			begin_editing(form, to);
	}
	lattice_lrg_form_unref(form);
	return TRUE;
}

/*
 * lattice_lrg_form_key:
 *
 * Keys while a form is open.  The arrows (and j, k, h, l) move and change,
 * Return does what the row does, Tab turns the section, / searches, Escape
 * leaves the entry, the search, the form, in that order.  Everything but
 * what is typed into an entry is used here: no key reaches the room.  An
 * entry whose text a button reads is left with Tab and the arrows, too, and
 * keeps it.
 */
gboolean
lattice_lrg_form_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	LrgWidget *focus = lrg_canvas_get_focused_widget(self->canvas);
	gboolean escape = strcmp(key, "ESC") == 0 || strcmp(key, "C-g") == 0;
	gint page = 8;
	gint count = 0;

	if (form == NULL)
		return FALSE;
	lattice_lrg_wake(self);
	if (focus != LRG_WIDGET(self->form_search) && form->funcs->key != NULL && form->funcs->key(form, key))
		return TRUE;
	if (focus == LRG_WIDGET(self->form_editor) || focus == LRG_WIDGET(self->form_area))
	{
		if (escape)
			stop_editing(self);
		return escape || leave_entry(form, key);
	}
	if (focus == LRG_WIDGET(self->form_search) && strcmp(key, "Up") != 0 && strcmp(key, "Down") != 0)
	{
		if (!escape)
			return FALSE;
		lrg_text_input_set_text(self->form_search, "");
		lrg_canvas_set_focused_widget(self->canvas, NULL);
		return TRUE;
	}
	if (escape || strcmp(key, "q") == 0)
	{
		if (*query_of(form) != '\0')
			lrg_text_input_set_text(self->form_search, "");
		else
			leave(form);
		return TRUE;
	}
	if (strcmp(key, "Down") == 0 || strcmp(key, "j") == 0 || strcmp(key, "C-n") == 0)
		count = 1;
	else if (strcmp(key, "Up") == 0 || strcmp(key, "k") == 0 || strcmp(key, "C-p") == 0)
		count = -1;
	else if (strcmp(key, "Page_Down") == 0 || strcmp(key, "C-d") == 0)
		count = page;
	else if (strcmp(key, "Page_Up") == 0 || strcmp(key, "C-u") == 0)
		count = -page;
	else if (strcmp(key, "Home") == 0)
		count = -(gint)form->rows->len;
	else if (strcmp(key, "End") == 0 || strcmp(key, "G") == 0)
		count = (gint)form->rows->len;
	/* from the search, with an entry still open */
	if (count != 0)
		commit_editing(self);
	if (count != 0)
		select_place(form, lattice_lrg_form_step(form->rows, form->visible, selected_place(form), count));
	else if (strcmp(key, "Right") == 0 || strcmp(key, "l") == 0)
		nudge(form, selected_place(form), 1);
	else if (strcmp(key, "Left") == 0 || strcmp(key, "h") == 0)
		nudge(form, selected_place(form), -1);
	else if (strcmp(key, "RET") == 0 || strcmp(key, "SPC") == 0)
		activate(form, selected_place(form));
	else if (strcmp(key, "TAB") == 0)
		turn_section(form, 1);
	else if (strcmp(key, "S-TAB") == 0)
		turn_section(form, -1);
	/* a small page has no search to show */
	else if ((strcmp(key, "/") == 0 || strcmp(key, "C-f") == 0) && !form->small)
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->form_search));
	return TRUE;
}

/* ── where things are ─────────────────────────────────────────────────── */

static gfloat row_height(LatticeLrgForm *form, guint place, gfloat width);

/*
 * In the middle; at the right edge when what is behind is to be seen.  A
 * small form is as tall as what is in it.
 */
static void
place_sheet(
	LatticeLrgForm *form,
	gfloat          width,
	gfloat          height,
	gfloat         *x,
	gfloat         *y,
	gfloat         *w,
	gfloat         *h
){
	gboolean docked = form != NULL && form->clear;

	gboolean small = form != NULL && form->small && !docked && form->sections->len == 0;

	*w = MIN(docked ? 470.0f : small ? 720.0f : 1020.0f, width - 24.0f);
	*h = MAX(80.0f, height - 24.0f);
	*x = docked ? width - *w - 12.0f : roundf((width - *w) * 0.5f);
	*y = 12.0f;
	if (small)
	{
		/* room for a word at the bottom, said or not: nothing jumps when it is */
		gfloat all = HEAD + 4.0f + 34.0f;
		guint i;

		/* the width form_paint() gives the rows */
		for (i = 0; i < form->visible->len; i++)
			all += row_height(form, i, *w - PAD * 2.0f - 14.0f);
		*h = MIN(*h, ceilf(all));
		*y = roundf(MAX(12.0f, (height - *h) * 0.4f));
	}
}

static gboolean
has_nav(
	LatticeLrgForm *form,
	gfloat          w
){
	return form->sections->len > 2 && w >= WIDE;
}

/* What an entry of several lines says, laid out in its colours; only while it is needed. */
static LrgTextLayout *
lines_layout(
	LatticeLrgForm *form,
	guint           index,
	gfloat          width
){
	LatticeLrgFormRow *row = g_ptr_array_index(form->rows, index);
	LatticeLrgBackend *self = form->self;

	if (form->lines == NULL || g_strcmp0(lrg_text_layout_get_text(form->lines), row->value) != 0)
	{
		g_clear_object(&form->lines);
		form->lines = lrg_text_layout_new(row->value != NULL ? row->value : "");
		lrg_text_layout_set_fonts(form->lines, self->faces[LRG_FACE_MONO], self->faces[LRG_FACE_MONO], NULL,
		                          self->faces[LRG_FACE_MONO]);
		lrg_text_layout_set_font_size(form->lines, 13.5f);
		if (form->funcs->style != NULL)
			form->funcs->style(form, row->id, form->lines);
	}
	lrg_text_layout_set_width(form->lines, MAX(60.0f, width - 28.0f));
	return form->lines;
}

/* A row of the page's table; the columns are form->weights. */
void
lattice_lrg_form_paint_cells(
	LatticeLrgForm *form,
	LrgPaintList   *list,
	GStrv           cells,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          size,
	guint           face,
	const GrlColor *color
){
	guint n = MIN(g_strv_length(cells), form->weights->len);
	gfloat at = x;
	guint i;

	for (i = 0; i < n; i++)
	{
		gfloat w = (gfloat)g_array_index(form->weights, gdouble, i) * width;

		if (*cells[i] != '\0' && w > 12.0f)
			lattice_lrg_paint_label(form->self, list, cells[i], at, y, w - 10.0f, size, face, color);
		at += w;
	}
}

/* A row's own height; its texts are laid out for @width once. */
static gfloat
row_height(
	LatticeLrgForm *form,
	guint           place,
	gfloat          width
){
	guint index = g_array_index(form->visible, guint, place);
	LatticeLrgFormRow *row = g_ptr_array_index(form->rows, index);
	const gchar *text = row->kind == LATTICE_LRG_FORM_TEXT ? row->title : row->detail;
	gboolean beside = row->kind != LATTICE_LRG_FORM_TEXT && row->kind != LATTICE_LRG_FORM_HEADING;
	gfloat h = 0.0f;

	if (form->layouts->len < form->rows->len)
		g_ptr_array_set_size(form->layouts, (gint)form->rows->len);
	if (text != NULL && *text != '\0')
	{
		LrgTextLayout *layout = g_ptr_array_index(form->layouts, index);

		if (layout == NULL)
		{
			layout = lrg_text_layout_new(text);
			lrg_text_layout_set_fonts(layout, form->self->faces[row->mono ? LRG_FACE_MONO : LRG_FACE_REGULAR], form->self->faces[LRG_FACE_BOLD], NULL,
			                          form->self->faces[LRG_FACE_MONO]);
			lrg_text_layout_set_font_size(layout, row->kind == LATTICE_LRG_FORM_TEXT ? 13.5f : 12.0f);
			lrg_text_layout_set_max_lines(layout, beside ? 4 : 0);
			g_ptr_array_index(form->layouts, index) = layout;
		}
		lrg_text_layout_set_width(layout, MAX(80.0f, beside ? width - MIN(CONTROL, width * 0.45f) - 20.0f : width - 12.0f));
		lrg_text_layout_get_size(layout, NULL, &h);
	}
	if (row->kind == LATTICE_LRG_FORM_HEADING)
		return 44.0f + (h > 0.0f ? h + 4.0f : 0.0f);
	if (row->kind == LATTICE_LRG_FORM_DRAWN)
		return (gfloat)row->height;
	if (row->kind == LATTICE_LRG_FORM_TEXT)
		return h + 16.0f;
	if (row->cells != NULL)
		return 32.0f;
	if (row->lines > 0)
	{
		/* as tall as what is typed, within reason */
		gfloat box = 0.0f;

		if (form->editing && g_strcmp0(row->id, form->editing_id) == 0)
		{
			lrg_widget_set_width(LRG_WIDGET(form->self->form_area), width - 4.0f);
			lrg_widget_get_preferred_size(LRG_WIDGET(form->self->form_area), NULL, &box);
		}
		else
			lrg_text_layout_get_size(lines_layout(form, index, width), NULL, &box), box += 20.0f;
		return 32.0f + h + CLAMP(box, (gfloat)row->lines * 19.0f + 20.0f, 260.0f) + 12.0f;
	}
	return MAX(46.0f, 30.0f + h + 12.0f);
}

/* ── drawing ──────────────────────────────────────────────────────────── */

static void
paint_control(
	LatticeLrgView    *view,
	LatticeLrgForm    *form,
	LatticeLrgFormRow *row,
	guint              place,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor fg = lattice_lrg_color(p->text, row->enabled ? 1.0 : 0.45);
	GrlColor hot = lattice_lrg_color(p->highlight, row->enabled ? 1.0 : 0.45);
	GrlColor soft = lattice_lrg_color(p->dim, 0.35);
	const gchar *label = lattice_lrg_form_label(row);
	gfloat middle = y + height * 0.5f;

	switch (row->kind)
	{
	case LATTICE_LRG_FORM_SWITCH:
	{
		gboolean on = g_strcmp0(row->value, "true") == 0;
		GrlColor knob = lattice_lrg_color(on ? p->on_accent : p->text, row->enabled ? 1.0 : 0.45);
		GrlColor track = lattice_lrg_color(on ? p->accent : p->dim, on ? 1.0 : 0.40);
		GrlColor glow = lattice_lrg_color(p->accent, 0.5);

		if (on && self->effects.bloom)
			lrg_paint_list_shadow(list, x + width - 46.0f, middle - 12.0f, 46.0f, 24.0f, 12.0f, 10.0f, 0.0f, 0.0f, 0.0f, &glow);
		lrg_paint_list_rect(list, x + width - 46.0f, middle - 12.0f, 46.0f, 24.0f, 12.0f, &track);
		lrg_paint_list_circle(list, x + width - (on ? 12.0f : 34.0f), middle, 9.0f, &knob);
		break;
	}
	case LATTICE_LRG_FORM_NUMBER:
	{
		gfloat box = 62.0f;
		gfloat w = width - box - 14.0f;
		gdouble value = g_ascii_strtod(row->value != NULL ? row->value : "0", NULL);
		gfloat at = row->max > row->min ? (gfloat)CLAMP((value - row->min) / (row->max - row->min), 0.0, 1.0) : 0.0f;
		gfloat tw = lattice_lrg_label_width(self, label, 13.0f, LRG_FACE_MONO);

		if (w > 40.0f)
		{
			(void)lattice_lrg_view_hit(view, x - 8.0f, middle - 14.0f, w + 16.0f, 28.0f, HIT_SLIDE + (gint)place, NULL);
			lrg_paint_list_rect(list, x, middle - 2.5f, w, 5.0f, 2.5f, &soft);
			lrg_paint_list_rect(list, x, middle - 2.5f, w * at, 5.0f, 2.5f, &hot);
			lrg_paint_list_circle(list, x + w * at, middle, 7.5f, &hot);
		}
		lattice_lrg_paint_label(self, list, label, x + width - tw, middle - 8.0f, box, 13.0f, LRG_FACE_MONO, &fg);
		break;
	}
	case LATTICE_LRG_FORM_CHOICE:
	{
		gfloat w = lattice_lrg_label_width(self, label, 13.0f, LRG_FACE_REGULAR);
		gfloat inner = width - 56.0f;

		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_LEFT, NULL, x, middle - 14.0f, 26.0f, 28.0f, FALSE,
		                         HIT_LEFT + (gint)place);
		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_RIGHT, NULL, x + width - 26.0f, middle - 14.0f, 26.0f, 28.0f, FALSE,
		                         HIT_RIGHT + (gint)place);
		/* a colour shows itself */
		if (label[0] == '#' || strstr(label, "_color") != NULL || strcmp(label, "lattice_link") == 0)
		{
			LatticeLrgRgb rgb = lattice_lrg_theme_rgb(lattice_app_get_theme(self->app), label, p->dim);
			GrlColor own = lattice_lrg_color(rgb, 1.0);

			if (label[0] == '#')
				(void)lrg_color_parse(label, &own);
			lrg_paint_list_circle(list, x + 38.0f, middle, 7.0f, &own);
			inner -= 18.0f;
			w = MIN(w, inner);
			lattice_lrg_paint_label(self, list, label, x + 50.0f, middle - 8.0f, inner, 13.0f, LRG_FACE_REGULAR, &fg);
			break;
		}
		w = MIN(w, inner);
		lattice_lrg_paint_label(self, list, label, x + 28.0f + (inner - w) * 0.5f, middle - 8.0f, inner, 13.0f, LRG_FACE_REGULAR,
		                        &fg);
		break;
	}
	case LATTICE_LRG_FORM_ENTRY:
	case LATTICE_LRG_FORM_SECRET:
	case LATTICE_LRG_FORM_LIST:
	case LATTICE_LRG_FORM_ASK:
	{
		g_autofree gchar *text = NULL;
		gboolean empty;

		if (row->kind == LATTICE_LRG_FORM_LIST)
		{
			guint n = 0;
			const gchar *c;

			for (c = label; *c != '\0'; c++)
				n += *c == '\n' ? 1 : 0;
			n += *label != '\0' ? 1 : 0;
			text = n == 0 ? NULL : g_strdup_printf(n == 1 ? "%u entry" : "%u entries", n);
		}
		else if (row->kind != LATTICE_LRG_FORM_SECRET && *label != '\0')
			text = g_strdup(label);
		empty = text == NULL;
		if (empty)
			text = g_strdup(row->kind == LATTICE_LRG_FORM_SECRET ? (*label != '\0' ? label : "Click to type")
			                : row->kind == LATTICE_LRG_FORM_ASK ? "Default" : "Not set");
		if (form->editing && g_strcmp0(row->id, form->editing_id) == 0)
			break;
		lrg_paint_list_border(list, x, middle - 16.0f, width, 32.0f, 9.0f, 1.0f, &soft);
		{
			GrlColor c = empty ? lattice_lrg_color(p->dim, 1.0) : fg;

			lattice_lrg_paint_label(self, list, text, x + 11.0f, middle - 8.0f, width - 22.0f, 13.0f, LRG_FACE_REGULAR, &c);
		}
		break;
	}
	case LATTICE_LRG_FORM_BUTTON:
	{
		const gchar *text = *label != '\0' ? label : row->title;
		gfloat w = MIN(width, lattice_lrg_label_width(self, text, 13.0f, LRG_FACE_BOLD) + 28.0f);
		GrlColor c = lattice_lrg_color(row->danger ? p->error : p->highlight, row->enabled ? 1.0 : 0.45);
		GrlColor bg = lattice_lrg_color(row->danger ? p->error : p->highlight, row->enabled ? 0.14 : 0.04);

		lrg_paint_list_rect(list, x + width - w, middle - 15.0f, w, 30.0f, 9.0f, &bg);
		lrg_paint_list_border(list, x + width - w, middle - 15.0f, w, 30.0f, 9.0f, 1.0f, &c);
		lattice_lrg_paint_label(self, list, text, x + width - w + 14.0f, middle - 8.0f, w - 20.0f, 13.0f, LRG_FACE_BOLD, &c);
		break;
	}
	case LATTICE_LRG_FORM_ITEM:
	{
		GrlColor c = lattice_lrg_color(p->dim, 1.0);
		gfloat w = MIN(width - 24.0f, lattice_lrg_label_width(self, label, 12.5f, LRG_FACE_REGULAR));

		if (*label != '\0')
			lattice_lrg_paint_label(self, list, label, x + width - 22.0f - w, middle - 8.0f, width - 24.0f, 12.5f, LRG_FACE_REGULAR,
			                        &hot);
		lrg_paint_list_icon(list, LRG_ICON_CHEVRON_RIGHT, x + width - 14.0f, middle - 7.0f, 14.0f, 1.7f, &c);
		break;
	}
	default:
		break;
	}
}

static void
paint_rows(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	GrlColor warn = lattice_lrg_color(p->warning, 1.0);
	gint chosen = selected_place(form);
	gfloat total = 0.0f;
	gfloat top = 0.0f;
	gfloat bottom = 0.0f;
	gfloat at;
	guint i;

	for (i = 0; i < form->visible->len; i++)
	{
		gfloat h = row_height(form, i, width);

		if ((gint)i == chosen)
		{
			top = total;
			bottom = total + h;
		}
		total += h;
	}
	if (form->reveal && chosen >= 0)
		form->scroll = bottom - top > height ? top : CLAMP(form->scroll, bottom - height, top);
	form->reveal = FALSE;
	form->scroll = CLAMP(form->scroll, 0.0f, MAX(0.0f, total - height));

	lrg_paint_list_push_clip(list, x - 8.0f, y, width + 16.0f, height);
	at = y - form->scroll;
	for (i = 0; i < form->visible->len; i++)
	{
		guint index = g_array_index(form->visible, guint, i);
		LatticeLrgFormRow *row = g_ptr_array_index(form->rows, index);
		gfloat h = row_height(form, i, width);
		LrgTextLayout *layout = g_ptr_array_index(form->layouts, index);
		gfloat control = MIN(CONTROL, width * 0.45f);
		gfloat left = x;
		gfloat from = MAX(at, y);
		gfloat to = MIN(at + h, y + height);

		if (to <= from)
		{
			at += h;
			continue;
		}
		if (row->kind == LATTICE_LRG_FORM_HEADING)
		{
			lattice_lrg_paint_label(self, list, row->title, x, at + 16.0f, width, 15.0f, LRG_FACE_BOLD, &hot);
			if (layout != NULL)
				lrg_text_layout_paint(layout, list, x, at + 38.0f, &dim);
			at += h;
			continue;
		}
		if (row->kind == LATTICE_LRG_FORM_DRAWN)
		{
			if (form->funcs->draw != NULL)
				form->funcs->draw(view, form, row->id, list, x, at, width);
			at += h;
			continue;
		}
		if (row->kind == LATTICE_LRG_FORM_TEXT)
		{
			if (layout != NULL)
				lrg_text_layout_paint(layout, list, x, at + 8.0f, row->strong ? &fg : &dim);
			at += h;
			continue;
		}
		/* what is typed may be all a greyed button waits for: with an entry
		 * open it can be pressed, and is looked at again once that is given */
		if ((lattice_lrg_form_accepts(row) || form->editing) &&
		    lattice_lrg_view_hit(view, x - 8.0f, from, width + 16.0f, to - from, HIT_ROW + (gint)i, NULL) &&
		    lattice_lrg_form_accepts(row) && (gint)i != chosen)
			lattice_lrg_paint_selection(self, list, x - 8.0f, at, width + 16.0f, h, 0.3);
		if ((gint)i == chosen)
			lattice_lrg_paint_selection(self, list, x - 8.0f, at, width + 16.0f, h, 0.8);
		if (row->cells != NULL)
		{
			lattice_lrg_form_paint_cells(form, list, row->cells, x, at + 8.0f, width, 13.0f, LRG_FACE_REGULAR, &fg);
			at += h;
			continue;
		}
		if (row->mxc != NULL)
		{
			lattice_lrg_paint_avatar(self, list, row->id, row->title, *row->mxc != '\0' ? row->mxc : NULL, x + 2.0f,
			                         at + (h - 32.0f) * 0.5f, 32.0f);
			left += 44.0f;
		}
		{
			GrlColor c = lattice_lrg_color(row->danger && row->kind != LATTICE_LRG_FORM_BUTTON ? p->error : p->text,
			                               row->enabled ? 1.0 : 0.5);
			gfloat ty = layout != NULL || row->lines > 0 ? at + 8.0f : at + (h - 18.0f) * 0.5f;
			gfloat w = lattice_lrg_paint_label(self, list, row->title, left, ty, width - control - 34.0f - (left - x), 14.0f,
			                                   LRG_FACE_BOLD, &c);

			if (row->protects)
				lrg_paint_list_icon(list, LRG_ICON_LOCK, left + w + 8.0f, ty + 2.0f, 12.0f, 1.6f, &warn);
			if (layout != NULL)
				lrg_text_layout_paint(layout, list, left, at + 30.0f, &dim);
		}
		if (row->lines > 0)
		{
			gfloat texts = 0.0f;
			gfloat box;

			if (layout != NULL)
				lrg_text_layout_get_size(layout, NULL, &texts);
			box = at + 34.0f + texts;
			if (form->editing && g_strcmp0(row->id, form->editing_id) == 0)
				lrg_widget_allocate(LRG_WIDGET(self->form_area), x - lrg_widget_get_world_x(LRG_WIDGET(view)),
				                    box - lrg_widget_get_world_y(LRG_WIDGET(view)), width - 4.0f, at + h - 8.0f - box);
			else
			{
				GrlColor soft = lattice_lrg_color(p->dim, 0.35);

				lrg_paint_list_border(list, x, box, width - 4.0f, at + h - 8.0f - box, 9.0f, 1.0f, &soft);
				if (row->value != NULL && *row->value != '\0')
				{
					lrg_paint_list_push_clip(list, x, box, width - 4.0f, at + h - 8.0f - box);
					lrg_text_layout_paint(lines_layout(form, index, width), list, x + 12.0f, box + 10.0f, &fg);
					lrg_paint_list_pop_clip(list);
				}
				else
					lattice_lrg_paint_label(self, list, "Click to type", x + 12.0f, box + 10.0f, width - 24.0f, 13.5f, LRG_FACE_REGULAR,
					                        &dim);
			}
			at += h;
			continue;
		}
		/* cut in half at an edge it takes no clicks, and is only looked at */
		if (at >= y - h * 0.5f && at + h <= y + height + h * 0.5f)
			paint_control(view, form, row, i, list, x + width - control, at, control, h);
		if (form->editing && g_strcmp0(row->id, form->editing_id) == 0)
		{
			LrgWidget *editor = LRG_WIDGET(self->form_editor);

			/* over its control, wherever that was scrolled to */
			lrg_widget_allocate(editor, x + width - control - lrg_widget_get_world_x(LRG_WIDGET(view)),
			                    at + (h - 34.0f) * 0.5f - lrg_widget_get_world_y(LRG_WIDGET(view)), control, 34.0f);
		}
		at += h;
	}
	lrg_paint_list_pop_clip(list);
	if (form->visible->len == 0)
		lattice_lrg_paint_label(self, list, *query_of(form) != '\0' ? "Nothing found" : "Nothing here", x, y + 14.0f, width, 13.5f,
		                        LRG_FACE_REGULAR, &fg);
	if (total > height)
	{
		GrlColor bar = lattice_lrg_color(p->dim, 0.45);
		gfloat h = MAX(24.0f, height * height / total);

		lrg_paint_list_rect(list, x + width + 9.0f, y + (height - h) * form->scroll / (total - height), 3.0f, h, 1.5f, &bar);
	}
}

static void
form_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	gfloat x;
	gfloat y;
	gfloat w;
	gfloat h;
	gfloat search;

	if (self->form_search == NULL)
		return;
	place_sheet(form, width, height, &x, &y, &w, &h);
	search = MIN(240.0f, w * 0.36f);
	lrg_widget_set_visible(LRG_WIDGET(self->form_search), form != NULL && !form->small);
	lrg_widget_allocate(LRG_WIDGET(self->form_search), x + w - PAD - 38.0f - search, y + 13.0f, search, 36.0f);
}

static void
form_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	GrlColor veil = lattice_lrg_color(p->window, 0.45);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor hot = lattice_lrg_color(p->highlight, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	gfloat sx;
	gfloat sy;
	gfloat w;
	gfloat h;
	gfloat left;
	gfloat title;
	gfloat foot;
	guint i;

	if (form == NULL)
		return;
	place_sheet(form, width, height, &sx, &sy, &w, &h);
	sx += x;
	sy += y;
	if (!form->clear)
		lrg_paint_list_rect(list, x, y, width, height, 0.0f, &veil);
	lattice_lrg_paint_sheet(self, list, sx, sy, w, h);
	(void)lattice_lrg_view_hit(view, sx, sy, w, h, HIT_SHEET, NULL);

	left = sx + PAD;
	if (self->forms->len > 1)
	{
		lattice_lrg_paint_button(view, list, LRG_ICON_ARROW_LEFT, NULL, left - 6.0f, sy + 15.0f, 32.0f, 32.0f, FALSE, HIT_BACK);
		left += 34.0f;
	}
	lattice_lrg_paint_button(view, list, LRG_ICON_CROSS, NULL, sx + w - PAD - 28.0f, sy + 15.0f, 32.0f, 32.0f, FALSE, HIT_CLOSE);
	title = w - PAD * 2.0f - 40.0f - (left - sx - PAD) - (form->small ? 0.0f : MIN(240.0f, w * 0.36f) + 12.0f);
	lattice_lrg_paint_label(self, list, form->title, left, sy + 19.0f, MAX(40.0f, title), 19.0f, LRG_FACE_BOLD, &fg);

	left = sx + PAD + 4.0f;
	foot = form->note != NULL ? 34.0f : 10.0f;
	if (has_nav(form, w))
	{
		gfloat top = sy + HEAD + 8.0f;
		gfloat room = MAX(NAV_ROW, sy + h - 8.0f - top);
		gfloat all = (gfloat)(form->sections->len / 2) * NAV_ROW;

		/* the section that is shown is in sight; from there the wheel moves the list */
		for (i = 0; i + 1 < form->sections->len; i += 2)
			if (g_strcmp0(g_ptr_array_index(form->sections, i), form->section) == 0)
				break;
		if ((i / 2 != form->nav_at || room != form->nav_room) && i < form->sections->len)
		{
			form->nav_at = i / 2;
			form->nav_room = room;
			form->nav_scroll = CLAMP(form->nav_scroll, (gfloat)(i / 2 + 1) * NAV_ROW - room, (gfloat)(i / 2) * NAV_ROW);
		}
		form->nav_scroll = CLAMP(form->nav_scroll, 0.0f, MAX(0.0f, all - room));
		lrg_paint_list_push_clip(list, sx + 6.0f, top, NAV_WIDTH, room);
		view->clip_top = top;
		view->clip_bottom = top + room;
		for (i = 0; i + 1 < form->sections->len; i += 2)
		{
			gfloat at = top + (gfloat)(i / 2) * NAV_ROW - form->nav_scroll;
			gboolean on = *query_of(form) == '\0' && g_strcmp0(g_ptr_array_index(form->sections, i), form->section) == 0;
			gboolean over;

			if (at + NAV_ROW <= top || at >= top + room)
				continue;
			over = lattice_lrg_view_hit(view, sx + 10.0f, at, NAV_WIDTH - 14.0f, NAV_ROW - 2.0f, HIT_NAV + (gint)(i / 2), NULL);
			lattice_lrg_paint_selection(self, list, sx + 10.0f, at, NAV_WIDTH - 14.0f, NAV_ROW - 2.0f, on ? 1.0 : over ? 0.4 : 0.0);
			lattice_lrg_paint_label(self, list, g_ptr_array_index(form->sections, i + 1), sx + 24.0f, at + 7.5f, NAV_WIDTH - 40.0f,
			                        13.5f, on ? LRG_FACE_BOLD : LRG_FACE_REGULAR, on ? &hot : &fg);
		}
		view->clip_top = view->clip_bottom = 0.0f;
		lrg_paint_list_pop_clip(list);
		if (all > room)
		{
			GrlColor bar = lattice_lrg_color(p->dim, 0.45);
			gfloat length = MAX(24.0f, room * room / all);

			lrg_paint_list_rect(list, sx + NAV_WIDTH, top + (room - length) * form->nav_scroll / (all - room), 3.0f, length, 1.5f, &bar);
		}
		left += NAV_WIDTH;
	}
	else if (form->sections->len > 2)
	{
		/* too narrow for the list: one section's name, and the way on */
		for (i = 0; i + 1 < form->sections->len; i += 2)
			if (g_strcmp0(g_ptr_array_index(form->sections, i), form->section) == 0)
				lattice_lrg_paint_label(self, list, g_ptr_array_index(form->sections, i + 1), left + 34.0f, sy + HEAD + 6.0f, w * 0.6f,
				                        14.0f, LRG_FACE_BOLD, &hot);
		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_LEFT, NULL, left - 4.0f, sy + HEAD, 30.0f, 30.0f, FALSE,
		                         HIT_NAV + 10000);
		lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_RIGHT, NULL, sx + w - PAD - 30.0f, sy + HEAD, 30.0f, 30.0f, FALSE,
		                         HIT_NAV + 10001);
	}
	{
		gfloat top = sy + HEAD + (form->sections->len > 2 && !has_nav(form, w) ? 38.0f : 4.0f);

		paint_rows(view, form, list, left, top, sx + w - PAD - 10.0f - left, MAX(20.0f, sy + h - foot - top));
	}
	if (form->note != NULL)
		lattice_lrg_paint_label(self, list, form->note, left, sy + h - 27.0f, sx + w - PAD - left, 13.0f, LRG_FACE_REGULAR, &dim);
}

static void
slide_to(
	LatticeLrgForm *form,
	gint            place,
	gfloat          x
){
	LatticeLrgBackend *self = form->self;
	LatticeLrgFormRow *row;
	g_autofree gchar *value = NULL;

	if (place < 0 || (guint)place >= form->visible->len || form->slide_width <= 0.0f)
		return;
	row = row_at(form, (guint)place);
	value = lattice_lrg_form_slide(row, (x - form->slide_x) / form->slide_width);
	if (g_strcmp0(value, row->value) == 0)
		return;
	if (form->funcs->live)
	{
		give_value(form, row->id, value);
		return;
	}
	/* shown while it is dragged, given when it is let go */
	g_free(row->value);
	row->value = g_steal_pointer(&value);
	lattice_lrg_wake(self);
}

/* Whether a point is over the list of sections. */
static gboolean
over_nav(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	gfloat          x
){
	gfloat sx;
	gfloat sy;
	gfloat w;
	gfloat h;

	place_sheet(form, lrg_widget_get_width(LRG_WIDGET(view)), lrg_widget_get_height(LRG_WIDGET(view)), &sx, &sy, &w, &h);
	x -= lrg_widget_get_world_x(LRG_WIDGET(view)) + sx;
	return has_nav(form, w) && x >= 0.0f && x < NAV_WIDTH;
}

/*
 * press_beside_entry:
 *
 * Something was pressed with an entry open.  What was typed is given first,
 * and that makes the rows anew: a poll gets a line more, its button is not
 * grey any more.  So the press is kept as the row it was on, not as a
 * place, and form_event() does it when the button is let go.
 */
static void
press_beside_entry(
	LatticeLrgView      *view,
	LatticeLrgForm      *form,
	const LatticeLrgHit *hit,
	const LrgUIEvent    *event
){
	gint id = hit != NULL ? hit->id : 0;
	gint first = id >= HIT_ROW && id < HIT_LEFT ? HIT_ROW : id >= HIT_LEFT && id < HIT_RIGHT ? HIT_LEFT
	             : id >= HIT_RIGHT && id < HIT_SLIDE ? HIT_RIGHT : 0;

	if (first != 0 && (guint)(id - first) < form->visible->len && lrg_ui_event_get_button(event) == 0)
	{
		form->pressed_id = g_strdup(row_at(form, (guint)(id - first))->id);
		form->pressed_dir = first == HIT_LEFT ? -1 : first == HIT_RIGHT ? 1 : 0;
		form->pressed_x = lrg_ui_event_get_x(event);
		form->pressed_y = lrg_ui_event_get_y(event);
	}
	commit_editing(view->lattice);
}

/* The button let go: whether that was on the row that was pressed. */
static gboolean
let_go(
	LatticeLrgView   *view,
	LatticeLrgForm   *form,
	const LrgUIEvent *event
){
	g_autofree gchar *id = g_steal_pointer(&form->pressed_id);
	const LatticeLrgHit *hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
	gint place = place_of(form, id);
	gint dir = form->pressed_dir;
	gboolean still = fabsf(lrg_ui_event_get_x(event) - form->pressed_x) < 8.0f &&
	                 fabsf(lrg_ui_event_get_y(event) - form->pressed_y) < 8.0f;

	if (id == NULL)
		return FALSE;
	view->pressed = -1;
	if (place < 0 || (!still && (hit == NULL || hit->id != (dir < 0 ? HIT_LEFT : dir > 0 ? HIT_RIGHT : HIT_ROW) + place)))
		return TRUE;
	(void)lattice_lrg_form_ref(form);
	if (dir != 0)
		nudge(form, place, dir);
	else
		activate(form, place);
	lattice_lrg_form_unref(form);
	return TRUE;
}

static gboolean
form_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	LatticeLrgForm *form = lattice_lrg_form_top(self);
	const LatticeLrgHit *hit;
	gint slide = -1;
	gint id;

	if (form == NULL)
		return FALSE;
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_SCROLL:
		if (over_nav(view, form, lrg_ui_event_get_x(event)))
			form->nav_scroll -= lrg_ui_event_get_scroll_y(event) * 60.0f;
		else
			form->scroll -= lrg_ui_event_get_scroll_y(event) * 60.0f;
		lattice_lrg_wake(self);
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
		g_clear_pointer(&form->pressed_id, g_free);
		if (form->editing)
		{
			g_autofree gchar *slider = hit != NULL && hit->id >= HIT_SLIDE && hit->id < HIT_NAV &&
			                           (guint)(hit->id - HIT_SLIDE) < form->visible->len
			                           ? g_strdup(row_at(form, (guint)(hit->id - HIT_SLIDE))->id) : NULL;

			press_beside_entry(view, form, hit, event);
			if (form->pressed_id != NULL)
				return TRUE;
			if (slider != NULL)
			{
				slide = place_of(form, slider);
				if (slide < 0)
					return TRUE;
			}
		}
		if (hit != NULL && hit->id >= HIT_SLIDE && hit->id < HIT_NAV)
		{
			form->sliding = (slide >= 0 ? slide : hit->id - HIT_SLIDE) + 1;
			form->slide_x = hit->x + 8.0f;
			form->slide_width = hit->width - 16.0f;
			select_place(form, form->sliding - 1);
			slide_to(form, form->sliding - 1, lrg_ui_event_get_x(event));
			return TRUE;
		}
		break;
	case LRG_UI_EVENT_MOUSE_MOVE:
		if (form->sliding > 0)
			slide_to(form, form->sliding - 1, lrg_ui_event_get_x(event));
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		if (form->sliding > 0)
		{
			guint place = (guint)form->sliding - 1;

			form->sliding = 0;
			view->pressed = -1;
			if (!form->funcs->live && place < form->visible->len)
				give_value(form, row_at(form, place)->id, row_at(form, place)->value);
			return TRUE;
		}
		if (let_go(view, form, event))
			return TRUE;
		break;
	default:
		break;
	}
	hit = lattice_lrg_view_clicked(view, event);
	id = hit != NULL ? hit->id : 0;
	(void)lattice_lrg_form_ref(form);
	if (id == HIT_BACK)
		leave(form);
	else if (id >= LATTICE_LRG_FORM_HIT)
	{
		if (form->funcs->hit != NULL)
			form->funcs->hit(form, id - LATTICE_LRG_FORM_HIT);
	}
	else if (id == HIT_CLOSE && (form->funcs->may_close == NULL || form->funcs->may_close(form)))
		lattice_lrg_close_forms(self);
	else if (id == HIT_NAV + 10000 || id == HIT_NAV + 10001)
		turn_section(form, id == HIT_NAV + 10000 ? -1 : 1);
	else if (id >= HIT_NAV)
		show_section(form, (guint)(id - HIT_NAV));
	else if (id >= HIT_RIGHT && id < HIT_SLIDE)
		nudge(form, id - HIT_RIGHT, 1);
	else if (id >= HIT_LEFT && id < HIT_RIGHT)
		nudge(form, id - HIT_LEFT, -1);
	else if (id >= HIT_ROW && id < HIT_LEFT)
		activate(form, id - HIT_ROW);
	lattice_lrg_form_unref(form);
	return TRUE;
}

static const LatticeLrgViewFuncs form_funcs = { NULL, form_layout, form_paint, NULL, NULL, form_event };

void
lattice_lrg_form_build(
	LatticeLrgBackend *self
){
	self->forms = g_ptr_array_new();
	self->form_view = lattice_lrg_view_new(self, &form_funcs, NULL, NULL);
	self->form_search = lrg_text_input_new_with_placeholder("Search");
	self->form_editor = lrg_text_input_new_with_placeholder("");
	g_signal_connect(self->form_search, "text-changed", G_CALLBACK(on_search_changed), self);
	g_signal_connect(self->form_search, "submitted", G_CALLBACK(on_search_submitted), self);
	g_signal_connect(self->form_editor, "submitted", G_CALLBACK(on_editor_submitted), self);
	lrg_container_add_child(LRG_CONTAINER(self->form_view), LRG_WIDGET(self->form_search));
	lrg_container_add_child(LRG_CONTAINER(self->form_view), LRG_WIDGET(self->form_editor));
	g_object_unref(self->form_search);
	g_object_unref(self->form_editor);
	lrg_widget_set_visible(LRG_WIDGET(self->form_editor), FALSE);
	self->form_area = lrg_text_area_new();
	lrg_text_layout_set_fonts(lrg_text_area_get_layout(self->form_area), self->faces[LRG_FACE_MONO], self->faces[LRG_FACE_MONO],
	                          NULL, self->faces[LRG_FACE_MONO]);
	lrg_text_layout_set_font_size(lrg_text_area_get_layout(self->form_area), 13.5f);
	lrg_text_area_set_max_height(self->form_area, 260.0f);
	lrg_text_area_set_submit_on_enter(self->form_area, TRUE);
	g_signal_connect(self->form_area, "submit", G_CALLBACK(on_area_submitted), self);
	g_signal_connect(self->form_area, "changed", G_CALLBACK(on_area_changed), self);
	lrg_container_add_child(LRG_CONTAINER(self->form_view), LRG_WIDGET(self->form_area));
	g_object_unref(self->form_area);
	lrg_widget_set_visible(LRG_WIDGET(self->form_area), FALSE);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->form_view));
	g_object_unref(self->form_view);
	lrg_widget_set_visible(LRG_WIDGET(self->form_view), FALSE);
}

gboolean
lattice_lrg_form_is_open(
	LatticeLrgBackend *self
){
	return lattice_lrg_form_top(self) != NULL;
}
