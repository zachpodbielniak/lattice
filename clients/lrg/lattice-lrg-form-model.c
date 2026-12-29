/* lattice-lrg-form-model.c - the rows of a form, without drawing them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A form is a list of typed rows in sections: preferences, room settings,
 * devices.  This file has the rows, what a search finds in them, where a key
 * moves, and the rows of two forms that are made from a table of the
 * library's: the preferences (from the configuration schema) and the scene
 * editor (from the scene keys).  lattice-lrg-form.c shows them.
 */

#include "lattice-lrg-models.h"

#include <math.h>
#include <string.h>

static void
row_free(
	gpointer data
){
	LatticeLrgFormRow *row = data;

	g_free(row->id);
	g_free(row->section);
	g_free(row->title);
	g_free(row->detail);
	g_free(row->value);
	g_free(row->mxc);
	g_strfreev(row->choices);
	g_strfreev(row->labels);
	g_strfreev(row->cells);
	g_free(row);
}

GPtrArray *
lattice_lrg_form_rows_new(void)
{
	return g_ptr_array_new_with_free_func(row_free);
}

/* Adds a row; the texts are copied.  The array owns what is returned. */
LatticeLrgFormRow *
lattice_lrg_form_add(
	GPtrArray             *rows,
	LatticeLrgFormRowKind  kind,
	const gchar           *section,
	const gchar           *id,
	const gchar           *title,
	const gchar           *detail
){
	LatticeLrgFormRow *row = g_new0(LatticeLrgFormRow, 1);

	row->kind = kind;
	row->section = g_strdup(section != NULL ? section : "");
	row->id = g_strdup(id != NULL ? id : "");
	row->title = g_strdup(title != NULL ? title : "");
	row->detail = g_strdup(detail);
	row->enabled = TRUE;
	g_ptr_array_add(rows, row);
	return row;
}

/* The same with what it shows on its right; never NULL. */
LatticeLrgFormRow *
lattice_lrg_form_row(
	GPtrArray             *rows,
	LatticeLrgFormRowKind  kind,
	const gchar           *section,
	const gchar           *id,
	const gchar           *title,
	const gchar           *detail,
	const gchar           *value
){
	LatticeLrgFormRow *row = lattice_lrg_form_add(rows, kind, section, id, title, detail);

	row->value = g_strdup(value != NULL ? value : "");
	return row;
}

LatticeLrgFormRow *
lattice_lrg_form_find(
	GPtrArray   *rows,
	const gchar *id
){
	guint i;

	for (i = 0; id != NULL && *id != '\0' && i < rows->len; i++)
		if (strcmp(((LatticeLrgFormRow *)g_ptr_array_index(rows, i))->id, id) == 0)
			return g_ptr_array_index(rows, i);
	return NULL;
}

/* Whether the keys can stop on a row. */
gboolean
lattice_lrg_form_accepts(
	const LatticeLrgFormRow *row
){
	return row->kind != LATTICE_LRG_FORM_HEADING && row->kind != LATTICE_LRG_FORM_TEXT &&
	       row->kind != LATTICE_LRG_FORM_DRAWN && row->enabled;
}

static gboolean
contains(
	const gchar *text,
	const gchar *folded
){
	g_autofree gchar *own = text != NULL ? g_utf8_casefold(text, -1) : NULL;

	return own != NULL && strstr(own, folded) != NULL;
}

/*
 * lattice_lrg_form_visible:
 *
 * The rows shown, as indices: those of @section, or, while something is
 * searched for, every section's that match, under their headings.
 */
GArray *
lattice_lrg_form_visible(
	GPtrArray   *rows,
	const gchar *section,
	const gchar *query
){
	GArray *out = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autofree gchar *folded = NULL;
	gint heading = -1;
	guint i;

	if (query != NULL && *query != '\0')
		folded = g_utf8_casefold(query, -1);
	for (i = 0; i < rows->len; i++)
	{
		LatticeLrgFormRow *row = g_ptr_array_index(rows, i);

		if (folded == NULL)
		{
			if (section == NULL || strcmp(row->section, section) == 0)
				g_array_append_val(out, i);
			continue;
		}
		if (row->kind == LATTICE_LRG_FORM_HEADING)
		{
			heading = (gint)i;
			continue;
		}
		if (!contains(row->title, folded) && !contains(row->detail, folded) && !contains(row->id, folded))
			continue;
		if (heading >= 0)
		{
			guint h = (guint)heading;

			g_array_append_val(out, h);
			heading = -1;
		}
		g_array_append_val(out, i);
	}
	return out;
}

