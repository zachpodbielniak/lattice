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
 *   - the answer in the side pane's AI page, streamed as it is written
 *     (::ai-started, ::ai-delta, ::ai-failed, ::ai-result), with Stop,
 *     where it came from, Copy, Replace the draft for a rephrase and
 *     Capture for action items when the org-capture plugin is on.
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
	/* the accept button names the provider in full: wide enough for it */
	adw_alert_dialog_set_prefer_wide_layout(ADW_ALERT_DIALOG(dialog), TRUE);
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
	/* the accept button names the provider in full: wide enough for it */
	adw_alert_dialog_set_prefer_wide_layout(ADW_ALERT_DIALOG(dialog), TRUE);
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

/* ── the answer: a page of the side pane ─────────────────────────────── */

/*
 * The AI page of the side pane (beside the room info and the threads):
 *
 *   header   the feature, where it went ("via Ollama · gemma4:e4b
 *            (local)", a warning colour when remote), Stop while it runs,
 *            Close;
 *   body     the answer as it streams in (LatticeCommands::ai-delta), then
 *            the whole, cleaned answer; plain text, never markup; a notice
 *            and the transcript (an expander) under it;
 *   actions  Copy; Replace the draft (a rephrase, into the pane the draft
 *            came from only); Capture to org (action items and call notes,
 *            when the org-capture plugin's /capture is on).
 */
struct _LatticeGtkAiPane
{
	LatticeGtkBackend *self;
	GtkWidget         *root;        /* AdwToolbarView */
	GtkWidget         *title;       /* AdwWindowTitle */
	GtkWidget         *stop;
	GtkWidget         *spinner;
	GtkWidget         *source;
	GtkWidget         *answer;
	GtkWidget         *notice;
	GtkWidget         *transcript_expander;
	GtkWidget         *transcript;
	GtkWidget         *copy;
	GtkWidget         *replace;
	GtkWidget         *capture;
	GString           *streamed;    /* the pieces so far */
	LatticeAiResult   *result;      /* the last whole answer */
	gchar             *room_id;     /* the room the request was for */
	LatticeAiFeature   feature;
	gboolean           running;
};

typedef struct _LatticeGtkAiPane AiPane;

/* the "/capture" command of the org-capture plugin, when it is on */
static gboolean
can_capture(
	LatticeGtkBackend *self
){
	LatticePluginManager *plugins = self->app != NULL ? lattice_app_get_plugins(self->app) : NULL;

	return plugins != NULL && lattice_plugin_manager_is_command(plugins, "/capture x");
}

static void
pane_set_running(
	AiPane   *pane,
	gboolean  running
){
	pane->running = running;
	gtk_widget_set_visible(pane->stop, running);
	gtk_widget_set_visible(pane->spinner, running);
	if (running)
		gtk_spinner_start(GTK_SPINNER(pane->spinner));
	else
		gtk_spinner_stop(GTK_SPINNER(pane->spinner));
	gtk_widget_set_sensitive(pane->copy, !running && pane->result != NULL);
	gtk_widget_set_visible(pane->replace, !running && pane->result != NULL &&
	                                      pane->feature == LATTICE_AI_FEATURE_REPHRASE);
	gtk_widget_set_visible(pane->capture, !running && pane->result != NULL &&
	                                      (pane->feature == LATTICE_AI_FEATURE_ACTION_ITEMS ||
	                                       pane->feature == LATTICE_AI_FEATURE_CALL_NOTES) &&
	                                      can_capture(pane->self));
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   data
){
	AiPane *pane = data;

	(void)button;
	if (pane->self->commands != NULL)
		lattice_commands_ai_stop(pane->self->commands);
}

static void
on_close_clicked(
	GtkButton *button,
	gpointer   data
){
	AiPane *pane = data;

	(void)button;
	lattice_gtk_threads_close(pane->self);
}

static void
on_copy_clicked(
	GtkButton *button,
	gpointer   data
){
	AiPane *pane = data;

	(void)button;
	if (pane->result != NULL)
	{
		gdk_clipboard_set_text(gtk_widget_get_clipboard(pane->root), lattice_ai_result_get_text(pane->result));
		lattice_gtk_toast(pane->self, "Copied");
	}
}

