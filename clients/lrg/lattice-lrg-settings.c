/* lattice-lrg-settings.c - the preferences, and the scene editor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The preferences are the configuration schema as a form: every option has
 * a row (lattice_lrg_prefs_rows()), changes are checked by the library and
 * saved at once.  An option that protects is only loosened after a question
 * (lattice_config_needs_confirmation()); what AI may see has questions of
 * its own, one or two (lattice_ai_confirmation_for_change()).  API keys go
 * to the secret store and never into a row or the file.
 *
 * What a setting changes on screen follows LatticeConfig::changed, so it is
 * the same whether it was set here, by a command or by a plugin.
 *
 * The scene editor changes a copy of a scene while it is on screen
 * (self->scene_draft) and writes nothing until "Save as".
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* ── questions before a change ────────────────────────────────────────── */

typedef struct
{
	LatticeLrgForm        *form;    /* a reference */
	gchar                 *key;
	gchar                 *value;
	LatticeAiConfirmation *ai;      /* or NULL */
	guint                  step;
} Change;

static void
change_free(
	gpointer data
){
	Change *c = data;

	lattice_lrg_form_unref(c->form);
	g_clear_pointer(&c->ai, lattice_ai_confirmation_unref);
	g_free(c->key);
	g_free(c->value);
	g_free(c);
}

static void
apply(
	LatticeLrgForm *form,
	const gchar    *key,
	const gchar    *value
){
	LatticeLrgBackend *self = form->self;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	if (self->app == NULL)
		return;
	/* the theme is the application's to change and to remember */
	ok = strcmp(key, "ui.theme") == 0 ? lattice_app_set_theme(self->app, value, &error)
	     : lattice_lrg_option_write(self->config, key, value, &error);
	if (ok)
		lattice_config_save_in_background(self->config);
	lattice_lrg_form_say(form, ok ? "Saved" : error->message);
	lattice_lrg_form_update(form);
}

static void ask_ai_step(Change *c);

static void
on_ai_step(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Change *c = user_data;

	(void)yes;
	if (++c->step < lattice_ai_confirmation_get_n_steps(c->ai))
	{
		ask_ai_step(c);
		return;
	}
	lattice_ai_confirmation_accept(c->ai, self->config);
	apply(c->form, c->key, c->value);
	change_free(c);
}

static void
ask_ai_step(
	Change *c
){
	lattice_lrg_ask_full(c->form, lattice_ai_confirmation_get_heading(c->ai, c->step),
	                     lattice_ai_confirmation_get_body(c->ai, c->step),
	                     lattice_ai_confirmation_get_accept_label(c->ai, c->step), on_ai_step, c, change_free);
}

static void
on_loosen(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Change *c = user_data;

	(void)self;
	(void)yes;
	apply(c->form, c->key, c->value);
	change_free(c);
}

/* Applies a change, after whatever has to be asked first. */
void
lattice_lrg_change_setting(
	LatticeLrgForm *form,
	const gchar    *key,
	const gchar    *value
){
	LatticeLrgBackend *self = form->self;
	LatticeAiConfirmation *ai = lattice_ai_confirmation_for_change(self->config, key, value);
	const LatticeConfigOption *option = lattice_config_schema_lookup(key);
	Change *c;

	if (option == NULL || (ai == NULL && !lattice_config_needs_confirmation(self->config, key, value)))
	{
		apply(form, key, value);
		return;
	}
	/* the row shows what is in force until it is answered */
	lattice_lrg_form_update(form);
	c = g_new0(Change, 1);
	c->form = lattice_lrg_form_ref(form);
	c->key = g_strdup(key);
	c->value = g_strdup(value);
	c->ai = ai;
	if (ai != NULL)
	{
		ask_ai_step(c);
		return;
	}
	{
		g_autofree gchar *title = lattice_config_option_get_title(option);
		g_autofree gchar *summary = lattice_config_option_get_summary(option);
		g_autofree gchar *heading = g_strdup_printf("%s: lower this protection?", title);
		g_autofree gchar *body = g_strdup_printf("%s\n\n%s would be: %s", summary, key, *value != '\0' ? value : "(empty)");

		lattice_lrg_ask_full(form, heading, body, "Lower it", on_loosen, c, change_free);
	}
}

