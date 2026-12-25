/* lattice-lrg-plugins.c - plugins, and what they may do
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A plugin runs only once the user has turned it on, and may do only what
 * was agreed to: every question lists each permission in the library's
 * words with the folders and sites it reaches (lattice_plugin_describe_
 * consent()).  Taking something back asks nothing.
 *
 * A plugin's name, description, labels and errors are its author's: plain
 * text.  A secret setting is typed masked, goes to the secret store, and is
 * never shown again.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	LatticeLrgForm *form;        /* the owner; not counted */
	gchar          *plugin;      /* one plugin's page, or NULL for the list */
	gulong          loaded_id;
} Plugins;

/* A question about @capability of @plugin, or about turning it on. */
typedef struct
{
	LatticeLrgForm *form;
	gchar          *plugin;
	gchar          *capability;
	gchar          *shown;        /* what the question said */
	gboolean        saved;        /* a setting waits to be loaded, whatever the answer */
} Consent;

static void
consent_free(
	gpointer data
){
	Consent *c = data;

	lattice_lrg_form_unref(c->form);
	g_free(c->plugin);
	g_free(c->capability);
	g_free(c->shown);
	g_free(c);
}

static LatticePluginManager *
manager_of(
	LatticeLrgForm *form
){
	return lattice_app_get_plugins(form->self->app);
}

static void
plugins_free(
	gpointer data
){
	Plugins *p = data;

	g_free(p->plugin);
	g_free(p);
}

static void
plugins_closed(
	LatticeLrgForm *form
){
	Plugins *p = form->data;

	g_clear_signal_handler(&p->loaded_id, manager_of(form));
}

static void
on_loaded(
	LatticePluginManager *manager,
	gpointer              user_data
){
	(void)manager;
	lattice_lrg_form_update(((Plugins *)user_data)->form);
}

/* Saved, and the plugins loaded again with the change; ::loaded redraws. */
static void
commit(
	LatticeLrgForm *form,
	const gchar    *done
){
	lattice_config_save_in_background(form->self->config);
	lattice_plugin_manager_load_all_async(manager_of(form), NULL, NULL, NULL);
	lattice_lrg_form_say(form, done);
	lattice_lrg_form_update(form);
}

/* "On", "Off", "Failed: ..." */
static gchar *
state_of(
	LatticePluginManager *manager,
	LatticePlugin        *plugin
){
	g_auto(GStrv) unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);

	if (!lattice_plugin_manager_is_enabled(manager, lattice_plugin_get_id(plugin)))
		return g_strdup("Off");
	if (unapproved != NULL && unapproved[0] != NULL)
		return g_strdup("Asks for more");
	if (lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_FAILED)
		return g_strdup("Failed");
	return g_strdup(lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_LOADED ? "On" : "Not loaded yet");
}

static void
list_fill(
	LatticeLrgForm *form
){
	LatticePluginManager *manager = manager_of(form);
	GListModel *all = lattice_plugin_manager_get_plugins(manager);
	guint i;

	if (!lattice_plugin_manager_is_loaded(manager))
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "Loading plugins\xe2\x80\xa6", NULL);
		return;
	}
	if (all == NULL || g_list_model_get_n_items(all) == 0)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
		                           "There are none. Your own go into ~/.config/lattice/plugins; make install-plugins installs those "
		                           "that come with lattice.", NULL);
	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(all, i);
		g_autofree gchar *id = g_strconcat("plugin:", lattice_plugin_get_id(plugin), NULL);
		g_autofree gchar *state = state_of(manager, plugin);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_plugin_get_name(plugin),
		                           lattice_plugin_get_description(plugin), state);
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "reload", "Look for plugins again", NULL, "Reload");
}

static void
setting_row(
	LatticeLrgForm *form,
	LatticePlugin  *plugin,
	const gchar    *key
){
	const gchar *label = lattice_plugin_get_setting_label(plugin, key);
	const gchar *about = lattice_plugin_get_setting_description(plugin, key);
	const gchar *value = lattice_plugin_get_setting(plugin, key);
	g_autofree gchar *id = g_strconcat("setting:", key, NULL);
	LatticeLrgFormRow *row;

	switch (lattice_plugin_get_setting_type(plugin, key))
	{
	case LATTICE_PLUGIN_SETTING_SECRET:
	{
		/* only whether there is one */
		g_autofree gchar *text = g_strdup_printf("%s%s%s", about != NULL ? about : "", about != NULL ? " " : "",
		                                         g_strcmp0(value, LATTICE_PLUGIN_SECRET_SAVED) == 0
		                                         ? "One is saved; a new one replaces it, an empty one forgets it."
		                                         : "None is saved.");

		g_free(id);
		id = g_strconcat("secret:", key, NULL);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SECRET, NULL, id, label, text);
		break;
	}
	case LATTICE_PLUGIN_SETTING_TOGGLE:
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, id, label, about,
		                           g_strcmp0(value, "true") == 0 ? "true" : "false");
		break;
	case LATTICE_PLUGIN_SETTING_CHOICE:
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, NULL, id, label, about, value);
		row->choices = lattice_plugin_get_setting_choices(plugin, key);
		break;
	case LATTICE_PLUGIN_SETTING_TEXT:
	default:
	{
		const gchar *example = lattice_plugin_get_setting_placeholder(plugin, key);
		g_autofree gchar *text = example != NULL
		                         ? g_strdup_printf("%s%sFor example %s", about != NULL ? about : "", about != NULL ? " " : "", example)
		                         : g_strdup(about);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, id, label, text, value);
		break;
	}
	}
}