/*
 * lattice_lrg_form_step:
 *
 * The place in @visible @count rows from @from that the keys can stop on;
 * @from itself when there is none that way, -1 when there is none at all.
 */
gint
lattice_lrg_form_step(
	GPtrArray *rows,
	GArray    *visible,
	gint       from,
	gint       count
){
	gint dir = count >= 0 ? 1 : -1;
	gint left = ABS(count);
	gint best = from;
	gint at;

	if (from < 0 || (guint)from >= visible->len ||
	    !lattice_lrg_form_accepts(g_ptr_array_index(rows, g_array_index(visible, guint, from))))
	{
		best = -1;
		left = MAX(left, 1);
		from = from < 0 ? -1 : MIN(from, (gint)visible->len);
		if (from < 0)
			dir = 1;
	}
	for (at = from + dir; left > 0 && at >= 0 && at < (gint)visible->len; at += dir)
	{
		if (!lattice_lrg_form_accepts(g_ptr_array_index(rows, g_array_index(visible, guint, at))))
			continue;
		best = at;
		left--;
	}
	if (best >= 0)
		return best;
	/* nothing that way: the first there is */
	for (at = 0; at < (gint)visible->len; at++)
		if (lattice_lrg_form_accepts(g_ptr_array_index(rows, g_array_index(visible, guint, at))))
			return at;
	return -1;
}

/* A number the way it is written in a file: no more digits than it needs. */
gchar *
lattice_lrg_format_number(
	gdouble value,
	gdouble step
){
	gchar text[G_ASCII_DTOSTR_BUF_SIZE];
	gint digits = step >= 1.0 ? 0 : step >= 0.1 ? 1 : 2;
	g_autofree gchar *format = g_strdup_printf("%%.%df", digits);
	gdouble rounded = step > 0.0 ? round(value / step) * step : value;

	/* no "-0" */
	if (fabs(rounded) < 1e-9)
		rounded = 0.0;
	(void)g_ascii_formatd(text, sizeof(text), format, rounded);
	return g_strdup(text);
}

/*
 * lattice_lrg_form_nudge:
 *
 * The value one step to the right (@dir 1) or left (-1): the next choice,
 * the number moved, a switch turned.  NULL when it cannot move.
 */
gchar *
lattice_lrg_form_nudge(
	const LatticeLrgFormRow *row,
	gint                     dir
){
	switch (row->kind)
	{
	case LATTICE_LRG_FORM_SWITCH:
		return g_strdup(g_strcmp0(row->value, "true") == 0 ? "false" : "true");
	case LATTICE_LRG_FORM_CHOICE:
	{
		gint n = row->choices != NULL ? (gint)g_strv_length(row->choices) : 0;
		gint at;

		if (n == 0)
			return NULL;
		for (at = 0; at < n; at++)
			if (g_strcmp0(row->choices[at], row->value) == 0)
				break;
		at = at == n ? 0 : at + dir;
		return at < 0 || at >= n ? NULL : g_strdup(row->choices[at]);
	}
	case LATTICE_LRG_FORM_NUMBER:
	{
		gdouble value = g_ascii_strtod(row->value != NULL ? row->value : "0", NULL);
		gdouble moved = CLAMP(value + dir * row->step, row->min, row->max);

		return fabs(moved - value) < 1e-9 ? NULL : lattice_lrg_format_number(moved, row->step);
	}
	default:
		return NULL;
	}
}

/* The number a slider gives at @fraction of its way. */
gchar *
lattice_lrg_form_slide(
	const LatticeLrgFormRow *row,
	gdouble                  fraction
){
	return lattice_lrg_format_number(row->min + CLAMP(fraction, 0.0, 1.0) * (row->max - row->min), row->step);
}

/* What stands for a value: a choice's label, else the value. */
const gchar *
lattice_lrg_form_label(
	const LatticeLrgFormRow *row
){
	guint i;

	for (i = 0; row->choices != NULL && row->labels != NULL && row->choices[i] != NULL && row->labels[i] != NULL; i++)
		if (g_strcmp0(row->choices[i], row->value) == 0)
			return row->labels[i];
	return row->value != NULL ? row->value : "";
}