/* ── the preferences ──────────────────────────────────────────────────── */

static const struct { const gchar *id; const gchar *title; } pages[] = {
	{ "ui", "Interface" }, { "lrg", "Graphics" }, { "composer", "Composer" }, { "notifications", "Notifications" },
	{ "matrix", "Network" }, { "security", "Privacy" }, { "media", "Media" }, { "ai", "AI" }, { "plugins", "Plugins" }
};

static const struct { const gchar *id; const gchar *provider; const gchar *title; } api_keys[] = {
	{ "key:claude", "claude", "Claude (Anthropic) API key" }, { "key:openai", "openai", "OpenAI API key" },
	{ "key:gemini", "gemini", "Gemini (Google) API key" }, { "key:grok", "grok", "Grok (xAI) API key" }
};

static void
prefs_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	g_autoptr(GListModel) themes = lattice_app_list_themes(self->app);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		if (lattice_config_schema_lookup(pages[i].id) != NULL)
			lattice_lrg_form_section(form, pages[i].id, pages[i].title);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "lrg", NULL, "Scene", NULL);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, "lrg", "edit-scene", "Edit the scene",
	                           "Colours, glass, light, motion and particles, while you watch.");
	lattice_lrg_prefs_rows(form->rows, self->config, themes);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "ui", NULL, "Your own themes", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "ui", "theme", "Import a theme", "The path of a .json or .css theme file.",
	                           NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, "ui", "choose:theme", "Choose the file\xe2\x80\xa6", NULL, NULL);
	if (lattice_theme_is_user_theme(lattice_app_get_theme(self->app)))
	{
		LatticeLrgFormRow *row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "ui", "remove-theme", "Remove the theme in use",
		                                              lattice_theme_get_label(lattice_app_get_theme(self->app)), "Remove\xe2\x80\xa6");

		row->danger = TRUE;
	}
	/* the rest of the schema's pages, under their own names */
	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *option = lattice_config_schema_get_option(i);

		if (option->type == LATTICE_CONFIG_TYPE_SECTION && strchr(option->key, '.') == NULL)
		{
			g_autofree gchar *title = lattice_config_option_get_title(option);

			lattice_lrg_form_section(form, option->key, title);
		}
	}
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "ai", NULL, "API keys",
	                           "Kept in lattice's secret store, never in the configuration. An empty one forgets it.");
	for (i = 0; i < G_N_ELEMENTS(api_keys); i++)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SECRET, "ai", api_keys[i].id, api_keys[i].title, NULL);

	/* the scenes there are, instead of a name to type */
	{
		LatticeLrgFormRow *row = lattice_lrg_form_find(form->rows, "lrg.scene");
		g_autoptr(GStrvBuilder) nicks = g_strv_builder_new();
		g_autoptr(GStrvBuilder) labels = g_strv_builder_new();

		for (i = 0; row != NULL && i < g_list_model_get_n_items(self->scenes); i++)
		{
			g_autoptr(LatticeScene) scene = g_list_model_get_item(self->scenes, i);

			g_strv_builder_add(nicks, lattice_scene_get_nick(scene));
			g_strv_builder_add(labels, lattice_scene_get_label(scene));
		}
		if (row != NULL)
		{
			row->kind = LATTICE_LRG_FORM_CHOICE;
			g_strfreev(row->choices);
			g_strfreev(row->labels);
			row->choices = g_strv_builder_end(nicks);
			row->labels = g_strv_builder_end(labels);
		}
	}
}

