/* lattice-gtk-ai.c - the GTK side of the AI features
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: liblattice decides what may run, gathers what is
 * sent and talks to the model (src/ai/, src/keys/lattice-commands-ai.c).
 * Here:
 *
 *   - LatticeCommands::ai-confirm as one or two AdwAlertDialogs.  Cancel
 *     is the default and the close response; the second step of an
 *     encrypted room's remote destination is headed "ARE YOU REALLY
 *     SURE!?" and its button is destructive.
 *   - LatticeCommands::ai-result as a dialog: the answer as plain text
 *     (never markup), where it came from (a "remote" tag when it left
 *     the computer), any notice, the transcript under an expander, and
 *     Copy; Replace the draft for a rephrase; Capture for action items
 *     when the org-capture plugin is on.
 *   - ai-rephrase, which needs the composer's text.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* ── confirming ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend     *self;
	LatticeAiConfirmation *confirmation;
	guint                  step;
} Confirm;

static void
confirm_free(
	Confirm *c
){
	lattice_ai_confirmation_unref(c->confirmation);
	g_free(c);
}

static void show_step(Confirm *c);

static void
on_step_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Confirm *c = user_data;

	(void)dialog;
	if (g_strcmp0(response, "accept") != 0)
	{
		lattice_commands_ai_answer(c->self->commands, FALSE);
		confirm_free(c);
		return;
	}
	c->step++;
	if (c->step < lattice_ai_confirmation_get_n_steps(c->confirmation))
	{
		show_step(c);
		return;
	}
	lattice_commands_ai_answer(c->self->commands, TRUE);
	confirm_free(c);
}

static void
show_step(
	Confirm *c
){
	AdwDialog *dialog;
	gboolean last_loud = c->step == 1;

	dialog = adw_alert_dialog_new(lattice_ai_confirmation_get_heading(c->confirmation, c->step),
	                              lattice_ai_confirmation_get_body(c->confirmation, c->step));
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel");
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "accept",
	                              lattice_ai_confirmation_get_accept_label(c->confirmation, c->step));
	/* a remote destination for encrypted rooms is a destructive choice */
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "accept",
	                                         lattice_ai_confirmation_get_remote(c->confirmation) &&
	                                         lattice_ai_confirmation_get_encrypted(c->confirmation) ?
	                                         ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	if (last_loud)
		gtk_widget_add_css_class(GTK_WIDGET(dialog), "lattice-ai-really-sure");
	g_signal_connect(dialog, "response", G_CALLBACK(on_step_response), c);
	adw_dialog_present(dialog, c->self->window);
}

static gboolean
on_ai_confirm(
	LatticeCommands       *commands,
	LatticeAiConfirmation *confirmation,
	gpointer               user_data
){
	LatticeGtkBackend *self = user_data;
	Confirm *c;

	(void)commands;
	if (self->window == NULL)
		return FALSE;
	c = g_new0(Confirm, 1);
	c->self = self;
	c->confirmation = lattice_ai_confirmation_ref(confirmation);
	show_step(c);
	return TRUE;
}

/**
 * lattice_gtk_ai_confirm_change:
 * @self: the backend
 * @confirmation: what a settings change brings on
 * @done: (scope async): called with whether every step was accepted
 * @data: for @done
 *
 * The same dialogs for Preferences, whose writes are not commands.
 */
typedef struct
{
	LatticeGtkBackend     *self;
	LatticeAiConfirmation *confirmation;
	guint                  step;
	void                 (*done)(gboolean accepted, gpointer data);
	gpointer               data;
} ChangeConfirm;

static void change_step(ChangeConfirm *c, GtkWidget *parent);

/* the dialog change_step() showed last, for gui-smoke (weak) */
static AdwDialog *last_change_dialog;

static void
on_change_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	ChangeConfirm *c = user_data;
	gboolean more;

	if (g_strcmp0(response, "accept") != 0)
	{
		c->done(FALSE, c->data);
		lattice_ai_confirmation_unref(c->confirmation);
		g_free(c);
		return;
	}
	c->step++;
	more = c->step < lattice_ai_confirmation_get_n_steps(c->confirmation);
	if (more)
	{
		change_step(c, gtk_widget_get_parent(GTK_WIDGET(dialog)));
		return;
	}
	c->done(TRUE, c->data);
	lattice_ai_confirmation_unref(c->confirmation);
	g_free(c);
}

static void
change_step(
	ChangeConfirm *c,
	GtkWidget     *parent
){
	AdwDialog *dialog = adw_alert_dialog_new(lattice_ai_confirmation_get_heading(c->confirmation, c->step),
	                                         lattice_ai_confirmation_get_body(c->confirmation, c->step));

	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "cancel", "Keep it off");
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "accept",
	                              lattice_ai_confirmation_get_accept_label(c->confirmation, c->step));
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "accept",
	                                         lattice_ai_confirmation_get_remote(c->confirmation) &&
	                                         lattice_ai_confirmation_get_encrypted(c->confirmation) ?
	                                         ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_change_response), c);
	if (last_change_dialog != NULL)
		g_object_remove_weak_pointer(G_OBJECT(last_change_dialog), (gpointer *)&last_change_dialog);
	last_change_dialog = dialog;
	g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&last_change_dialog);
	adw_dialog_present(dialog, parent != NULL ? parent : c->self->window);
}