static void
on_replace_clicked(
	GtkButton *button,
	gpointer   data
){
	AiPane *pane = data;
	LatticeGtkChat *chat = pane->self->chat;

	(void)button;
	if (pane->result == NULL)
		return;
	/* only into the pane the draft came from: a room switch keeps the old draft */
	if (chat == NULL || g_strcmp0(chat->room_id, pane->room_id) != 0)
	{
		lattice_gtk_toast(pane->self, "That draft was in another room");
		return;
	}
	lattice_gtk_composer_set_text(chat, lattice_ai_result_get_text(pane->result));
	lattice_gtk_composer_focus(chat);
}

static void
on_capture_clicked(
	GtkButton *button,
	gpointer   data
){
	AiPane *pane = data;
	g_autofree gchar *line = NULL;
	g_autofree gchar *output = NULL;
	g_autoptr(GError) error = NULL;

	(void)button;
	if (pane->result == NULL)
		return;
	line = g_strconcat("/capture ", lattice_ai_result_get_text(pane->result), NULL);
	if (!lattice_plugin_manager_run_command(lattice_app_get_plugins(pane->self->app), pane->room_id, line,
	                                        &output, &error))
		lattice_gtk_toast(pane->self, error->message);
	else
		lattice_gtk_toast(pane->self, output != NULL ? output : "Captured");
}

static GtkWidget *
wrapped_label(
	void
){
	GtkWidget *label = gtk_label_new(NULL);

	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	return label;
}

/**
 * lattice_gtk_ai_pane_new:
 * @self: the backend
 *
 * The AI page of the side pane (lattice-gtk-threads.c adds it).
 *
 * Returns: (transfer floating): the page
 */
GtkWidget *
lattice_gtk_ai_pane_new(
	LatticeGtkBackend *self
){
	AiPane *pane = g_new0(AiPane, 1);
	GtkWidget *header;
	GtkWidget *close;
	GtkWidget *body;
	GtkWidget *scroller;
	GtkWidget *actions;

	pane->self = self;
	pane->streamed = g_string_new(NULL);
	self->ai_pane = pane;

	pane->root = adw_toolbar_view_new();
	header = adw_header_bar_new();
	pane->title = adw_window_title_new("AI", NULL);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), pane->title);
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	close = gtk_button_new_from_icon_name("window-close-symbolic");
	gtk_widget_set_tooltip_text(close, "Close");
	g_signal_connect(close, "clicked", G_CALLBACK(on_close_clicked), pane);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), close);
	pane->stop = gtk_button_new_from_icon_name("media-playback-stop-symbolic");
	gtk_widget_set_tooltip_text(pane->stop, "Stop (C-g)");
	gtk_widget_add_css_class(pane->stop, "destructive-action");
	g_signal_connect(pane->stop, "clicked", G_CALLBACK(on_stop_clicked), pane);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), pane->stop);
	pane->spinner = gtk_spinner_new();
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), pane->spinner);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(pane->root), header);

	body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_margin_start(body, 14);
	gtk_widget_set_margin_end(body, 14);
	gtk_widget_set_margin_top(body, 10);
	gtk_widget_set_margin_bottom(body, 10);
	pane->source = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(pane->source), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(pane->source), TRUE);
	gtk_widget_add_css_class(pane->source, "caption");
	gtk_box_append(GTK_BOX(body), pane->source);
	pane->answer = wrapped_label();
	gtk_widget_add_css_class(pane->answer, "lattice-ai-answer");
	gtk_box_append(GTK_BOX(body), pane->answer);
	pane->notice = wrapped_label();
	gtk_widget_add_css_class(pane->notice, "dim-label");
	gtk_box_append(GTK_BOX(body), pane->notice);
	pane->transcript_expander = gtk_expander_new("Transcript");
	pane->transcript = wrapped_label();
	gtk_expander_set_child(GTK_EXPANDER(pane->transcript_expander), pane->transcript);
	gtk_box_append(GTK_BOX(body), pane->transcript_expander);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), body);
	gtk_widget_set_vexpand(scroller, TRUE);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(pane->root), scroller);

	actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_start(actions, 10);
	gtk_widget_set_margin_end(actions, 10);
	gtk_widget_set_margin_top(actions, 6);
	gtk_widget_set_margin_bottom(actions, 6);
	pane->copy = gtk_button_new_with_label("Copy");
	g_signal_connect(pane->copy, "clicked", G_CALLBACK(on_copy_clicked), pane);
	gtk_box_append(GTK_BOX(actions), pane->copy);
	pane->replace = gtk_button_new_with_label("Replace the draft");
	gtk_widget_add_css_class(pane->replace, "suggested-action");
	g_signal_connect(pane->replace, "clicked", G_CALLBACK(on_replace_clicked), pane);
	gtk_box_append(GTK_BOX(actions), pane->replace);
	pane->capture = gtk_button_new_with_label("Capture to org");
	g_signal_connect(pane->capture, "clicked", G_CALLBACK(on_capture_clicked), pane);
	gtk_box_append(GTK_BOX(actions), pane->capture);
	adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(pane->root), actions);

	gtk_widget_set_visible(pane->notice, FALSE);
	gtk_widget_set_visible(pane->transcript_expander, FALSE);
	pane_set_running(pane, FALSE);
	gtk_label_set_text(GTK_LABEL(pane->answer), "AI answers appear here.");
	return pane->root;
}