static void
on_key_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_ai_set_api_key_finish(LATTICE_AI(source), result, &error)
	                     ? "Saved in lattice's secret store" : error->message);
	lattice_lrg_form_unref(form);
}

/* ── the user's own themes ────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgForm          *form;
	GFile                   *file;     /* to import */
	gchar                   *nick;     /* to remove */
	LatticeThemeImportFlags  flags;
	LatticeThemeImportFlags  asking;
} ThemeJob;

static void
theme_job_free(
	gpointer data
){
	ThemeJob *job = data;

	lattice_lrg_form_unref(job->form);
	g_clear_object(&job->file);
	g_free(job->nick);
	g_free(job);
}

static void import_theme(ThemeJob *job);

static void
on_import_anyway(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	ThemeJob *job = user_data;

	(void)self;
	(void)yes;
	job->flags |= job->asking;
	import_theme(job);
}

static void
on_theme_imported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *nick = lattice_app_import_theme_finish(LATTICE_APP(source), result, &error);

	/* what it would change, or replace, is asked before it does */
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		job->asking = LATTICE_THEME_IMPORT_ALLOW_STYLES;
		lattice_lrg_ask_full(job->form, "Import a theme that is more than colours?", error->message, "Import it", on_import_anyway, job,
		                     theme_job_free);
		return;
	}
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT))
	{
		job->asking = LATTICE_THEME_IMPORT_REPLACE;
		lattice_lrg_ask_full(job->form, "Replace your theme?", error->message, "Replace it", on_import_anyway, job, theme_job_free);
		return;
	}
	lattice_lrg_form_say(job->form, nick != NULL ? "Imported, and in use" : error->message);
	lattice_lrg_form_update(job->form);
	theme_job_free(job);
}

static void
import_theme(
	ThemeJob *job
){
	lattice_app_import_theme_async(job->form->self->app, job->file, job->flags, NULL, on_theme_imported, job);
}

static void
on_theme_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThemeJob *job = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(job->form, lattice_app_remove_theme_finish(LATTICE_APP(source), result, &error) ? "Removed" : error->message);
	lattice_lrg_form_update(job->form);
	theme_job_free(job);
}

static void
on_remove_theme(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	ThemeJob *job = user_data;

	(void)yes;
	lattice_app_remove_theme_async(self->app, job->nick, NULL, on_theme_removed, job);
}

static void
prefs_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(api_keys); i++)
		if (strcmp(id, api_keys[i].id) == 0)
		{
			lattice_ai_set_api_key_async(lattice_app_get_ai(form->self->app), api_keys[i].provider, value, NULL, on_key_saved,
			                             lattice_lrg_form_ref(form));
			return;
		}
	if (strcmp(id, "theme") == 0)
	{
		ThemeJob *job;
		g_autofree gchar *path = lattice_path_expand(value);

		if (*value == '\0')
			return;
		job = g_new0(ThemeJob, 1);
		job->form = lattice_lrg_form_ref(form);
		job->file = g_file_new_for_path(path);
		import_theme(job);
		return;
	}
	lattice_lrg_change_setting(form, id, value);
}

typedef struct
{
	LatticeLrgForm *form;
	gchar          *key;
} Choices;

static void
on_choices(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Choices *c = user_data;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) values = lattice_ai_list_choices_finish(LATTICE_AI(source), result, &error);

	if (values == NULL)
	{
		g_autofree gchar *text = g_strdup_printf("%s (kept as it is)", error->message);

		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_lrg_form_say(c->form, text);
	}
	else if (!c->form->closed && lattice_lrg_form_top(c->form->self) == c->form)
	{
		g_autoptr(GStrvBuilder) all = g_strv_builder_new();
		g_auto(GStrv) with_default = NULL;

		/* back to the provider's own choice is always possible */
		if (!g_strv_contains((const gchar * const *)values, ""))
			g_strv_builder_add(all, "");
		g_strv_builder_addv(all, (const gchar **)values);
		with_default = g_strv_builder_end(all);
		lattice_lrg_form_say(c->form, NULL);
		lattice_lrg_form_choose(c->form, c->key, (const gchar * const *)with_default, NULL, FALSE);
	}
	lattice_lrg_form_unref(c->form);
	g_free(c->key);
	g_free(c);
}

