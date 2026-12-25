/* lattice-lrg-notify.c - what notifies, where to, and whom one does not hear
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The account's push rules and keywords, the gateways its homeserver
 * forwards notifications to, and the people it ignores.  All of it lives on
 * the homeserver, so every session of the account follows it.  A keyword and
 * a gateway are checked by the library before anything is sent.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	LatticeNotificationSettings *settings;    /* or NULL */
	LatticeLrgForm              *form;        /* the owner; not counted */
	gulong                       changed_id;
	GListModel                  *pushers;     /* NULL until they came */
	gchar                       *trouble;
	gchar                       *url;
	gchar                       *key;
	gchar                       *device;
} Notify;

static void
notify_free(
	gpointer data
){
	Notify *n = data;

	if (n->settings != NULL)
		g_clear_signal_handler(&n->changed_id, n->settings);
	g_clear_object(&n->settings);
	g_clear_object(&n->pushers);
	g_free(n->trouble);
	g_free(n->url);
	g_free(n->key);
	g_free(n->device);
	g_free(n);
}

static void
on_changed(
	LatticeNotificationSettings *settings,
	gpointer                     user_data
){
	(void)settings;
	lattice_lrg_form_update(((Notify *)user_data)->form);
}

static void
on_pushers(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Notify *n = form->data;
	g_autoptr(GError) error = NULL;
	GListModel *all = lattice_account_get_pushers_finish(LATTICE_ACCOUNT(source), result, &error);

	g_clear_pointer(&n->trouble, g_free);
	g_clear_object(&n->pushers);
	n->pushers = all;
	if (all == NULL)
		n->trouble = g_strdup(error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
ask_pushers(
	LatticeLrgForm *form
){
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);

	if (account != NULL)
		lattice_account_get_pushers_async(account, form->cancel, on_pushers, lattice_lrg_form_ref(form));
}

/* A gateway's row is that gateway's: after one was removed no other has its id. */
static gchar *
gateway_id(
	LatticePusher *pusher
){
	return g_strdup_printf("gateway:%s\n%s", lattice_pusher_get_app_id(pusher), lattice_pusher_get_pushkey(pusher));
}

static void
notify_fill(
	LatticeLrgForm *form
){
	Notify *n = form->data;
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);
	LatticeLrgFormRow *row;
	guint i;

	lattice_lrg_form_section(form, "rules", "Rules");
	lattice_lrg_form_section(form, "keywords", "Keywords");
	lattice_lrg_form_section(form, "gateways", "Push gateways");
	lattice_lrg_form_section(form, "ignored", "Ignored people");

	if (n->settings == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "rules", NULL, "Sign in to change these.", NULL);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "keywords", NULL, "Sign in to change these.", NULL);
	}
	else if (lattice_notification_settings_get_server_default(n->settings))
	{
		/* not known is not off */
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "rules", NULL, "Waiting for your homeserver's rules\xe2\x80\xa6", NULL);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "keywords", NULL, "Waiting for your homeserver's rules\xe2\x80\xa6", NULL);
	}
	else
	{
		g_auto(GStrv) words = lattice_notification_settings_get_keywords(n->settings);

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "rules", NULL, lattice_app_get_demo(form->self->app)
		                           ? "The demo account keeps these in memory."
		                           : "Kept on your homeserver: every session of this account follows them.", NULL);
		for (i = 0; i < LATTICE_NOTIFICATION_N_TOGGLES; i++)
		{
			g_autofree gchar *id = g_strdup_printf("rule:%u", i);

			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, "rules", id,
			                           lattice_notification_toggle_get_label((LatticeNotificationToggle)i),
			                           lattice_notification_toggle_get_description((LatticeNotificationToggle)i),
			                           lattice_notification_settings_get_enabled(n->settings, (LatticeNotificationToggle)i)
			                           ? "true" : "false");
		}
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, "rules", "preferences", "On this computer",
		                           "Sounds, and what a notification shows.", NULL);
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "keywords", "keyword", "Add a word",
		                           "Messages with one of these words notify and are highlighted.", NULL);
		for (i = 0; words != NULL && words[i] != NULL; i++)
		{
			g_autofree gchar *id = g_strconcat("word:", words[i], NULL);

			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "keywords", id, words[i], NULL, "Remove");
		}
	}

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "gateways", NULL,
	                           "Where your homeserver forwards notifications. A computer needs none; add a UnifiedPush distributor "
	                           "or your own gateway to be notified elsewhere.", NULL);
	if (account == NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "gateways", NULL, "Sign in to change these.", NULL);
	else
	{
		guint count = n->pushers != NULL ? g_list_model_get_n_items(n->pushers) : 0;

		if (n->trouble != NULL || count == 0)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "gateways", NULL, n->trouble != NULL ? n->trouble
			                           : n->pushers == NULL ? "Asking your homeserver\xe2\x80\xa6" : "There are none.", NULL);
		for (i = 0; i < count; i++)
		{
			g_autoptr(LatticePusher) pusher = g_list_model_get_item(n->pushers, i);
			g_autofree gchar *id = gateway_id(pusher);
			g_autofree gchar *line = lattice_pusher_describe(pusher);
			const gchar *name = lattice_pusher_get_app_display_name(pusher);

			row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "gateways", id,
			                           name != NULL ? name : lattice_pusher_get_app_id(pusher), line, "Remove");
			row->danger = TRUE;
		}
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, "gateways", NULL, "Add one", NULL);
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "gateways", "url", "Gateway",
		                     "https://\xe2\x80\xa6/_matrix/push/v1/notify", n->url)->draft = TRUE;
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "gateways", "key", "Push key", "UnifiedPush: the endpoint.",
		                     n->key)->draft = TRUE;
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "gateways", "device", "Device name", NULL, n->device)->draft = TRUE;
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "gateways", "add-gateway", "Add this gateway", NULL, "Add");
	}

	{
		g_auto(GStrv) ignored = account != NULL ? lattice_account_get_ignored_users(account) : NULL;

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "ignored", NULL,
		                           "You see nothing they send, in any room. Ignore somebody from a room's people.", NULL);
		for (i = 0; ignored != NULL && ignored[i] != NULL; i++)
		{
			g_autofree gchar *id = g_strconcat("person:", ignored[i], NULL);

			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "ignored", id, ignored[i], NULL, "Stop ignoring");
		}
		if (i == 0)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "ignored", NULL, "Nobody is ignored.", NULL);
	}
}