/**
 * lattice_gtk_ai_free:
 * @self: the backend
 *
 * Lets go of the pane's state (its widgets are the window's).
 */
void
lattice_gtk_ai_free(
	LatticeGtkBackend *self
){
	AiPane *pane = self->ai_pane;

	if (pane == NULL)
		return;
	self->ai_pane = NULL;
	g_string_free(pane->streamed, TRUE);
	g_clear_pointer(&pane->result, lattice_ai_result_unref);
	g_free(pane->room_id);
	g_free(pane);
}

static void
on_ai_started(
	LatticeCommands  *commands,
	LatticeAiRequest *request,
	const gchar      *destination,
	gpointer          user_data
){
	LatticeGtkBackend *self = user_data;
	AiPane *pane = self->ai_pane;
	g_autofree gchar *where = NULL;

	(void)commands;
	if (pane == NULL)
		return;
	pane->feature = lattice_ai_request_get_feature(request);
	g_free(pane->room_id);
	pane->room_id = g_strdup(lattice_ai_request_get_room_id(request) != NULL ?
	                         lattice_ai_request_get_room_id(request) :
	                         self->chat != NULL ? self->chat->room_id : NULL);
	g_clear_pointer(&pane->result, lattice_ai_result_unref);
	g_string_truncate(pane->streamed, 0);
	adw_window_title_set_title(ADW_WINDOW_TITLE(pane->title), lattice_ai_feature_get_label(pane->feature));
	adw_window_title_set_subtitle(ADW_WINDOW_TITLE(pane->title), NULL);
	where = g_strdup_printf("via %s", destination);
	gtk_label_set_text(GTK_LABEL(pane->source), where);
	gtk_widget_remove_css_class(pane->source, "warning");
	gtk_widget_add_css_class(pane->source, "dim-label");
	if (strstr(destination, "(remote)") != NULL)
	{
		gtk_widget_remove_css_class(pane->source, "dim-label");
		gtk_widget_add_css_class(pane->source, "warning");
	}
	gtk_label_set_text(GTK_LABEL(pane->answer), "\xe2\x80\xa6");
	gtk_widget_set_visible(pane->notice, FALSE);
	gtk_widget_set_visible(pane->transcript_expander, FALSE);
	pane_set_running(pane, TRUE);
	lattice_gtk_threads_show_page(self, "ai");
}

static void
on_ai_delta(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	AiPane *pane = self->ai_pane;

	(void)commands;
	if (pane == NULL || !pane->running)
		return;
	g_string_append(pane->streamed, text);
	/* plain text, never markup */
	gtk_label_set_text(GTK_LABEL(pane->answer), pane->streamed->str);
}