void
lattice_gtk_ai_confirm_change(
	LatticeGtkBackend     *self,
	GtkWidget             *parent,
	LatticeAiConfirmation *confirmation,
	void                 (*done)(gboolean accepted, gpointer data),
	gpointer               data
){
	ChangeConfirm *c = g_new0(ChangeConfirm, 1);

	c->self = self;
	c->confirmation = lattice_ai_confirmation_ref(confirmation);
	c->done = done;
	c->data = data;
	change_step(c, parent);
}

/* ── the answer ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	LatticeAiResult   *result;
	gchar             *room_id;   /* the pane a rephrase replaces the draft of */
} Shown;

static void
shown_free(
	gpointer data
){
	Shown *s = data;

	lattice_ai_result_unref(s->result);
	g_free(s->room_id);
	g_free(s);
}

/* the "/capture" command of the org-capture plugin, when it is on */
static gboolean
can_capture(
	LatticeGtkBackend *self
){
	LatticePluginManager *plugins = self->app != NULL ? lattice_app_get_plugins(self->app) : NULL;

	return plugins != NULL && lattice_plugin_manager_is_command(plugins, "/capture x");
}

static void
on_result_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Shown *s = user_data;
	const gchar *text = lattice_ai_result_get_text(s->result);

	(void)dialog;
	if (g_strcmp0(response, "copy") == 0)
		gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(s->self->window)), text);
	else if (g_strcmp0(response, "replace") == 0)
	{
		LatticeGtkChat *chat = s->self->chat;

		/* only into the pane the draft came from: a room switch keeps the old draft */
		if (chat != NULL && g_strcmp0(chat->room_id, s->room_id) == 0)
		{
			lattice_gtk_composer_set_text(chat, text);
			lattice_gtk_composer_focus(chat);
		}
	}
	else if (g_strcmp0(response, "capture") == 0)
	{
		g_autofree gchar *line = g_strconcat("/capture ", text, NULL);
		g_autofree gchar *output = NULL;
		g_autoptr(GError) error = NULL;

		if (!lattice_plugin_manager_run_command(lattice_app_get_plugins(s->self->app), s->room_id, line,
		                                        &output, &error))
			lattice_minibuffer_message(s->self->minibuffer, error->message);
		else
			lattice_minibuffer_message(s->self->minibuffer, output != NULL ? output : "Captured");
	}
}

static gboolean
on_ai_result(
	LatticeCommands *commands,
	LatticeAiResult *result,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeAiFeature feature = lattice_ai_result_get_feature(result);
	g_autofree gchar *source = lattice_ai_result_describe_source(result);
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *answer;
	GtkWidget *where;
	Shown *s;

	(void)commands;
	if (self->window == NULL)
		return FALSE;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

	/* where it came from, a warning colour when it left the computer */
	where = gtk_label_new(source);
	gtk_label_set_xalign(GTK_LABEL(where), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(where), TRUE);
	gtk_widget_add_css_class(where, "caption");
	gtk_widget_add_css_class(where, lattice_ai_result_get_remote(result) ? "warning" : "dim-label");
	gtk_box_append(GTK_BOX(box), where);

	/* the answer: plain text, never markup (gtk_label_set_text) */
	answer = gtk_label_new(NULL);
	gtk_label_set_text(GTK_LABEL(answer), lattice_ai_result_get_text(result));
	gtk_label_set_selectable(GTK_LABEL(answer), TRUE);
	gtk_label_set_wrap(GTK_LABEL(answer), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(answer), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_xalign(GTK_LABEL(answer), 0.0f);
	if (feature == LATTICE_AI_FEATURE_ACTION_ITEMS)
		gtk_widget_add_css_class(answer, "monospace");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 480);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), answer);
	gtk_box_append(GTK_BOX(box), scroller);

	if (lattice_ai_result_get_notice(result) != NULL)
	{
		GtkWidget *notice = gtk_label_new(lattice_ai_result_get_notice(result));

		gtk_label_set_xalign(GTK_LABEL(notice), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(notice), TRUE);
		gtk_widget_add_css_class(notice, "dim-label");
		gtk_box_append(GTK_BOX(box), notice);
	}
	if (lattice_ai_result_get_transcript(result) != NULL)
	{
		GtkWidget *expander = gtk_expander_new("Transcript");
		GtkWidget *transcript = gtk_label_new(NULL);
		GtkWidget *tscroll = gtk_scrolled_window_new();

		gtk_label_set_text(GTK_LABEL(transcript), lattice_ai_result_get_transcript(result));
		gtk_label_set_selectable(GTK_LABEL(transcript), TRUE);
		gtk_label_set_wrap(GTK_LABEL(transcript), TRUE);
		gtk_label_set_xalign(GTK_LABEL(transcript), 0.0f);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(tscroll), 240);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(tscroll), TRUE);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(tscroll), transcript);
		gtk_expander_set_child(GTK_EXPANDER(expander), tscroll);
		gtk_box_append(GTK_BOX(box), expander);
	}

	dialog = adw_alert_dialog_new(lattice_ai_feature_get_label(feature), NULL);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "copy", "Copy");
	if (feature == LATTICE_AI_FEATURE_REPHRASE)
	{
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "replace", "Replace the draft");
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "replace", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "replace");
	}
	if ((feature == LATTICE_AI_FEATURE_ACTION_ITEMS || feature == LATTICE_AI_FEATURE_CALL_NOTES) && can_capture(self))
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "capture", "Capture to org");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "close");
	adw_dialog_set_content_width(dialog, 640);

	s = g_new0(Shown, 1);
	s->self = self;
	s->result = lattice_ai_result_ref(result);
	s->room_id = g_strdup(self->chat != NULL ? self->chat->room_id : NULL);
	g_signal_connect_data(dialog, "response", G_CALLBACK(on_result_response), s,
	                      (GClosureNotify)(void (*)(void))shown_free, 0);
	adw_dialog_present(dialog, self->window);
	return TRUE;
}