static void
prefs_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Choices *c;

	if (strcmp(id, "edit-scene") == 0)
	{
		lattice_lrg_open_scene_editor(form->self);
		return;
	}
	if (strcmp(id, "remove-theme") == 0)
	{
		LatticeTheme *theme = lattice_app_get_theme(form->self->app);
		g_autofree gchar *text = g_strdup_printf("\"%s\" is deleted from your theme folder, and lattice goes back to the System theme.",
		                                         lattice_theme_get_label(theme));
		ThemeJob *job = g_new0(ThemeJob, 1);

		job->form = lattice_lrg_form_ref(form);
		job->nick = g_strdup(lattice_theme_get_nick(theme));
		lattice_lrg_ask_full(form, "Remove this theme?", text, "Remove", on_remove_theme, job, theme_job_free);
		return;
	}
	/* a model or an effort: the provider is asked what there is */
	c = g_new0(Choices, 1);
	c->form = lattice_lrg_form_ref(form);
	c->key = g_strdup(id);
	lattice_lrg_form_say(form, "Asking the provider for its list\xe2\x80\xa6");
	lattice_ai_list_choices_async(lattice_app_get_ai(form->self->app), id, form->cancel, on_choices, c);
}

static const LatticeLrgFormFuncs prefs_funcs = {
	.name = "preferences", .fill = prefs_fill, .set = prefs_set, .act = prefs_act
};

/* @key (nullable): the option to show first. */
void
lattice_lrg_open_preferences(
	LatticeLrgBackend *self,
	const gchar       *key
){
	LatticeLrgForm *form = lattice_lrg_open_form(self, &prefs_funcs, "Preferences", NULL, NULL);
	LatticeLrgFormRow *row = form != NULL && key != NULL ? lattice_lrg_form_find(form->rows, key) : NULL;

	if (row == NULL)
		return;
	g_free(form->section);
	form->section = g_strdup(row->section);
	g_free(form->selected);
	form->selected = g_strdup(row->id);
	form->reveal = TRUE;
	lattice_lrg_form_update(form);
}

/* A setting changed, whoever changed it: what is on screen follows. */
static void
on_setting(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeLrgBackend *self = user_data;

	(void)config;
	if (g_str_has_prefix(key, "ui.keymap") || g_str_has_prefix(key, "keys."))
		lattice_lrg_keys_refresh(self);
	else if (g_str_has_prefix(key, "ui.") || g_str_has_prefix(key, "lrg.") || g_str_has_prefix(key, "media."))
		lattice_lrg_look_refresh(self);
	else if (g_str_has_prefix(key, "composer."))
		lattice_lrg_panes_foreach(self, lattice_lrg_composer_settings);
}

/* The change is in force, but not on disk. */
static void
on_save_failed(
	LatticeConfig *config,
	const gchar   *message,
	gpointer       user_data
){
	(void)config;
	lattice_lrg_set_status(user_data, message);
}

void
lattice_lrg_settings_watch(
	LatticeLrgBackend *self
){
	g_signal_connect(self->config, "changed", G_CALLBACK(on_setting), self);
	g_signal_connect(self->config, "save-failed", G_CALLBACK(on_save_failed), self);
}

/* ── the scene editor ─────────────────────────────────────────────────── */

typedef struct
{
	LatticeScene *base;       /* what it started from */
	GHashTable   *changed;    /* key -> text */
	gchar        *name;
	gboolean      saved;
	gboolean      drafting;    /* a worker reads the shader for a draft */
	gboolean      again;       /* and there was another change since */
} Editor;