static void
on_ai_failed(
	LatticeCommands *commands,
	const gchar     *message,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	AiPane *pane = self->ai_pane;
	g_autofree gchar *text = NULL;

	(void)commands;
	if (pane == NULL || !pane->running)
		return;
	pane_set_running(pane, FALSE);
	text = message != NULL && *message != '\0' ? g_strdup(message) : g_strdup("Stopped.");
	if (pane->streamed->len > 0)
	{
		g_autofree gchar *with = g_strdup_printf("%s\n\n\xe2\x80\x94 %s", pane->streamed->str, text);

		gtk_label_set_text(GTK_LABEL(pane->answer), with);
	}
	else
		gtk_label_set_text(GTK_LABEL(pane->answer), text);
}

static gboolean
on_ai_result(
	LatticeCommands *commands,
	LatticeAiResult *result,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	AiPane *pane = self->ai_pane;
	g_autofree gchar *source = NULL;

	(void)commands;
	if (pane == NULL || self->window == NULL)
		return FALSE;
	g_clear_pointer(&pane->result, lattice_ai_result_unref);
	pane->result = lattice_ai_result_ref(result);
	pane->feature = lattice_ai_result_get_feature(result);
	source = lattice_ai_result_describe_source(result);
	gtk_label_set_text(GTK_LABEL(pane->source), source);
	gtk_widget_remove_css_class(pane->source, lattice_ai_result_get_remote(result) ? "dim-label" : "warning");
	gtk_widget_add_css_class(pane->source, lattice_ai_result_get_remote(result) ? "warning" : "dim-label");
	/* the whole, cleaned answer replaces the pieces: plain text, never markup */
	gtk_label_set_text(GTK_LABEL(pane->answer), lattice_ai_result_get_text(result));
	if (pane->feature == LATTICE_AI_FEATURE_ACTION_ITEMS)
		gtk_widget_add_css_class(pane->answer, "monospace");
	else
		gtk_widget_remove_css_class(pane->answer, "monospace");
	gtk_widget_set_visible(pane->notice, lattice_ai_result_get_notice(result) != NULL);
	if (lattice_ai_result_get_notice(result) != NULL)
		gtk_label_set_text(GTK_LABEL(pane->notice), lattice_ai_result_get_notice(result));
	gtk_widget_set_visible(pane->transcript_expander, lattice_ai_result_get_transcript(result) != NULL);
	if (lattice_ai_result_get_transcript(result) != NULL)
		gtk_label_set_text(GTK_LABEL(pane->transcript), lattice_ai_result_get_transcript(result));
	pane_set_running(pane, FALSE);
	lattice_gtk_threads_show_page(self, "ai");
	return TRUE;
}

/* ── a caption for an image being sent ──────────────────────────────── */

/*
 * The attachment strip's Describe: the image read off the main loop, a
 * DESCRIBE_IMAGE request with its bytes (the library asks the vision
 * model for one sentence of alt text), the agreement asked for first when
 * needed, and the sentence put in the composer as the image's caption, to
 * edit.  Nothing is sent.
 */
typedef struct
{
	LatticeGtkBackend *self;
	LatticeGtkTarget  *target;   /* the conversation the image waits in */
	gchar             *path;     /* the image */
	gchar             *before;   /* the composer's text at the click */
	gchar             *room_id;
	GBytes            *bytes;
	gchar             *mimetype;
} Describe;

static void
describe_free(
	Describe *d
){
	lattice_gtk_target_free(d->target);
	g_free(d->path);
	g_free(d->before);
	g_free(d->room_id);
	g_clear_pointer(&d->bytes, g_bytes_unref);
	g_free(d->mimetype);
	g_free(d);
}

static void describe_run(Describe *d);

static void
on_describe_agreed(
	gboolean accepted,
	gpointer data
){
	Describe *d = data;
	LatticeConfig *config = lattice_app_get_config(d->self->app);

	if (!accepted)
	{
		describe_free(d);
		return;
	}
	/* agreed: recorded, saved, and asked again */
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_DESCRIBE_IMAGE);
		g_autoptr(LatticeAiConfirmation) c = NULL;

		lattice_ai_request_set_room_id(request, d->room_id);
		c = lattice_ai_get_pending_confirmation(lattice_app_get_ai(d->self->app), request);
		if (c != NULL)
			lattice_ai_confirmation_accept(c, config);
	}
	lattice_config_save_in_background(config);
	describe_run(d);
}