static void
plugin_fill(
	LatticeLrgForm *form
){
	Plugins *p = form->data;
	LatticePluginManager *manager = manager_of(form);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, p->plugin);
	g_auto(GStrv) requested = NULL;
	g_auto(GStrv) unapproved = NULL;
	g_auto(GStrv) keys = NULL;
	const gchar *about;
	gboolean on;
	guint i;

	if (plugin == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, lattice_plugin_manager_is_loaded(manager)
		                           ? "This plugin is not there any more." : "Loading plugins\xe2\x80\xa6", NULL);
		return;
	}
	on = lattice_plugin_manager_is_enabled(manager, p->plugin);
	requested = lattice_plugin_get_requested_capabilities(plugin);
	unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	about = lattice_plugin_get_description(plugin);
	if (about != NULL && *about != '\0')
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, about, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "on", "Turned on", p->plugin, on ? "true" : "false");
	if (on && lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_FAILED)
	{
		g_autofree gchar *text = g_strdup_printf("It failed: %s", lattice_plugin_get_state_reason(plugin) != NULL
		                                         ? lattice_plugin_get_state_reason(plugin) : "no reason was given");

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, text, NULL);
	}
	if (on && unapproved != NULL && unapproved[0] != NULL)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "review", "It now asks for more than you approved",
		                           NULL, "Review\xe2\x80\xa6");
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "What it may do", NULL);
	for (i = 0; requested != NULL && requested[i] != NULL; i++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(plugin, requested[i]);
		g_autofree gchar *reach = scope != NULL && scope[0] != NULL ? g_strjoinv("\n", scope) : NULL;
		g_autofree gchar *id = g_strconcat("may:", requested[i], NULL);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, id, lattice_plugin_capability_describe(requested[i]),
		                           reach, lattice_plugin_manager_is_granted(manager, p->plugin, requested[i]) ? "true" : "false");
		/* off as long as the plugin is */
		((LatticeLrgFormRow *)g_ptr_array_index(form->rows, form->rows->len - 1))->enabled = on;
	}
	if (i == 0)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "It asks for nothing.", NULL);
	keys = lattice_plugin_get_setting_keys(plugin);
	if (keys != NULL && keys[0] != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Settings", NULL);
	for (i = 0; keys != NULL && keys[i] != NULL; i++)
		setting_row(form, plugin, keys[i]);
}

static void ask_consent(LatticeLrgForm *form, LatticePlugin *plugin, const gchar *capability, gboolean saved);

/* Not a yes.  A site that was typed is kept, and not reached until it is allowed. */
static void
consent_refused(
	gpointer data
){
	Consent *c = data;

	if (c->saved && c->form->self->app != NULL)
		commit(c->form, "Saved; the plugin cannot reach that site until you allow it");
	consent_free(c);
}

/* Yes: turned on with all it asks for, or allowed one thing. */
static void
on_consent(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Consent *c = user_data;
	const gchar *one[2] = { c->capability, NULL };
	LatticePluginManager *manager = lattice_app_get_plugins(self->app);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, c->plugin);
	g_autofree gchar *now = plugin != NULL ? lattice_plugin_describe_consent(plugin, c->capability != NULL ? one : NULL) : NULL;
	g_autoptr(GError) error = NULL;

	(void)yes;
	if (plugin == NULL)
		lattice_lrg_form_say(c->form, "The plugins were just being read again: nothing was allowed, try once more");
	else if (g_strcmp0(now, c->shown) != 0)
	{
		/* read again meanwhile, and it asks for something else now */
		ask_consent(c->form, plugin, c->capability, c->saved);
		consent_free(c);
		return;
	}
	else if (c->capability == NULL ? lattice_plugin_manager_approve(manager, plugin, &error)
	         : lattice_plugin_manager_set_granted(manager, c->plugin, c->capability, TRUE, &error))
	{
		commit(c->form, c->capability == NULL ? "Turned on" : "Allowed");
		consent_free(c);
		return;
	}
	else
		lattice_lrg_form_say(c->form, error->message);
	if (c->saved)
	{
		g_autofree gchar *said = g_strdup(c->form->note);

		commit(c->form, said);
	}
	consent_free(c);
}

