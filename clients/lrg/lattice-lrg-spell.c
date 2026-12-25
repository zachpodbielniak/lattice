/* lattice-lrg-spell.c - spelling in the composer (composer.spellcheck)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library's checker (enchant-2) finds the words; here they are
 * underlined while the user writes, and M-x spell-suggest (M-$, or a right
 * click on one) offers others.  The dictionary is loaded on a worker thread
 * at the first use.
 */

#include "lattice-lrg-private.h"

#include <string.h>

static void
on_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeLrgBackend) self = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	self->spell = lattice_spell_checker_new_finish(result, &error);
	if (self->spell == NULL)
		g_debug("no spell checking: %s", error->message);
	else if (self->app != NULL)
		lattice_lrg_panes_foreach(self, lattice_lrg_spell_mark);
}

/* The checker, or NULL while there is none (yet). */
static LatticeSpellChecker *
checker(
	LatticeLrgBackend *self
){
	if (!lattice_config_get_boolean(self->config, "composer.spellcheck"))
		return NULL;
	if (!self->spell_tried && lattice_spell_is_supported())
	{
		self->spell_tried = TRUE;
		lattice_spell_checker_new_async(NULL, NULL, on_ready, g_object_ref(self));
	}
	return self->spell;
}

/* A draft longer than this is not looked through at every key */
#define SPELL_MAX (8 * 1024)

/* Underlines what is not in the dictionary.  A command is no sentence. */
void
lattice_lrg_spell_mark(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LatticeSpellChecker *spell;
	LrgTextLayout *layout;
	const gchar *text;
	GrlColor c;
	gsize from = 0;
	gsize start;
	gsize end;

	if (pane->entry == NULL)
		return;
	spell = checker(self);
	text = lrg_text_area_get_text(pane->entry);
	/* a word that an input method is still making is not wrong yet */
	if (lrg_text_area_get_preedit(pane->entry) != NULL && *lrg_text_area_get_preedit(pane->entry) != '\0')
		return;
	layout = lrg_text_area_get_layout(pane->entry);
	lrg_text_layout_clear_spans(layout);
	c = lattice_lrg_color(self->palette.error, 1.0);
	while (spell != NULL && *text != '/' && strlen(text) <= SPELL_MAX && lattice_spell_checker_next_misspelled(spell, text, from, &start, &end))
	{
		/* not the one being written: its end is not known */
		if (lrg_text_area_get_cursor(pane->entry) != end)
			lrg_text_layout_add_span(layout, start, end, LRG_TEXT_LAYOUT_STYLE_UNDERLINE, &c, NULL, 1.0f, NULL);
		from = end;
	}
	lrg_text_area_layout_changed(pane->entry);
	lattice_lrg_wake(self);
}

/* ── other words for one ──────────────────────────────────────────────── */

typedef struct
{
	LatticeChatController *controller;   /* whose message it is in */
	gchar                 *word;
	gsize                  start;
	GStrv                  others;
} Offer;

static void
offer_free(
	gpointer data
){
	Offer *o = data;

	g_object_unref(o->controller);
	g_free(o->word);
	g_strfreev(o->others);
	g_free(o);
}

static void
offer_fill(
	LatticeLrgForm *form
){
	Offer *o = form->data;
	guint i;

	for (i = 0; o->others != NULL && o->others[i] != NULL && i < 9; i++)
	{
		g_autofree gchar *id = g_strdup_printf("word:%u", i);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, o->others[i], NULL, NULL);
	}
	if (i == 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "The dictionary knows nothing like it.", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "ignore", "It is right", "Not marked again until lattice ends.", NULL);
}

static void
offer_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Offer *o = form->data;
	LatticeLrgPane *pane = lattice_lrg_pane_with(self, o->controller);
	const gchar *text = pane != NULL ? lrg_text_area_get_text(pane->entry) : NULL;
	guint at = g_str_has_prefix(id, "word:") ? (guint)atoi(id + 5) : 0;

	if (strcmp(id, "ignore") == 0 && self->spell != NULL)
		lattice_spell_checker_ignore_word(self->spell, o->word);
	/* only when the word is still where it was */
	else if (text != NULL && strlen(text) >= o->start + strlen(o->word) && strncmp(text + o->start, o->word, strlen(o->word)) == 0 &&
	         o->others != NULL && at < g_strv_length(o->others))
		lrg_text_area_replace_range(pane->entry, o->start, o->start + strlen(o->word), o->others[at]);
	lattice_lrg_panes_foreach(self, lattice_lrg_spell_mark);
	lattice_lrg_close_form(form);
}

static const LatticeLrgFormFuncs offer_funcs = { .name = "spelling", .fill = offer_fill, .act = offer_act };

/* Other words for the one at the cursor, or the last marked one before it. */
void
lattice_lrg_spell_offer(
	LatticeLrgBackend *self
){
	LatticeLrgPane *pane = self->pane;
	LatticeSpellChecker *spell = checker(self);
	g_autofree gchar *title = NULL;
	const gchar *text;
	LatticeLrgForm *form;
	Offer *o;
	gboolean found = FALSE;
	gsize from = 0;
	gsize start = 0;
	gsize end = 0;
	gsize s;
	gsize e;

	if (pane->controller == NULL || spell == NULL)
	{
		lattice_lrg_set_status(self, pane->controller == NULL ? "Open a room first"
		                       : self->spell_tried && self->spell == NULL ? "The dictionary is still loading, or there is none"
		                       : "Spell checking is off or not available");
		return;
	}
	text = lrg_text_area_get_text(pane->entry);
	while (lattice_spell_checker_next_misspelled(spell, text, from, &s, &e) && s <= lrg_text_area_get_cursor(pane->entry))
	{
		found = TRUE;
		start = s;
		end = e;
		from = e;
	}
	if (!found)
	{
		lattice_lrg_set_status(self, "No misspelled word here");
		return;
	}
	o = g_new0(Offer, 1);
	o->controller = g_object_ref(pane->controller);
	o->word = g_strndup(text + start, end - start);
	o->start = start;
	o->others = lattice_spell_checker_suggest(spell, o->word);
	title = g_strdup_printf("Instead of \xe2\x80\x9c%s\xe2\x80\x9d", o->word);
	form = lattice_lrg_open_form(self, &offer_funcs, title, o, offer_free);
	if (form != NULL)
		form->small = TRUE;
}