/* "Use it" in the toast: the suggestion, if its conversation is still open. */
static void
on_caption_taken(
	AdwToast *toast,
	gpointer  user_data
){
	LatticeGtkTarget *target = user_data;
	LatticeGtkChat *chat = lattice_gtk_target_get_pane(target);

	if (chat == NULL || lattice_gtk_is_locked(target->backend))
		return;
	lattice_gtk_composer_set_text(chat, g_object_get_data(G_OBJECT(toast), "lattice-caption"));
	lattice_gtk_composer_focus(chat);
}

static void
target_free_closure(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	lattice_gtk_target_free(data);
}

/* Something was written while the model worked: that stays, and the caption
 * is offered. */
static void
offer_caption(
	Describe    *d,
	const gchar *caption
){
	AdwToast *toast = lattice_gtk_toast_new("A caption is ready; what you wrote is kept");

	adw_toast_set_button_label(toast, "Use the caption");
	adw_toast_set_timeout(toast, 15);
	g_object_set_data_full(G_OBJECT(toast), "lattice-caption", g_strdup(caption), g_free);
	g_signal_connect_data(toast, "button-clicked", G_CALLBACK(on_caption_taken), lattice_gtk_target_copy(d->target),
	                      target_free_closure, 0);
	adw_toast_overlay_add_toast(d->self->toasts, toast);
}

static void
on_described(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Describe *d = data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) answer = lattice_ai_run_finish(LATTICE_AI(source), result, &error);
	LatticeGtkChat *chat = lattice_gtk_target_get_pane(d->target);

	if (d->self->window == NULL || d->self->closing)
	{
		describe_free(d);
		return;
	}
	if (answer == NULL && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_DESCRIBE_IMAGE);
		g_autoptr(LatticeAiConfirmation) c = NULL;

		lattice_ai_request_set_room_id(request, d->room_id);
		c = lattice_ai_get_pending_confirmation(LATTICE_AI(source), request);
		if (c != NULL)
		{
			lattice_gtk_ai_confirm_change(d->self, GTK_WIDGET(d->self->window), c, on_describe_agreed, d);
			return;
		}
	}
	if (answer == NULL)
		lattice_gtk_toast(d->self, error->message);
	else if (chat != NULL && g_ptr_array_find_with_equal_func(chat->attachments, d->path, g_str_equal, NULL))
	{
		/* what was written while the model worked is the user's */
		g_autofree gchar *now = lattice_gtk_composer_get_text(chat);

		if (strcmp(now, d->before) == 0)
		{
			lattice_gtk_composer_set_text(chat, lattice_ai_result_get_text(answer));
			lattice_gtk_composer_focus(chat);
			lattice_gtk_toast(d->self, "Caption suggested: edit it before sending");
		}
		else
			offer_caption(d, lattice_ai_result_get_text(answer));
	}
	describe_free(d);
}

static void
describe_run(
	Describe *d
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_DESCRIBE_IMAGE);

	lattice_ai_request_set_room_id(request, d->room_id);
	lattice_ai_request_set_image(request, d->bytes, d->mimetype);
	lattice_gtk_toast(d->self, "Asking for a caption\xe2\x80\xa6");
	lattice_ai_run_async(lattice_app_get_ai(d->self->app), request, NULL, on_described, d);
}

static void
on_image_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Describe *d = data;
	g_autoptr(GError) error = NULL;
	gchar *contents = NULL;
	gsize length = 0;

	if (!g_file_load_contents_finish(G_FILE(source), result, &contents, &length, NULL, &error))
	{
		lattice_gtk_toast(d->self, error->message);
		describe_free(d);
		return;
	}
	d->bytes = g_bytes_new_take(contents, length);
	describe_run(d);
}

