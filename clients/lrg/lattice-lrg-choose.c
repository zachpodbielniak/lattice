/* lattice-lrg-choose.c - the desktop's file chooser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * libregnum has no file dialog, and a desktop has one: the FileChooser
 * portal, asked over D-Bus.  Whoever asks gets the files, a word that there
 * is no chooser (a path can be typed then), or nothing when the user
 * cancelled.
 */

#include "lattice-lrg-private.h"

#define PORTAL_NAME    "org.freedesktop.portal.Desktop"
#define PORTAL_PATH    "/org/freedesktop/portal/desktop"
#define PORTAL_CHOOSER "org.freedesktop.portal.FileChooser"
#define PORTAL_REQUEST "org.freedesktop.portal.Request"

/* Answers read of one choice */
#define MAX_CHOSEN (256)

typedef struct
{
	LatticeLrgBackend *self;
	LatticeLrgChoose   what;
	gchar             *title;
	gchar             *name;       /* offered for a file to write */
	LatticeLrgChosen   chosen;
	gpointer           user_data;
	GDestroyNotify     destroy;
	GDBusConnection   *bus;
	guint              response;
	gboolean           calling;    /* the portal has not said yet that it asks */
	gboolean           over;       /* answered: only the call is waited for */
} Chooser;

/* The end of it.  An answer may be faster than the reply to the call, which
 * still holds this. */
static void
chooser_free(
	Chooser *c
){
	if (c->calling)
	{
		c->over = TRUE;
		if (c->response != 0)
			g_dbus_connection_signal_unsubscribe(c->bus, c->response);
		c->response = 0;
		return;
	}
	if (c->response != 0)
		g_dbus_connection_signal_unsubscribe(c->bus, c->response);
	g_clear_object(&c->bus);
	if (c->destroy != NULL)
		c->destroy(c->user_data);
	g_object_unref(c->self);
	g_free(c->title);
	g_free(c->name);
	g_free(c);
}

/* The end of it; @files is NULL without a chooser on this desktop. */
static void
give(
	Chooser   *c,
	GPtrArray *files
){
	/* the frontend may have gone, or locked, while the dialog was open */
	if (c->self->app != NULL && !lattice_lrg_is_locked(c->self))
	{
		c->chosen(c->self, files, c->user_data);
		lattice_lrg_wake(c->self);
	}
	chooser_free(c);
}

static void
on_response(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *name,
	GVariant        *parameters,
	gpointer         user_data
){
	Chooser *c = user_data;
	g_autoptr(GVariant) results = NULL;
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_object_unref);
	g_autofree const gchar **uris = NULL;
	guint32 response = 2;
	guint i;

	(void)bus;
	(void)sender;
	(void)path;
	(void)interface;
	(void)name;
	if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
		g_variant_get(parameters, "(u@a{sv})", &response, &results);
	if (response == 0 && results != NULL && g_variant_lookup(results, "uris", "^a&s", &uris))
		for (i = 0; uris[i] != NULL && i < MAX_CHOSEN; i++)
			g_ptr_array_add(files, g_file_new_for_uri(uris[i]));
	if (files->len > 0)
		give(c, files);
	else
		chooser_free(c);
}

static void
on_open(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
	Chooser *c = user_data;

	c->calling = FALSE;
	if (c->over)
	{
		chooser_free(c);
		return;
	}
	if (reply != NULL)
		return;
	g_debug("no file chooser portal: %s", error->message);
	give(c, NULL);
}