static void
editor_free(
	gpointer data
){
	Editor *e = data;

	g_object_unref(e->base);
	g_hash_table_unref(e->changed);
	g_free(e->name);
	g_free(e);
}

static void
take_draft(
	LatticeLrgForm *form,
	LatticeScene   *draft
){
	LatticeLrgBackend *self = form->self;
	g_auto(GStrv) warnings = lattice_scene_get_warnings(draft);

	if (warnings[0] != NULL)
		lattice_lrg_form_say(form, warnings[0]);
	g_set_object(&self->scene_draft, draft);
	lattice_lrg_look_refresh(self);
}

/* What a draft is made from, for a worker. */
typedef struct
{
	gchar        *yaml;
	LatticeScene *base;
} Draft;

static void
draft_free(
	gpointer data
){
	Draft *d = data;

	g_free(d->yaml);
	g_object_unref(d->base);
	g_free(d);
}

static void
draft_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	Draft *d = task_data;
	g_autofree gchar *dir = lattice_scene_get_user_dir();
	GError *error = NULL;
	LatticeScene *draft = lattice_scene_new_from_yaml("draft", d->yaml, -1, d->base, dir, &error);

	(void)source;
	(void)cancellable;
	if (draft == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, draft, g_object_unref);
}

static void show_draft(LatticeLrgForm *form);

static void
on_draft(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Editor *e = form->data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeScene) draft = g_task_propagate_pointer(G_TASK(result), &error);

	(void)source;
	e->drafting = FALSE;
	if (!form->closed)
	{
		/* a slider went on meanwhile: only the newest counts */
		if (e->again)
			show_draft(form);
		else if (draft != NULL)
			take_draft(form, draft);
		else
			lattice_lrg_form_say(form, error->message);
	}
	lattice_lrg_form_unref(form);
}

/* Whether the draft names a shader of the user's: a file to read. */
static gboolean
has_shader(
	Editor *e
){
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, e->changed);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (g_str_has_suffix(value, ".glsl"))
			return TRUE;
	return FALSE;
}

/* Puts what is being edited on screen; at once, unless a file has to be read for it. */
static void
show_draft(
	LatticeLrgForm *form
){
	Editor *e = form->data;
	g_autofree gchar *yaml = lattice_lrg_scene_yaml(e->name, lattice_scene_get_nick(e->base), e->changed);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeScene) draft = NULL;

	if (has_shader(e))
	{
		g_autoptr(GTask) task = NULL;
		Draft *d;

		e->again = e->drafting;
		if (e->drafting)
			return;
		e->drafting = TRUE;
		d = g_new0(Draft, 1);
		d->yaml = g_steal_pointer(&yaml);
		d->base = g_object_ref(e->base);
		task = g_task_new(NULL, NULL, on_draft, lattice_lrg_form_ref(form));
		g_task_set_task_data(task, d, draft_free);
		g_task_run_in_thread(task, draft_thread);
		return;
	}
	draft = lattice_scene_new_from_yaml("draft", yaml, -1, e->base, NULL, &error);
	if (draft == NULL)
		lattice_lrg_form_say(form, error->message);
	else
		take_draft(form, draft);
}

static const struct { const gchar *id; const gchar *title; } parts[] = {
	{ "background", "Background" }, { "panel", "Panels" }, { "accent", "Accents" }, { "motion", "Motion" },
	{ "bloom", "Glow" }, { "ambient", "Dust" }, { "send", "Sending" }, { "receive", "Receiving" },
	{ "react", "Reactions" }, { "mention", "Mentions" }
};