/**
 * lattice_gtk_ai_describe_attachment:
 * @chat: the pane whose composer holds the image
 * @path: the image
 *
 * Suggests the image's caption (alt text) with AI, into the composer.
 */
void
lattice_gtk_ai_describe_attachment(
	LatticeGtkChat *chat,
	const gchar    *path
){
	Describe *d;
	g_autoptr(GFile) file = g_file_new_for_path(path);
	g_autofree gchar *type = g_content_type_guess(path, NULL, 0, NULL);

	if (chat->controller == NULL || chat->backend->app == NULL)
		return;
	d = g_new0(Describe, 1);
	d->self = chat->backend;
	d->target = lattice_gtk_target_new(chat);
	d->path = g_strdup(path);
	d->before = lattice_gtk_composer_get_text(chat);
	d->room_id = g_strdup(chat->room_id);
	d->mimetype = type != NULL ? g_content_type_get_mime_type(type) : g_strdup("image/png");
	g_file_load_contents_async(file, NULL, on_image_read, d);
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
	g_signal_connect(self->commands, "ai-started", G_CALLBACK(on_ai_started), self);
	g_signal_connect(self->commands, "ai-delta", G_CALLBACK(on_ai_delta), self);
	g_signal_connect(self->commands, "ai-failed", G_CALLBACK(on_ai_failed), self);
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
/* counts the streamed pieces gui-smoke sees */
static void
on_smoke_delta(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         data
){
	(void)commands;
	(void)text;
	(*(guint *)data)++;
}

static guint smoke_pieces;

/* the window as a PNG at @path (the docs' picture of the AI pane) */
static void
save_window(
	LatticeGtkBackend *self,
	const gchar       *path
){
	GdkPaintable *paintable = gtk_widget_paintable_new(GTK_WIDGET(self->window));
	GtkSnapshot *snapshot = gtk_snapshot_new();
	gint w = gtk_widget_get_width(GTK_WIDGET(self->window));
	gint h = gtk_widget_get_height(GTK_WIDGET(self->window));
	g_autoptr(GskRenderNode) node = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	GskRenderer *renderer = gtk_native_get_renderer(GTK_NATIVE(self->window));

	gdk_paintable_snapshot(paintable, snapshot, w, h);
	node = gtk_snapshot_free_to_node(snapshot);
	g_object_unref(paintable);
	if (node == NULL || renderer == NULL)
		return;
	texture = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, w, h));
	if (!gdk_texture_save_to_png(texture, path))
		g_printerr("lattice: could not write %s\n", path);
}

/* the first button labelled @label under @widget, or NULL */
static GtkWidget *
find_button(
	GtkWidget   *widget,
	const gchar *label
){
	GtkWidget *child;

	if (GTK_IS_BUTTON(widget) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), label) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_button(child, label);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/* gui-smoke, last: the suggested caption is in the composer; then quit */
static gboolean
smoke_describe_report(
	gpointer data
){
	LatticeGtkBackend *self = data;
	g_autofree gchar *text = self->chat != NULL ? lattice_gtk_composer_get_text(self->chat) : NULL;

	g_print("gui-smoke: AI caption \"%s\"\n", text != NULL ? text : "");
	g_application_quit(G_APPLICATION(self->adw_app));
	return G_SOURCE_REMOVE;
}

/* gui-smoke: the lone image's chip offers Describe; it is clicked */
static gboolean
smoke_describe_click(
	gpointer data
){
	LatticeGtkBackend *self = data;
	GtkWidget *describe = self->chat != NULL ? find_button(self->chat->chips, "Describe") : NULL;

	g_print("gui-smoke: AI describe offered: %s\n", describe != NULL ? "yes" : "no");
	if (describe != NULL)
		g_signal_emit_by_name(describe, "clicked");
	g_timeout_add(1500, smoke_describe_report, self);
	return G_SOURCE_REMOVE;
}