/* The files offered first; everything can be shown all the same. */
static void
add_filter(
	GVariantBuilder  *options,
	LatticeLrgChoose  what
){
	static const gchar *pictures[] = { "*.png", "*.jpg", "*.jpeg", "*.gif", "*.webp", "*.PNG", "*.JPG", "*.JPEG", NULL };
	static const gchar *themes[] = { "*.json", "*.css", NULL };
	const gchar **patterns = what == LATTICE_LRG_CHOOSE_PICTURE ? pictures : what == LATTICE_LRG_CHOOSE_THEME ? themes : NULL;
	GVariantBuilder filters;
	guint i;

	if (patterns == NULL)
		return;
	g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
	g_variant_builder_open(&filters, G_VARIANT_TYPE("(sa(us))"));
	g_variant_builder_add(&filters, "s", what == LATTICE_LRG_CHOOSE_PICTURE ? "Pictures" : "Themes");
	g_variant_builder_open(&filters, G_VARIANT_TYPE("a(us)"));
	for (i = 0; patterns[i] != NULL; i++)
		g_variant_builder_add(&filters, "(us)", 0, patterns[i]);
	g_variant_builder_close(&filters);
	g_variant_builder_close(&filters);
	g_variant_builder_add(&filters, "(s@a(us))", "All files", g_variant_new_parsed("[(uint32 0, '*')]"));
	g_variant_builder_add(options, "{sv}", "filters", g_variant_builder_end(&filters));
}

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Chooser *c = user_data;
	g_autofree gchar *token = g_strdup_printf("lattice%08x", g_random_int());
	g_autofree gchar *name = NULL;
	g_autofree gchar *handle = NULL;
	GVariantBuilder options;

	(void)source;
	c->bus = g_bus_get_finish(result, NULL);
	if (c->bus == NULL || c->self->app == NULL)
	{
		give(c, NULL);
		return;
	}
	/* listened to before asking: the answer may be faster than the reply */
	name = g_strdup(g_dbus_connection_get_unique_name(c->bus) + 1);
	g_strdelimit(name, ".", '_');
	handle = g_strdup_printf("%s/request/%s/%s", PORTAL_PATH, name, token);
	c->response = g_dbus_connection_signal_subscribe(c->bus, PORTAL_NAME, PORTAL_REQUEST, "Response", handle, NULL,
	                                                 G_DBUS_SIGNAL_FLAGS_NONE, on_response, c, NULL);
	g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
	if (c->what == LATTICE_LRG_CHOOSE_FILES)
		g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(TRUE));
	if (c->what == LATTICE_LRG_CHOOSE_SAVE && c->name != NULL)
		g_variant_builder_add(&options, "{sv}", "current_name", g_variant_new_string(c->name));
	add_filter(&options, c->what);
	c->calling = TRUE;
	g_dbus_connection_call(c->bus, PORTAL_NAME, PORTAL_PATH, PORTAL_CHOOSER,
	                       c->what == LATTICE_LRG_CHOOSE_SAVE ? "SaveFile" : "OpenFile",
	                       g_variant_new("(ssa{sv})", "", c->title, &options), G_VARIANT_TYPE("(o)"),
	                       G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_open, c);
}

/*
 * lattice_lrg_choose:
 *
 * Opens the chooser.  @chosen runs once: with the files (one, but for
 * LATTICE_LRG_CHOOSE_FILES), or with NULL where there is no chooser; not at
 * all when the user cancelled.  @destroy always runs.  @name is what a file
 * to write is called at first.
 */
void
lattice_lrg_choose(
	LatticeLrgBackend *self,
	LatticeLrgChoose   what,
	const gchar       *title,
	const gchar       *name,
	LatticeLrgChosen   chosen,
	gpointer           user_data,
	GDestroyNotify     destroy
){
	Chooser *c = g_new0(Chooser, 1);

	c->self = g_object_ref(self);
	c->what = what;
	c->title = g_strdup(title);
	c->name = g_strdup(name);
	c->chosen = chosen;
	c->user_data = user_data;
	c->destroy = destroy;
	g_bus_get(G_BUS_TYPE_SESSION, NULL, on_bus, c);
}

/* What was chosen for a page's entry goes there as if it was typed. */
typedef struct
{
	LatticeLrgForm *form;
	gchar          *id;
} ForRow;

static void
for_row_free(
	gpointer data
){
	ForRow *r = data;

	lattice_lrg_form_unref(r->form);
	g_free(r->id);
	g_free(r);
}

static void
on_row_chosen(
	LatticeLrgBackend *self,
	GPtrArray         *files,
	gpointer           user_data
){
	ForRow *r = user_data;
	g_autofree gchar *path = files != NULL ? g_file_get_path(g_ptr_array_index(files, 0)) : NULL;

	(void)self;
	if (r->form->closed)
		return;
	if (path != NULL)
		r->form->funcs->set(r->form, r->id, path);
	else
		lattice_lrg_form_say(r->form, files != NULL ? "Only files on this computer can be used"
		                                            : "This desktop has no file chooser; type the path");
}

/* The same for the entry @id of @form, which takes a path. */
void
lattice_lrg_choose_for(
	LatticeLrgForm   *form,
	const gchar      *id,
	LatticeLrgChoose  what,
	const gchar      *title,
	const gchar      *name
){
	ForRow *r = g_new0(ForRow, 1);

	r->form = lattice_lrg_form_ref(form);
	r->id = g_strdup(id);
	lattice_lrg_choose(form->self, what, title, name, on_row_chosen, r, for_row_free);
}