/* ── the preferences ──────────────────────────────────────────────────── */

/* The page of an option: its first part ("ui" of "ui.tui.keymap"). */
static gchar *
page_of_key(
	const gchar *key
){
	const gchar *dot = strchr(key, '.');

	return dot != NULL ? g_strndup(key, (gsize)(dot - key)) : g_strdup(key);
}

/* An option's value as text, a list with a line for each entry. */
gchar *
lattice_lrg_option_text(
	LatticeConfig             *config,
	const LatticeConfigOption *option
){
	gchar *value;

	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		return g_strdup(lattice_config_get_boolean(config, option->key) ? "true" : "false");
	case LATTICE_CONFIG_TYPE_INT:
		return g_strdup_printf("%" G_GINT64_FORMAT, lattice_config_get_int(config, option->key));
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = lattice_config_get_string_list(config, option->key);

		return list != NULL ? g_strjoinv("\n", list) : g_strdup("");
	}
	default:
		value = lattice_config_get_string(config, option->key);
		return value != NULL ? value : g_strdup("");
	}
}

/*
 * lattice_lrg_option_write:
 *
 * Stores text as the option's value; the configuration checks it.  Whether
 * to ask first is the caller's to have done.
 */
gboolean
lattice_lrg_option_write(
	LatticeConfig  *config,
	const gchar    *key,
	const gchar    *value,
	GError        **error
){
	const LatticeConfigOption *option = lattice_config_schema_lookup(key);

	if (option == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "no option %s", key);
		return FALSE;
	}
	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		return lattice_config_set_boolean(config, key, strcmp(value, "true") == 0, error);
	case LATTICE_CONFIG_TYPE_INT:
	{
		gint64 number = 0;

		/* "1O" is not 1 */
		if (!g_ascii_string_to_signed(value, 10, G_MININT64, G_MAXINT64, &number, error))
			return FALSE;
		return lattice_config_set_int(config, key, number, error);
	}
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = *value != '\0' ? g_strsplit(value, "\n", -1) : g_new0(gchar *, 1);

		return lattice_config_set_string_list(config, key, (const gchar * const *)list, error);
	}
	default:
		return lattice_config_set_string(config, key, value, error);
	}
}

/*
 * lattice_lrg_prefs_rows:
 *
 * Every option of the schema: a page for each top section, a heading for
 * each section in it.  @themes (nullable) are offered for ui.theme.
 */
