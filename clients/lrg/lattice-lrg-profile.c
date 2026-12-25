/* lattice-lrg-profile.c - your accounts and their settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The accounts there are, which one is shown, and for that one: name,
 * picture, status, email addresses, password, signing out, deactivation.
 * Every decision is liblattice's, deactivation above all: it goes only with
 * the account's own id typed out (lattice_account_deactivation_confirmed()).
 *
 * A new password is typed twice; both copies are wiped as soon as they are
 * compared.  The current one, when the server wants it, is asked for by the
 * account through the frontend's prompt.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	LatticeAccount *account;          /* or NULL: nobody is signed in */
	GListModel     *addresses;        /* LatticeThirdPartyId, NULL until they came */
	gboolean        no_addresses;     /* the server did not say */
	gchar          *password;         /* the first of the two, wiped */
	gboolean        sign_out_others;
	gboolean        delete_data;
	gboolean        erase;
} Profile;

static void
profile_free(
	gpointer data
){
	Profile *p = data;

	g_clear_object(&p->account);
	g_clear_object(&p->addresses);
	if (p->password != NULL)
		lattice_secret_free(p->password);
	g_free(p);
}

static void
on_addresses(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Profile *p = form->data;
	g_autoptr(GError) error = NULL;
	GListModel *all = lattice_account_list_3pids_finish(LATTICE_ACCOUNT(source), result, &error);

	p->no_addresses = all == NULL;
	if (all != NULL)
	{
		g_clear_object(&p->addresses);
		p->addresses = all;
	}
	else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
ask_addresses(
	LatticeLrgForm *form
){
	Profile *p = form->data;

	if (p->account != NULL && lattice_account_get_signed_in(p->account))
		lattice_account_list_3pids_async(p->account, NULL, on_addresses, lattice_lrg_form_ref(form));
}

static LatticeLrgFormRow *
add(
	LatticeLrgForm        *form,
	LatticeLrgFormRowKind  kind,
	const gchar           *id,
	const gchar           *title,
	const gchar           *detail,
	const gchar           *value
){
	LatticeLrgFormRow *row = lattice_lrg_form_add(form->rows, kind, NULL, id, title, detail);

	row->value = g_strdup(value);
	return row;
}

static void
profile_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	Profile *p = form->data;
	GListModel *all = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	LatticeLrgFormRow *row;
	guint i;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Accounts", NULL);
	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(all, i);
		const gchar *user_id = lattice_account_get_user_id(account);
		g_autofree gchar *id = g_strconcat("account:", user_id != NULL ? user_id : "", NULL);
		g_autofree gchar *label = lattice_account_get_label(account);

		row = add(form, LATTICE_LRG_FORM_ITEM, id, label, user_id,
		          account == p->account ? "shown" : lattice_account_get_signed_in(account) ? "switch to it" : "signed out");
		row->mxc = g_strdup(lattice_account_get_avatar_mxc(account) != NULL ? lattice_account_get_avatar_mxc(account) : "");
	}
	if (lattice_app_get_demo(self->app))
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
		                           "This is the offline demo. Start lattice without --demo to sign in.", NULL);
		return;
	}
	(void)add(form, LATTICE_LRG_FORM_BUTTON, "add", "Add an account", "Sign in to another one; both stay signed in.", "Add\xe2\x80\xa6");
	if (p->account == NULL || !lattice_account_get_signed_in(p->account))
		return;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Profile", "What other people see of you.");
	(void)add(form, LATTICE_LRG_FORM_ENTRY, "name", "Name", NULL, lattice_account_get_display_name(p->account));
	(void)add(form, LATTICE_LRG_FORM_ENTRY, "avatar", "Picture", "The path of an image on this computer.", NULL);
	(void)add(form, LATTICE_LRG_FORM_ITEM, "choose:avatar", "Choose a picture\xe2\x80\xa6", NULL, NULL);
	(void)add(form, LATTICE_LRG_FORM_ENTRY, "status", "Status", "Shared with your presence, when that is on.",
	          lattice_account_get_status_message(p->account));

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Email addresses",
	                           "Used to reset your password and, if you allow it, to be found.");
	/* not known is not none */
	if (p->addresses == NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
		                           p->no_addresses ? "Your homeserver did not say which there are."
		                                           : "Asking your homeserver which there are\xe2\x80\xa6", NULL);
	for (i = 0; p->addresses != NULL && i < g_list_model_get_n_items(p->addresses); i++)
	{
		g_autoptr(LatticeThirdPartyId) one = g_list_model_get_item(p->addresses, i);
		g_autofree gchar *id = g_strdup_printf("3pid:%s:%s", lattice_third_party_id_get_medium(one),
		                                       lattice_third_party_id_get_address(one));

		row = add(form, LATTICE_LRG_FORM_BUTTON, id, lattice_third_party_id_get_address(one),
		          strcmp(lattice_third_party_id_get_medium(one), "email") == 0 ? "Email" : "Phone", "Remove");
		row->danger = TRUE;
	}
	if (lattice_account_get_email_pending(p->account))
	{
		(void)add(form, LATTICE_LRG_FORM_BUTTON, "confirm-email", "Open the link in the mail, then confirm", NULL, "Confirm");
		(void)add(form, LATTICE_LRG_FORM_BUTTON, "cancel-email", "Or leave it", NULL, "Cancel");
	}
	else
		(void)add(form, LATTICE_LRG_FORM_ENTRY, "email", "Add an address", "The server sends a mail with a link to it.", NULL);

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Password",
	                           "Your current password is asked for when you change it.");
	(void)add(form, LATTICE_LRG_FORM_SECRET, "password", "New password", NULL, p->password != NULL ? "Typed once" : NULL);
	row = add(form, LATTICE_LRG_FORM_SECRET, "password-again", "New password again", "Changes it when both are the same.", NULL);
	row->enabled = p->password != NULL;
	(void)add(form, LATTICE_LRG_FORM_SWITCH, "others", "Sign out every other session", NULL, p->sign_out_others ? "true" : "false");

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Leave", NULL);
	(void)add(form, LATTICE_LRG_FORM_SWITCH, "delete-data", "Delete this computer's copy as well",
	          "Messages and keys stored here. Without a backup the keys are lost.", p->delete_data ? "true" : "false");
	row = add(form, LATTICE_LRG_FORM_BUTTON, "sign-out", "Sign out", lattice_account_get_user_id(p->account), "Sign out\xe2\x80\xa6");
	row->danger = TRUE;
	(void)add(form, LATTICE_LRG_FORM_SWITCH, "erase", "When deactivating, ask the server to erase my messages", NULL,
	          p->erase ? "true" : "false");
	row = add(form, LATTICE_LRG_FORM_ENTRY, "deactivate", "Deactivate this account",
	          "Permanent: nobody can sign in to it or register its id again. Type your full user id to do it.", NULL);
	row->danger = TRUE;
}