static void
editor_fill(
	LatticeLrgForm *form
){
	Editor *e = form->data;
	LatticeLrgFormRow *row;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(parts); i++)
		lattice_lrg_form_section(form, parts[i].id, parts[i].title);
	lattice_lrg_scene_rows(form->rows, e->base, e->changed);
	for (i = 0; i < form->rows->len; i++)
	{
		row = g_ptr_array_index(form->rows, i);
		lattice_lrg_form_section(form, row->section, row->section);
	}
	lattice_lrg_form_section(form, "file", "Save");
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "file", NULL,
	                           "What you see is a draft. Saving writes a scene of your own, which every theme colours; the "
	                           "scenes that came with lattice stay as they are.", NULL);
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, "file", "name", "Name", NULL);
	row->value = g_strdup(e->name);
	row->draft = TRUE;
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_BUTTON, "file", "save", "Save as this name",
	                           "It goes to ~/.config/lattice/scenes/ and is used from now on.");
	row->value = g_strdup("Save");
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_BUTTON, "file", "reset", "Start again",
	                           "Forgets what was changed here.");
	row->value = g_strdup("Reset");
	row->danger = TRUE;
	row->enabled = g_hash_table_size(e->changed) > 0;
}

/* A particle setting shows what it does, beside the editor. */
static void
show_burst(
	LatticeLrgBackend *self,
	const gchar       *key
){
	static const struct { const gchar *section; LrgBurst burst; } bursts[] = {
		{ "send.", LRG_BURST_SEND }, { "receive.", LRG_BURST_RECEIVE }, { "react.", LRG_BURST_REACT },
		{ "mention.", LRG_BURST_MENTION }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bursts); i++)
		if (g_str_has_prefix(key, bursts[i].section))
			lattice_lrg_burst(self, bursts[i].burst, (gfloat)self->width * 0.42f, (gfloat)self->height * 0.55f);
}

static void
editor_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Editor *e = form->data;

	if (strcmp(id, "name") == 0)
	{
		if (*value != '\0')
		{
			g_free(e->name);
			e->name = g_strdup(value);
		}
	}
	else
	{
		g_hash_table_insert(e->changed, g_strdup(id), g_strdup(value));
		e->saved = FALSE;
		show_draft(form);
		show_burst(form->self, id);
	}
	lattice_lrg_form_update(form);
}

typedef struct
{
	LatticeLrgForm *form;
	gchar          *nick;
	gchar          *path;
	GBytes         *yaml;
} Save;

static void
save_free(
	gpointer data
){
	Save *s = data;

	lattice_lrg_form_unref(s->form);
	g_free(s->nick);
	g_free(s->path);
	g_bytes_unref(s->yaml);
	g_free(s);
}

static void
on_scene_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Save *s = user_data;
	LatticeLrgBackend *self = s->form->self;
	g_autoptr(GError) error = NULL;

	(void)source;
	if (!lattice_file_write_finish(result, &error))
		lattice_lrg_form_say(s->form, error->message);
	else if (self->app != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Saved as %s.yaml", s->nick);

		if (!s->form->closed)
			((Editor *)s->form->data)->saved = TRUE;
		/* the list is read again; until then the draft stays on screen */
		(void)lattice_config_set_string(self->config, "lrg.scene", s->nick, NULL);
		lattice_config_save_in_background(self->config);
		lattice_lrg_look_load_scenes(self);
		lattice_lrg_form_say(s->form, text);
	}
	save_free(s);
}

static void
write_scene(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Save *s = user_data;

	(void)self;
	if (yes)
		lattice_file_write_async(s->path, s->yaml, 0600, NULL, on_scene_written, s);
	else
		save_free(s);
}

/*
 * on_scene_looked:
 *
 * Whether the file is there is what the disk says, not the list of scenes:
 * one with a mistake in it is not in that, and is the user's work too.
 */
static void
on_scene_looked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Save *s = user_data;
	LatticeLrgForm *form = s->form;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, &error);
	g_autofree gchar *text = NULL;

	if (info == NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
	{
		write_scene(form->self, TRUE, s);
		return;
	}
	if (info == NULL)
		lattice_lrg_form_say(form, error->message);
	else if (!form->closed)
	{
		text = g_strdup_printf("%s is there already. What it says now, comments too, would be lost.", s->path);
		lattice_lrg_ask_full(form, "Replace your scene?", text, "Replace", write_scene, s, save_free);
		return;
	}
	save_free(s);
}