void
lattice_lrg_prefs_rows(
	GPtrArray     *rows,
	LatticeConfig *config,
	GListModel    *themes
){
	guint n = lattice_config_schema_get_n_options();
	guint i;

	for (i = 0; i < n; i++)
	{
		const LatticeConfigOption *option = lattice_config_schema_get_option(i);
		g_autofree gchar *page = page_of_key(option->key);
		g_autofree gchar *title = lattice_config_option_get_title(option);
		g_autofree gchar *summary = lattice_config_option_get_summary(option);
		g_autofree gchar *detail = NULL;
		LatticeLrgFormRowKind kind = LATTICE_LRG_FORM_ENTRY;
		LatticeLrgFormRow *row;
		guint k;

		if (!lattice_config_option_is_for_this_system(option))
			continue;
		if (option->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			(void)lattice_lrg_form_add(rows, LATTICE_LRG_FORM_HEADING, page, NULL, title, summary);
			continue;
		}
		switch (option->type)
		{
		case LATTICE_CONFIG_TYPE_BOOLEAN:
			kind = LATTICE_LRG_FORM_SWITCH;
			break;
		case LATTICE_CONFIG_TYPE_INT:
			kind = LATTICE_LRG_FORM_NUMBER;
			break;
		case LATTICE_CONFIG_TYPE_ENUM:
			kind = LATTICE_LRG_FORM_CHOICE;
			break;
		case LATTICE_CONFIG_TYPE_STRING_LIST:
			kind = LATTICE_LRG_FORM_LIST;
			break;
		default:
			/* its choices come from a provider, when it is opened */
			if ((option->flags & LATTICE_CONFIG_FLAG_DYNAMIC) != 0)
				kind = LATTICE_LRG_FORM_ASK;
			break;
		}
		detail = g_strdup_printf("%s%s", summary,
		                         (option->flags & LATTICE_CONFIG_FLAG_RESTART) != 0 ? " Takes effect after a restart." : "");
		row = lattice_lrg_form_add(rows, kind, page, option->key, title, detail);
		row->value = lattice_lrg_option_text(config, option);
		row->protects = (option->flags & LATTICE_CONFIG_FLAG_SECURITY) != 0;
		/* only the plugins' page writes these: it asks first */
		if (strcmp(option->key, "plugins.enable") == 0 || strcmp(option->key, "plugins.grants") == 0)
			row->enabled = FALSE;
		if (kind == LATTICE_LRG_FORM_NUMBER)
		{
			row->min = (gdouble)option->min;
			row->max = (gdouble)option->max;
			row->step = 1.0;
		}
		else if (kind == LATTICE_LRG_FORM_CHOICE)
			row->choices = lattice_config_option_get_choices(option);
		else if (themes != NULL && strcmp(option->key, "ui.theme") == 0)
		{
			g_autoptr(GStrvBuilder) nicks = g_strv_builder_new();
			g_autoptr(GStrvBuilder) labels = g_strv_builder_new();

			row->kind = LATTICE_LRG_FORM_CHOICE;
			for (k = 0; k < g_list_model_get_n_items(themes); k++)
			{
				g_autoptr(LatticeTheme) theme = g_list_model_get_item(themes, k);

				g_strv_builder_add(nicks, lattice_theme_get_nick(theme));
				g_strv_builder_add(labels, lattice_theme_get_label(theme));
			}
			row->choices = g_strv_builder_end(nicks);
			row->labels = g_strv_builder_end(labels);
		}
	}
}

/* ── the scene editor ─────────────────────────────────────────────────── */

/* The colours of a theme worth offering, besides "#rrggbb" typed in. */
static const gchar *const scene_colors[] = {
	"window_bg_color", "window_fg_color", "view_bg_color", "card_bg_color", "accent_bg_color", "accent_color",
	"success_color", "warning_color", "error_color", "lattice_link", NULL
};

/*
 * lattice_lrg_scene_rows:
 *
 * A row for every key a scene has, with the value of @scene; @changed
 * (key -> text) are those that were edited and win.
 */
void
lattice_lrg_scene_rows(
	GPtrArray    *rows,
	LatticeScene *scene,
	GHashTable   *changed
){
	g_autofree gchar *last = NULL;
	guint i;

	for (i = 0; i < lattice_scene_get_n_keys(); i++)
	{
		LatticeSceneKeyType type;
		gdouble min = 0.0;
		gdouble max = 0.0;
		const gchar *choices = NULL;
		const gchar *description = NULL;
		const gchar *key = lattice_scene_get_key(i, &type, &min, &max, &choices, &description);
		g_autofree gchar *section = page_of_key(key);
		g_autofree gchar *title = g_strdup(strchr(key, '.') != NULL ? strchr(key, '.') + 1 : key);
		const gchar *edited = changed != NULL ? g_hash_table_lookup(changed, key) : NULL;
		LatticeLrgFormRow *row;

		g_strdelimit(title, "-_", ' ');
		title[0] = g_ascii_toupper(title[0]);
		/* "color2" reads better with a space */
		if (g_str_has_prefix(title, "Color") && (title[5] == '\0' || g_ascii_isdigit(title[5])))
		{
			gchar *spaced = g_strdup_printf(title[5] != '\0' ? "Colour %s" : "Colour%s", title + 5);

			g_free(title);
			title = spaced;
		}
		if (g_strcmp0(section, last) != 0)
		{
			g_free(last);
			last = g_strdup(section);
		}
		row = lattice_lrg_form_add(rows, type == LATTICE_SCENE_KEY_NUMBER ? LATTICE_LRG_FORM_NUMBER : LATTICE_LRG_FORM_CHOICE,
		                           section, key, title, description);
		row->value = g_strdup(edited != NULL ? edited : lattice_scene_get_text(scene, key));
		switch (type)
		{
		case LATTICE_SCENE_KEY_NUMBER:
			row->min = min;
			row->max = max;
			row->step = max - min <= 2.0 ? 0.01 : max - min <= 12.0 ? 0.1 : 1.0;
			break;
		case LATTICE_SCENE_KEY_COLOR:
			row->choices = g_strdupv((gchar **)scene_colors);
			row->typed = TRUE;
			break;
		default:
			row->choices = g_strsplit(choices != NULL ? choices : "", "|", -1);
			row->typed = type == LATTICE_SCENE_KEY_EFFECT;
			break;
		}
	}
}