/* A change of the account's ended. */
static void
on_admin(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_admin_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_lrg_form_say(form, "Done");
	else
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	if (!form->closed)
		ask_addresses(form);
	lattice_lrg_form_unref(form);
}

static void
on_profile(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_account_profile_finish(LATTICE_ACCOUNT(source), result, &error) ? "Saved" : error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_logged_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, &error);

	if (self->app != NULL)
	{
		lattice_lrg_set_status(self, ok ? "Signed out" : error->message);
		lattice_lrg_accounts_check(self);
	}
	g_object_unref(self);
}

static void
on_deactivated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	LatticeLrgBackend *self = form->self;
	g_autoptr(GError) error = NULL;

	if (!lattice_account_admin_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else if (self->app != NULL)
	{
		if (!form->closed)
			lattice_lrg_close_form(form);
		lattice_lrg_set_status(self, "The account was deactivated and signed out");
		lattice_lrg_accounts_check(self);
	}
	lattice_lrg_form_unref(form);
}

static void
profile_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Profile *p = form->data;
	g_autoptr(GError) error = NULL;
	gboolean on = strcmp(value, "true") == 0;

	if (p->account == NULL)
		return;
	if (strcmp(id, "name") == 0)
		lattice_account_set_display_name_async(p->account, value, NULL, on_profile, lattice_lrg_form_ref(form));
	else if (strcmp(id, "avatar") == 0 && *value != '\0')
	{
		g_autofree gchar *path = lattice_path_expand(value);

		lattice_lrg_form_say(form, "Uploading\xe2\x80\xa6");
		lattice_account_set_avatar_async(p->account, path, NULL, on_profile, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "status") == 0)
		lattice_lrg_form_say(form, lattice_account_set_status_message(p->account, value, &error) ? "Saved" : error->message);
	else if (strcmp(id, "email") == 0 && *value != '\0')
		lattice_account_request_email_async(p->account, value, NULL, on_admin, lattice_lrg_form_ref(form));
	else if (strcmp(id, "others") == 0)
		p->sign_out_others = on;
	else if (strcmp(id, "delete-data") == 0)
		p->delete_data = on;
	else if (strcmp(id, "erase") == 0)
		p->erase = on;
	else if (strcmp(id, "password") == 0)
	{
		if (p->password != NULL)
			lattice_secret_free(g_steal_pointer(&p->password));
		if (*value != '\0')
			p->password = g_strdup(value);
	}
	else if (strcmp(id, "password-again") == 0 && p->password != NULL)
	{
		gboolean same = strcmp(p->password, value) == 0;

		if (same)
		{
			lattice_lrg_form_say(form, "Changing it\xe2\x80\xa6");
			lattice_account_change_password_async(p->account, value, p->sign_out_others, NULL, on_admin,
			                                      lattice_lrg_form_ref(form));
		}
		else
			lattice_lrg_form_say(form, "The two are not the same: type both again");
		lattice_secret_free(g_steal_pointer(&p->password));
	}
	else if (strcmp(id, "deactivate") == 0 && *value != '\0')
	{
		if (!lattice_account_deactivation_confirmed(p->account, value))
			lattice_lrg_form_say(form, "That is not this account's id; nothing was done");
		else
		{
			lattice_lrg_form_say(form, "Deactivating\xe2\x80\xa6");
			lattice_account_deactivate_async(p->account, value, p->erase, NULL, on_deactivated, lattice_lrg_form_ref(form));
			return;
		}
	}
	lattice_lrg_form_update(form);
}