/* ── rephrase: the composer's text ───────────────────────────────────── */

static void
cmd_rephrase(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	g_autofree gchar *draft = NULL;

	if (argument != NULL && *argument != '\0')
	{
		lattice_commands_ai_rephrase(commands, argument);
		return;
	}
	if (self->chat == NULL || self->chat->room_id == NULL)
		return;
	draft = lattice_gtk_composer_get_text(self->chat);
	lattice_commands_set_room_id(commands, self->chat->room_id);
	lattice_commands_ai_rephrase(commands, draft);
}

/**
 * lattice_gtk_ai_connect:
 * @self: the backend
 *
 * Shows AI confirmations and answers, and gives ai-rephrase the
 * composer's text.  Called once the backend has its commands.
 */
void
lattice_gtk_ai_connect(
	LatticeGtkBackend *self
){
	g_signal_connect(self->commands, "ai-confirm", G_CALLBACK(on_ai_confirm), self);
	g_signal_connect(self->commands, "ai-result", G_CALLBACK(on_ai_result), self);
	lattice_commands_register(self->commands, "ai-rephrase", "AI: rephrase the composer's text", cmd_rephrase,
	                          self, NULL);
}

/* ── gui-smoke ───────────────────────────────────────────────────────── */

static void
on_smoke_answered(
	gboolean accepted,
	gpointer data
){
	*(gint *)data = accepted ? 1 : 0;
}

/**
 * lattice_gtk_ai_smoke:
 * @self: the backend
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_AI=1): the Preferences dialog's size,
 * and the real confirmation for turning an AI feature on in encrypted
 * rooms with a remote model: two steps, the second "ARE YOU REALLY
 * SURE!?", declined at the second, which must leave the switch off.
 * Prints "gui-smoke: ..." lines the script checks.
 */
void
lattice_gtk_ai_smoke(
	LatticeGtkBackend *self
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autoptr(LatticeAiConfirmation) c = NULL;
	AdwDialog *prefs;
	gint answered = -1;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	/* the dialog's size (it is never shown here) */
	prefs = lattice_gtk_prefs_new(self, "ai");
	g_print("gui-smoke: preferences %d x %d\n", adw_dialog_get_content_width(prefs),
	        adw_dialog_get_content_height(prefs));
	g_object_ref_sink(prefs);
	g_object_unref(prefs);

	/* encrypted rooms, a remote model: two steps */
	lattice_config_set_boolean(config, "ai.enabled", TRUE, NULL);
	lattice_config_set_string(config, "ai.encrypted.provider", "claude", NULL);
	c = lattice_ai_confirmation_for_change(config, "ai.features.summarize.encrypted", "true");
	if (c == NULL)
	{
		g_print("gui-smoke: AI confirmation: none\n");
		return;
	}
	lattice_gtk_ai_confirm_change(self, GTK_WIDGET(self->window), c, on_smoke_answered, &answered);
	if (last_change_dialog != NULL)
		first = g_strdup(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(last_change_dialog)));
	if (last_change_dialog != NULL)
		g_signal_emit_by_name(last_change_dialog, "response", "accept");
	if (last_change_dialog != NULL)
		second = g_strdup(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(last_change_dialog)));
	if (last_change_dialog != NULL)
		g_signal_emit_by_name(last_change_dialog, "response", "cancel");
	g_print("gui-smoke: AI confirmation steps: %u (\"%s\", then \"%s\"), declined: %s, switch %s\n",
	        lattice_ai_confirmation_get_n_steps(c), first != NULL ? first : "?", second != NULL ? second : "?",
	        answered == 0 ? "yes" : "no",
	        lattice_config_get_boolean(config, "ai.features.summarize.encrypted") ? "on" : "off");
}