/* gui-smoke: an image attached in an unencrypted room */
static void
smoke_describe_start(
	LatticeGtkBackend *self
){
	/* a 1x1 PNG */
	static const guchar png[] = {
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
		0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
		0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0,
		0x1f, 0x00, 0x05, 0x00, 0x01, 0xff, 0x89, 0x99, 0x3d, 0x1d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
		0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
	};
	g_autofree gchar *path = g_build_filename(g_get_home_dir(), "smoke-image.png", NULL);

	if (!g_file_set_contents(path, (const gchar *)png, sizeof(png), NULL) ||
	    !lattice_gtk_sidebar_select_room(self, "!releases:lattice.demo") || self->chat == NULL)
	{
		g_print("gui-smoke: AI describe offered: no (no room)\n");
		g_application_quit(G_APPLICATION(self->adw_app));
		return;
	}
	lattice_gtk_composer_set_text(self->chat, "");
	lattice_gtk_composer_attach_path(self->chat, path);
	g_timeout_add(800, smoke_describe_click, self);
}

/* the AdwComboRow of option @key under @widget, or NULL */
static GtkWidget *
find_option_row(
	GtkWidget   *widget,
	const gchar *key
){
	GtkWidget *child;
	const LatticeConfigOption *opt = g_object_get_data(G_OBJECT(widget), "lattice-option");

	if (ADW_IS_COMBO_ROW(widget) && opt != NULL && g_strcmp0(opt->key, key) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_option_row(child, key);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/* gui-smoke: what an AI drop-down offers, once the provider answered */
static void
smoke_print_row(
	GtkWidget   *prefs,
	const gchar *key
){
	/* an AdwDialog never shown has no widget children of its own: its child is the root */
	GtkWidget *root = ADW_IS_DIALOG(prefs) && adw_dialog_get_child(ADW_DIALOG(prefs)) != NULL
	                  ? adw_dialog_get_child(ADW_DIALOG(prefs)) : prefs;
	GtkWidget *row = find_option_row(root, key);
	GListModel *model = row != NULL ? adw_combo_row_get_model(ADW_COMBO_ROW(row)) : NULL;
	g_autoptr(GString) items = g_string_new(NULL);
	guint i;

	for (i = 0; model != NULL && i < g_list_model_get_n_items(model); i++)
		g_string_append_printf(items, "%s%s", i > 0 ? ", " : "",
		                       gtk_string_list_get_string(GTK_STRING_LIST(model), i));
	g_print("gui-smoke: AI drop-down %s: %u (%s)\n", key, model != NULL ? g_list_model_get_n_items(model) : 0,
	        items->str);
}

static gboolean
smoke_prefs_report(
	gpointer data
){
	GtkWidget *prefs = data;

	smoke_print_row(prefs, "ai.unencrypted.provider");
	smoke_print_row(prefs, "ai.unencrypted.model");
	smoke_print_row(prefs, "ai.unencrypted.effort");
	g_object_unref(prefs);
	return G_SOURCE_REMOVE;
}

/* gui-smoke: what the pane shows a moment after the request, then quit */
static gboolean
smoke_pane_report(
	gpointer data
){
	LatticeGtkBackend *self = data;
	AiPane *pane = self->ai_pane;

	g_print("gui-smoke: AI pane %s, %u piece(s) streamed, answer \"%s\", %s\n",
	        lattice_gtk_threads_page_showing(self, "ai") ? "shown" : "hidden", smoke_pieces,
	        pane != NULL ? gtk_label_get_text(GTK_LABEL(pane->answer)) : "?",
	        pane != NULL && pane->running ? "running" : "done");
	if (g_getenv("LATTICE_SCREENSHOT_AI_PANE") != NULL)
		save_window(self, g_getenv("LATTICE_SCREENSHOT_AI_PANE"));
	smoke_describe_start(self);
	return G_SOURCE_REMOVE;
}

gboolean
lattice_gtk_ai_smoke(
	LatticeGtkBackend *self
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autoptr(LatticeAiConfirmation) c = NULL;
	AdwDialog *prefs;
	gint answered = -1;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	/* the dialog's size (it is never shown here); its drop-downs fill meanwhile */
	prefs = lattice_gtk_prefs_new(self, "ai");
	g_print("gui-smoke: preferences %d x %d\n", adw_dialog_get_content_width(prefs),
	        adw_dialog_get_content_height(prefs));
	g_object_ref_sink(prefs);
	/* smoke only: wait (at most 3 s) for the provider list to arrive */
	{
		GtkWidget *root = adw_dialog_get_child(prefs) != NULL ? adw_dialog_get_child(prefs) : GTK_WIDGET(prefs);
		GtkWidget *row = find_option_row(root, "ai.unencrypted.provider");
		gint64 until = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;

		while (row != NULL && g_list_model_get_n_items(adw_combo_row_get_model(ADW_COMBO_ROW(row))) < 2 &&
		       g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
		/* and a moment for the model list (a local server) */
		until = g_get_monotonic_time() + G_USEC_PER_SEC / 2;
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
	}
	smoke_prefs_report(prefs);

	/* encrypted rooms, a remote model: two steps */
	lattice_config_set_boolean(config, "ai.enabled", TRUE, NULL);
	lattice_config_set_string(config, "ai.encrypted.provider", "claude", NULL);
	c = lattice_ai_confirmation_for_change(config, "ai.features.summarize.encrypted", "true");
	if (c == NULL)
	{
		g_print("gui-smoke: AI confirmation: none\n");
		return FALSE;
	}
	lattice_gtk_ai_confirm_change(self, GTK_WIDGET(self->window), c, on_smoke_answered, &answered);
	if (last_change_dialog != NULL)
		first = g_strdup(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(last_change_dialog)));
	/* answering by signal does not close the dialog as a click does: close it */
	if (last_change_dialog != NULL)
	{
		AdwDialog *step1 = last_change_dialog;

		g_signal_emit_by_name(step1, "response", "accept");
		/* closing would answer again with the close response: not this handler */
		g_signal_handlers_disconnect_matched(step1, G_SIGNAL_MATCH_FUNC, 0, 0, NULL, (gpointer)on_change_response, NULL);
		adw_dialog_force_close(step1);
	}
	if (last_change_dialog != NULL)
		second = g_strdup(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(last_change_dialog)));
	if (last_change_dialog != NULL)
	{
		AdwDialog *step2 = last_change_dialog;

		g_signal_emit_by_name(step2, "response", "cancel");
		/* closing would answer again with the close response: not this handler */
		g_signal_handlers_disconnect_matched(step2, G_SIGNAL_MATCH_FUNC, 0, 0, NULL, (gpointer)on_change_response, NULL);
		adw_dialog_force_close(step2);
	}
	g_print("gui-smoke: AI confirmation steps: %u (\"%s\", then \"%s\"), declined: %s, switch %s\n",
	        lattice_ai_confirmation_get_n_steps(c), first != NULL ? first : "?", second != NULL ? second : "?",
	        answered == 0 ? "yes" : "no",
	        lattice_config_get_boolean(config, "ai.features.summarize.encrypted") ? "on" : "off");

	/* with the echo backend (LATTICE_AI_SMOKE_ECHO=1): a summary in the
	 * side pane, streamed, from an unencrypted room's message */
	if (g_strcmp0(g_getenv("LATTICE_AI_SMOKE_ECHO"), "1") == 0 && self->commands != NULL)
	{
		g_autoptr(LatticeQueryResult) rows = lattice_query_engine_run_sync(
			lattice_app_get_query_engine(self->app),
			"messages | filter room_id == \"!releases:lattice.demo\" | sort ts DESC | limit 1 | fields event_id",
			NULL, NULL);
		g_autofree gchar *line = NULL;

		lattice_config_set_string(config, "ai.encrypted.provider", "ollama", NULL);
		if (rows == NULL || lattice_query_result_get_n_rows(rows) == 0)
			return FALSE;
		g_signal_connect(self->commands, "ai-delta", G_CALLBACK(on_smoke_delta), &smoke_pieces);
		line = g_strdup_printf("ai-summarize %s", lattice_query_result_get_cell(rows, 0, 0));
		lattice_commands_set_room_id(self->commands, "!releases:lattice.demo");
		lattice_commands_run(self->commands, line);
		g_timeout_add(3000, smoke_pane_report, self);
		return TRUE;
	}
	return FALSE;
}