static void
on_sign_out(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;
	Profile *p = form->data;

	(void)yes;
	lattice_account_logout_async(p->account, p->delete_data, NULL, on_logged_out, g_object_ref(self));
	if (!form->closed)
		lattice_lrg_close_form(form);
	lattice_lrg_form_unref(form);
}

static void
profile_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Profile *p = form->data;
	LatticeAccountManager *manager = lattice_app_get_accounts(self->app);

	if (g_str_has_prefix(id, "account:"))
	{
		LatticeAccount *account = lattice_account_manager_lookup(manager, id + 8);
		g_autofree gchar *user_id = g_strdup(id + 8);
		g_autoptr(GError) error = NULL;

		if (account == NULL || account == p->account)
			return;
		lattice_lrg_close_forms(self);
		if (!lattice_account_manager_set_active(manager, user_id, &error))
			lattice_lrg_set_status(self, error->message);
	}
	else if (strcmp(id, "add") == 0)
	{
		lattice_lrg_close_forms(self);
		lattice_lrg_open_page(self, LRG_PAGE_LOGIN);
	}
	else if (strcmp(id, "confirm-email") == 0)
		lattice_account_confirm_email_async(p->account, NULL, on_admin, lattice_lrg_form_ref(form));
	else if (strcmp(id, "cancel-email") == 0)
	{
		lattice_account_cancel_email(p->account);
		lattice_lrg_form_update(form);
	}
	else if (g_str_has_prefix(id, "3pid:"))
	{
		g_auto(GStrv) parts = g_strsplit(id, ":", 3);

		lattice_account_remove_3pid_async(p->account, parts[1], parts[2], NULL, on_admin, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "sign-out") == 0)
	{
		g_autofree gchar *text = g_strdup_printf("%s%s", lattice_account_get_user_id(p->account), p->delete_data
		                                         ? "\n\nIts messages and keys on this computer are deleted, too. Without a key backup "
		                                           "your encrypted history is lost."
		                                         : "\n\nWhat is stored on this computer stays, encrypted.");

		lattice_lrg_ask_full(form, "Sign out?", text, "Sign out", on_sign_out, lattice_lrg_form_ref(form),
		                     (GDestroyNotify)lattice_lrg_form_unref);
	}
}

static const LatticeLrgFormFuncs profile_funcs = {
	.name = "accounts", .fill = profile_fill, .set = profile_set, .act = profile_act
};

void
lattice_lrg_open_accounts(
	LatticeLrgBackend *self
){
	Profile *p = g_new0(Profile, 1);
	LatticeAccount *active = lattice_app_get_active_account(self->app);
	LatticeLrgForm *form;

	if (active != NULL)
		p->account = g_object_ref(active);
	p->sign_out_others = TRUE;
	form = lattice_lrg_open_form(self, &profile_funcs, "Accounts", p, profile_free);
	if (form != NULL)
		ask_addresses(form);
}