static void
editor_save(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	Editor *e = form->data;
	g_autofree gchar *nick = lattice_lrg_scene_nick(e->name);
	g_autofree gchar *dir = lattice_scene_get_user_dir();
	g_autofree gchar *file = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(LatticeScene) there = NULL;
	g_autoptr(GFile) where = NULL;
	Save *s;
	guint i;

	if (nick == NULL)
	{
		lattice_lrg_form_say(form, "Give it a name with letters or digits");
		return;
	}
	if (lattice_scene_get_builtin_yaml(nick) != NULL)
	{
		lattice_lrg_form_say(form, "A scene that came with lattice has that name: choose another");
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(self->scenes); i++)
	{
		g_autoptr(LatticeScene) scene = g_list_model_get_item(self->scenes, i);

		if (strcmp(lattice_scene_get_nick(scene), nick) == 0)
			g_set_object(&there, scene);
	}
	if (there != NULL && strcmp(nick, lattice_scene_get_nick(e->base)) == 0)
	{
		/* over itself: a file cannot extend itself, so it says everything */
		g_autoptr(GHashTable) all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

		for (i = 0; i < lattice_scene_get_n_keys(); i++)
		{
			const gchar *key = lattice_scene_get_key(i, NULL, NULL, NULL, NULL, NULL);
			const gchar *edited = g_hash_table_lookup(e->changed, key);

			g_hash_table_insert(all, g_strdup(key), g_strdup(edited != NULL ? edited : lattice_scene_get_text(e->base, key)));
		}
		yaml = lattice_lrg_scene_yaml(e->name, LATTICE_SCENE_DEFAULT, all);
	}
	else
		yaml = lattice_lrg_scene_yaml(e->name, lattice_scene_get_nick(e->base), e->changed);
	file = g_strconcat(nick, ".yaml", NULL);
	s = g_new0(Save, 1);
	s->form = lattice_lrg_form_ref(form);
	s->nick = g_steal_pointer(&nick);
	s->path = g_build_filename(dir, file, NULL);
	s->yaml = g_bytes_new(yaml, strlen(yaml));
	where = g_file_new_for_path(s->path);
	g_file_query_info_async(where, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_DEFAULT, NULL,
	                        on_scene_looked, s);
}

static void
editor_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Editor *e = form->data;

	if (strcmp(id, "save") == 0)
		editor_save(form);
	else if (strcmp(id, "reset") == 0)
	{
		g_hash_table_remove_all(e->changed);
		show_draft(form);
		lattice_lrg_form_update(form);
	}
}

/* The draft goes; the scene in the settings is shown again. */
static void
editor_closed(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;

	g_clear_object(&self->scene_draft);
	if (self->app != NULL)
		lattice_lrg_look_refresh(self);
}

static const LatticeLrgFormFuncs editor_funcs = {
	.name = "scene", .fill = editor_fill, .set = editor_set, .act = editor_act, .closed = editor_closed, .live = TRUE
};

void
lattice_lrg_open_scene_editor(
	LatticeLrgBackend *self
){
	Editor *e = g_new0(Editor, 1);
	LatticeLrgForm *form;

	e->base = g_object_ref(self->scene);
	e->changed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	e->name = lattice_scene_is_user_scene(self->scene) ? g_strdup(lattice_scene_get_label(self->scene))
	          : g_strdup_printf("My %s", lattice_scene_get_label(self->scene));
	form = lattice_lrg_open_form(self, &editor_funcs, "Scene editor", e, editor_free);
	/* the scene is what one wants to see: nothing dims it */
	if (form != NULL)
		form->clear = TRUE;
}