static void
on_rule(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error)
	                     ? "Saved" : error->message);
	/* what is refused goes back to how it was */
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_pusher(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error) ? "Done" : error->message);
	if (!form->closed)
		ask_pushers(form);
	lattice_lrg_form_unref(form);
}

static void
on_person(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_account_moderation_finish(LATTICE_ACCOUNT(source), result, &error) ? "Done" : error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
notify_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Notify *n = form->data;
	gchar **text = strcmp(id, "url") == 0 ? &n->url : strcmp(id, "key") == 0 ? &n->key : strcmp(id, "device") == 0 ? &n->device : NULL;

	if (text != NULL)
	{
		g_free(*text);
		*text = g_strstrip(g_strdup(value));
	}
	else if (g_str_has_prefix(id, "rule:") && n->settings != NULL)
		lattice_notification_settings_set_enabled_async(n->settings, (LatticeNotificationToggle)atoi(id + 5),
		                                                strcmp(value, "true") == 0, NULL, on_rule, lattice_lrg_form_ref(form));
	else if (strcmp(id, "keyword") == 0 && *value != '\0' && n->settings != NULL)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *word = NULL;

		if (!lattice_notification_settings_check_keyword(value, &word, &error))
			lattice_lrg_form_say(form, error->message);
		else
			lattice_notification_settings_add_keyword_async(n->settings, word, NULL, on_rule, lattice_lrg_form_ref(form));
	}
	lattice_lrg_form_update(form);
}

static void
notify_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Notify *n = form->data;
	LatticeAccount *account = lattice_app_get_active_account(form->self->app);

	if (strcmp(id, "preferences") == 0)
		lattice_lrg_open_preferences(form->self, "notifications.enabled");
	else if (g_str_has_prefix(id, "word:") && n->settings != NULL)
		lattice_notification_settings_remove_keyword_async(n->settings, id + 5, NULL, on_rule, lattice_lrg_form_ref(form));
	else if (account == NULL)
		lattice_lrg_form_say(form, "Sign in first");
	else if (g_str_has_prefix(id, "person:"))
		lattice_account_ignore_user_async(account, id + 7, FALSE, NULL, on_person, lattice_lrg_form_ref(form));
	else if (strcmp(id, "add-gateway") == 0)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_pusher_check(n->url, n->key, NULL, &error))
		{
			lattice_lrg_form_say(form, error->message);
			return;
		}
		lattice_account_add_pusher_async(account, n->url, n->key, NULL, n->device, NULL, on_pusher, lattice_lrg_form_ref(form));
		g_clear_pointer(&n->key, g_free);
	}
	else if (g_str_has_prefix(id, "gateway:"))
	{
		guint i;

		for (i = 0; n->pushers != NULL && i < g_list_model_get_n_items(n->pushers); i++)
		{
			g_autoptr(LatticePusher) pusher = g_list_model_get_item(n->pushers, i);
			g_autofree gchar *its = gateway_id(pusher);

			if (strcmp(its, id) == 0)
				lattice_account_remove_pusher_async(account, lattice_pusher_get_app_id(pusher), lattice_pusher_get_pushkey(pusher),
				                                    NULL, on_pusher, lattice_lrg_form_ref(form));
		}
	}
}

static const LatticeLrgFormFuncs notify_funcs = {
	.name = "notifications", .fill = notify_fill, .set = notify_set, .act = notify_act
};

/* @section: "rules", "keywords", "gateways" or "ignored" */
void
lattice_lrg_open_notifications(
	LatticeLrgBackend *self,
	const gchar       *section
){
	Notify *n = g_new0(Notify, 1);
	LatticeNotificationSettings *settings = lattice_app_get_notification_settings(self->app);
	LatticeLrgForm *form;

	if (settings != NULL)
		n->settings = g_object_ref(settings);
	form = lattice_lrg_open_form(self, &notify_funcs, "Notifications", n, notify_free);
	if (form == NULL)
		return;
	n->form = form;
	if (settings != NULL)
		n->changed_id = g_signal_connect(settings, "changed", G_CALLBACK(on_changed), n);
	g_free(form->section);
	form->section = g_strdup(section);
	lattice_lrg_form_update(form);
	ask_pushers(form);
}