/*
 * lattice_lrg_scene_yaml:
 *
 * A scene file that says only what @changed (key -> text) changes of the
 * scene @parent.
 */
gchar *
lattice_lrg_scene_yaml(
	const gchar *name,
	const gchar *parent,
	GHashTable  *changed
){
	GString *out = g_string_new(NULL);
	g_autofree gchar *last = g_strdup("");
	g_autofree gchar *quoted = NULL;
	guint i;

	quoted = g_strescape(name, NULL);
	g_string_append_printf(out, "name: \"%s\"\nextends: %s\n", quoted, parent);
	/* in the table's order, so that a section is written once */
	for (i = 0; i < lattice_scene_get_n_keys(); i++)
	{
		LatticeSceneKeyType type;
		const gchar *key = lattice_scene_get_key(i, &type, NULL, NULL, NULL, NULL);
		const gchar *value = g_hash_table_lookup(changed, key);
		g_autofree gchar *section = page_of_key(key);

		if (value == NULL || strchr(key, '.') == NULL)
			continue;
		if (strcmp(section, last) != 0)
		{
			g_string_append_printf(out, "%s:\n", section);
			g_free(last);
			last = g_strdup(section);
		}
		if (type == LATTICE_SCENE_KEY_NUMBER)
			g_string_append_printf(out, "  %s: %s\n", strchr(key, '.') + 1, value);
		else
		{
			g_autofree gchar *text = g_strescape(value, NULL);

			g_string_append_printf(out, "  %s: \"%s\"\n", strchr(key, '.') + 1, text);
		}
	}
	return g_string_free(out, FALSE);
}

/* A file name for a scene called @name: letters, digits, dashes; NULL when
 * nothing is left of it. */
gchar *
lattice_lrg_scene_nick(
	const gchar *name
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = name; *p != '\0' && out->len < 48; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (out->len > 0 && out->str[out->len - 1] != '-')
			g_string_append_c(out, '-');
	}
	while (out->len > 0 && out->str[out->len - 1] == '-')
		g_string_truncate(out, out->len - 1);
	return g_string_free(out, out->len == 0);
}

/* ── the size of messages ─────────────────────────────────────────────── */

/*
 * lattice_lrg_font_size:
 *
 * The size in "Inter 11", a font as Pango writes it, in the canvas's units
 * (points are a third larger); the usual one without a size.
 */
gfloat
lattice_lrg_font_size(
	const gchar *font
){
	const gchar *last = font != NULL ? strrchr(font, ' ') : NULL;
	gdouble points;

	last = last != NULL ? last + 1 : font;
	if (last == NULL || !g_ascii_isdigit(*last))
		return LATTICE_LRG_TEXT_SIZE;
	points = g_ascii_strtod(last, NULL);
	return points < 1.0 ? LATTICE_LRG_TEXT_SIZE : (gfloat)CLAMP(points * 4.0 / 3.0, 8.0, 48.0);
}

/* ── a new poll ───────────────────────────────────────────────────────── */

/*
 * lattice_lrg_poll_answers_settle:
 *
 * An answer was typed or emptied: those that are written close up, and one
 * empty line follows for the next, two lines at least.
 */
void
lattice_lrg_poll_answers_settle(
	GPtrArray *answers
){
	guint i;

	for (i = answers->len; i > 0; i--)
	{
		g_strstrip(g_ptr_array_index(answers, i - 1));
		if (*(gchar *)g_ptr_array_index(answers, i - 1) == '\0')
			g_ptr_array_remove_index(answers, i - 1);
	}
	do
		if (answers->len < LATTICE_POLL_MAX_ANSWERS)
			g_ptr_array_add(answers, g_strdup(""));
	while (answers->len < LATTICE_POLL_MIN_ANSWERS);
}