static void
ask_consent(
	LatticeLrgForm *form,
	LatticePlugin  *plugin,
	const gchar    *capability,
	gboolean        saved
){
	const gchar *one[2] = { capability, NULL };
	g_autofree gchar *title = g_strdup_printf(capability == NULL ? "Turn on \xe2\x80\x9c%s\xe2\x80\x9d?"
	                                          : "Allow \xe2\x80\x9c%s\xe2\x80\x9d to do this?", lattice_plugin_get_name(plugin));
	Consent *c = g_new0(Consent, 1);

	c->form = lattice_lrg_form_ref(form);
	c->plugin = g_strdup(lattice_plugin_get_id(plugin));
	c->capability = g_strdup(capability);
	c->shown = lattice_plugin_describe_consent(plugin, capability != NULL ? one : NULL);
	c->saved = saved;
	lattice_lrg_ask_full(form, title, c->shown, capability == NULL ? "Turn on and allow" : "Allow", on_consent, c, consent_refused);
}

static void
on_secret(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_plugin_manager_set_secret_finish(LATTICE_PLUGIN_MANAGER(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else if (form->self->app != NULL)
		commit(form, "Saved in the secret store, not in the configuration");
	lattice_lrg_form_unref(form);
}

static void
plugin_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Plugins *p = form->data;
	LatticePluginManager *manager = manager_of(form);
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, p->plugin);
	gboolean on = strcmp(value, "true") == 0;
	g_autoptr(GError) error = NULL;

	if (plugin == NULL)
		return;
	if (strcmp(id, "on") == 0 && on)
		ask_consent(form, plugin, NULL, FALSE);
	else if (strcmp(id, "on") == 0)
	{
		if (lattice_plugin_manager_set_enabled(manager, p->plugin, FALSE, &error))
			commit(form, "Turned off; what it was allowed was taken back");
	}
	else if (g_str_has_prefix(id, "may:") && on)
		ask_consent(form, plugin, id + 4, FALSE);
	else if (g_str_has_prefix(id, "may:"))
	{
		if (lattice_plugin_manager_set_granted(manager, p->plugin, id + 4, FALSE, &error))
			commit(form, "Taken back");
	}
	else if (g_str_has_prefix(id, "secret:"))
	{
		lattice_plugin_manager_set_secret_async(manager, p->plugin, id + 7, *value != '\0' ? value : NULL, NULL, on_secret,
		                                        lattice_lrg_form_ref(form));
		return;
	}
	else if (g_str_has_prefix(id, "setting:") && g_strcmp0(lattice_plugin_get_setting(plugin, id + 8), value) != 0 &&
	         lattice_plugin_manager_set_setting(manager, p->plugin, id + 8, *value != '\0' ? value : NULL, &error))
	{
		gboolean site = lattice_plugin_get_setting_is_origin(plugin, id + 8) &&
		                lattice_plugin_manager_is_enabled(manager, p->plugin) &&
		                !lattice_plugin_manager_is_granted(manager, p->plugin, "network");

		/* asked while the plugin is still there: loading them again empties the list */
		if (site)
			ask_consent(form, plugin, "network", TRUE);
		else
			commit(form, "Saved");
	}
	if (error != NULL)
		lattice_lrg_form_say(form, error->message);
	/* a switch waits for the answer where it was */
	lattice_lrg_form_update(form);
}

static LatticeLrgForm *open_page(LatticeLrgBackend *self, const gchar *title, const gchar *plugin);

static void
plugins_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Plugins *p = form->data;
	LatticePluginManager *manager = manager_of(form);
	LatticePlugin *plugin;

	if (strcmp(id, "reload") == 0)
	{
		lattice_plugin_manager_load_all_async(manager, NULL, NULL, NULL);
		lattice_lrg_form_update(form);
	}
	else if (strcmp(id, "review") == 0 && (plugin = lattice_plugin_manager_lookup(manager, p->plugin)) != NULL)
		ask_consent(form, plugin, NULL, FALSE);
	else if (g_str_has_prefix(id, "plugin:") && (plugin = lattice_plugin_manager_lookup(manager, id + 7)) != NULL)
		(void)open_page(form->self, lattice_plugin_get_name(plugin), id + 7);
}

static const LatticeLrgFormFuncs list_funcs = {
	.name = "plugins", .fill = list_fill, .act = plugins_act, .closed = plugins_closed
};

static const LatticeLrgFormFuncs plugin_funcs = {
	.name = "plugin", .fill = plugin_fill, .set = plugin_set, .act = plugins_act, .closed = plugins_closed
};

static LatticeLrgForm *
open_page(
	LatticeLrgBackend *self,
	const gchar       *title,
	const gchar       *plugin
){
	Plugins *p = g_new0(Plugins, 1);
	LatticeLrgForm *form;

	p->plugin = g_strdup(plugin);
	form = lattice_lrg_open_form(self, plugin != NULL ? &plugin_funcs : &list_funcs, title, p, plugins_free);
	if (form == NULL)
		return NULL;
	p->form = form;
	p->loaded_id = g_signal_connect(lattice_app_get_plugins(self->app), "loaded", G_CALLBACK(on_loaded), p);
	return form;
}

void
lattice_lrg_open_plugins(
	LatticeLrgBackend *self
){
	(void)open_page(self, "Plugins", NULL);
}
