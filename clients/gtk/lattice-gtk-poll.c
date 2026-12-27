/* lattice-gtk-poll.c - polls, locations and live locations in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only; every decision is liblattice's:
 *
 *   - the poll card of a POLL row: the question, one button per answer
 *     (lattice_poll_dup_answer_label(): counts and percentages only while
 *     the library says results are visible), a bar per answer, the
 *     library's summary line, and "End poll" when lattice_poll_get_can_end();
 *     a click votes through lattice_chat_controller_vote_poll(), which
 *     decides what the click means (replace or toggle);
 *   - the location card of a LOCATION row: description, coordinates,
 *     "Open map" (the https OpenStreetMap link, opened only on click: no
 *     map is ever fetched by lattice) and "Copy geo: link";
 *   - the live-location bar above the transcript: the room's running
 *     shares (lattice_app_get_live_locations()), with "Stop" for our own;
 *   - the "New poll" and "Share location" dialogs (the composer's buttons),
 *     which hand their input to the controller as typed.  "Use my
 *     location" appears only when the XDG location portal answers; it is
 *     never required.
 *
 * Every string from the network reaches a GtkLabel as plain text.
 */

#include "lattice-gtk-private.h"
#include "../lattice-locate-client.h"

#include <string.h>

/* How often the live bar refreshes "updated N min ago". */
#define LIVE_REFRESH_S (30)

static GtkWidget *
plain_label(
	const gchar *text,
	const gchar *css_class
){
	GtkWidget *label;

	label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	if (css_class != NULL)
		gtk_widget_add_css_class(label, css_class);
	return label;
}

static GtkWindow *
window_of(
	LatticeGtkChat *chat
){
	return GTK_WINDOW(chat->backend->window);
}

/* Opens @uri (https or geo:) in the desktop's handler, on the user's click only. */
static void
open_uri(
	LatticeGtkChat *chat,
	const gchar    *uri
){
	g_autoptr(GtkUriLauncher) launcher = NULL;

	launcher = gtk_uri_launcher_new(uri);
	gtk_uri_launcher_launch(launcher, window_of(chat), NULL, NULL, NULL);
}

/* ── the poll card ───────────────────────────────────────────────────── */

static void
on_answer_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;
	const gchar *poll_id;
	const gchar *answer_id;

	chat = user_data;
	poll_id = g_object_get_data(G_OBJECT(button), "lattice-poll");
	answer_id = g_object_get_data(G_OBJECT(button), "lattice-answer");
	if (chat->controller == NULL)
		return;
	if (!lattice_chat_controller_vote_poll(chat->controller, poll_id, answer_id, &error))
		lattice_gtk_toast(chat->backend, error->message);
}

static void
on_end_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkTarget *target = g_object_get_data(G_OBJECT(dialog), "lattice-target");
	g_autoptr(GError) error = NULL;
	const gchar *poll_id;

	(void)user_data;
	if (g_strcmp0(response, "end") != 0 || !lattice_gtk_target_check(target))
		return;
	poll_id = g_object_get_data(G_OBJECT(dialog), "lattice-poll");
	if (!lattice_chat_controller_end_poll(target->controller, poll_id, &error))
		lattice_gtk_target_toast(target, error->message);
}

static void
on_end_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	AdwDialog *dialog;

	chat = user_data;
	dialog = adw_alert_dialog_new("End this poll?", "Nobody can vote after it ends; everyone sees the final results.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "end", "End poll", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "end", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-poll",
	                       g_strdup(g_object_get_data(G_OBJECT(button), "lattice-poll")), g_free);
	/* the pane may close, or show another room, before the answer */
	g_object_set_data_full(G_OBJECT(dialog), "lattice-target", lattice_gtk_target_new(chat),
	                       (GDestroyNotify)lattice_gtk_target_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_end_response), NULL);
	adw_dialog_present(dialog, chat->backend->window);
}

/* One answer: a button with the selection mark, the label and a bar. */
static GtkWidget *
answer_button(
	LatticeGtkChat    *chat,
	LatticePoll       *poll,
	LatticePollAnswer *answer
){
	GtkWidget *button;
	GtkWidget *box;
	GtkWidget *line;
	GtkWidget *mark;
	g_autofree gchar *label = NULL;
	gboolean multi;

	multi = lattice_poll_get_max_selections(poll) > 1;
	label = lattice_poll_dup_answer_label(poll, answer);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
	line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	if (lattice_poll_answer_get_selected(answer))
		mark = gtk_image_new_from_icon_name(multi ? "checkbox-checked-symbolic" : "radio-checked-symbolic");
	else
		mark = gtk_image_new_from_icon_name(multi ? "checkbox-symbolic" : "radio-symbolic");
	gtk_box_append(GTK_BOX(line), mark);
	{
		GtkWidget *text = plain_label(label, NULL);

		gtk_widget_set_hexpand(text, TRUE);
		gtk_box_append(GTK_BOX(line), text);
	}
	if (lattice_poll_answer_get_winning(answer))
		gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name("starred-symbolic"));
	gtk_box_append(GTK_BOX(box), line);
	if (lattice_poll_get_results_visible(poll))
	{
		GtkWidget *bar = gtk_progress_bar_new();

		gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), lattice_poll_answer_get_percent(answer) / 100.0);
		gtk_box_append(GTK_BOX(box), bar);
	}

	button = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(button), box);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "lattice-poll-answer");
	if (lattice_poll_answer_get_selected(answer))
		gtk_widget_add_css_class(button, "selected");
	if (lattice_poll_answer_get_winning(answer))
		gtk_widget_add_css_class(button, "winning");
	gtk_widget_set_sensitive(button, lattice_poll_can_vote(poll));
	g_object_set_data_full(G_OBJECT(button), "lattice-poll", g_strdup(lattice_poll_get_event_id(poll)), g_free);
	g_object_set_data_full(G_OBJECT(button), "lattice-answer", g_strdup(lattice_poll_answer_get_id(answer)), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_answer_clicked), chat);
	return button;
}

/*
 * lattice_gtk_poll_card:
 *
 * A POLL row's content.  Without a LatticePoll yet (its tally is still
 * loading) the question shows alone.  The row is rebuilt whenever the poll
 * changes: the timeline model re-announces it.
 */
GtkWidget *
lattice_gtk_poll_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *card;
	GtkWidget *head;
	LatticePoll *poll;
	GListModel *answers;
	g_autofree gchar *summary = NULL;
	guint i;

	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "lattice-poll-card");
	head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(head), gtk_image_new_from_icon_name("view-list-bullet-symbolic"));
	poll = lattice_timeline_item_get_poll(item);
	{
		GtkWidget *q = plain_label(poll != NULL ? lattice_poll_get_question(poll)
		                                        : lattice_timeline_item_get_body(item),
		                           "lattice-poll-question");

		gtk_widget_set_hexpand(q, TRUE);
		gtk_box_append(GTK_BOX(head), q);
	}
	gtk_box_append(GTK_BOX(card), head);
	if (poll == NULL)
	{
		gtk_box_append(GTK_BOX(card), plain_label("Loading the poll\xe2\x80\xa6", "lattice-meta"));
		return card;
	}

	answers = lattice_poll_get_answers(poll);
	for (i = 0; i < g_list_model_get_n_items(answers); i++)
	{
		g_autoptr(LatticePollAnswer) answer = g_list_model_get_item(answers, i);

		gtk_box_append(GTK_BOX(card), answer_button(chat, poll, answer));
	}
	summary = lattice_poll_dup_summary(poll);
	{
		GtkWidget *foot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *line = plain_label(summary, "lattice-meta");

		gtk_widget_set_hexpand(line, TRUE);
		gtk_box_append(GTK_BOX(foot), line);
		if (lattice_poll_get_can_end(poll))
		{
			GtkWidget *end = gtk_button_new_with_label("End poll");

			gtk_widget_add_css_class(end, "flat");
			gtk_widget_add_css_class(end, "small");
			g_object_set_data_full(G_OBJECT(end), "lattice-poll", g_strdup(lattice_poll_get_event_id(poll)), g_free);
			g_signal_connect(end, "clicked", G_CALLBACK(on_end_clicked), chat);
			gtk_box_append(GTK_BOX(foot), end);
		}
		gtk_box_append(GTK_BOX(card), foot);
	}
	return card;
}

/* ── the location card ───────────────────────────────────────────────── */

static void
on_open_map(
	GtkButton *button,
	gpointer   user_data
){
	open_uri(user_data, g_object_get_data(G_OBJECT(button), "lattice-uri"));
}

static void
on_copy_geo(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)),
	                       g_object_get_data(G_OBJECT(button), "lattice-uri"));
	lattice_gtk_toast(chat->backend, "Location link copied");
}

/* "Open map" and "Copy geo: link" for @location. */
static GtkWidget *
location_buttons(
	LatticeGtkChat  *chat,
	LatticeLocation *location
){
	GtkWidget *row;
	GtkWidget *map;
	GtkWidget *copy;

	row = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(row), 6);
	map = gtk_button_new_with_label("Open map");
	gtk_widget_add_css_class(map, "small");
	gtk_widget_set_tooltip_text(map, "Opens OpenStreetMap in your browser");
	g_object_set_data_full(G_OBJECT(map), "lattice-uri", lattice_location_dup_map_url(location), g_free);
	g_signal_connect(map, "clicked", G_CALLBACK(on_open_map), chat);
	adw_wrap_box_append(ADW_WRAP_BOX(row), map);
	copy = gtk_button_new_with_label("Copy geo: link");
	gtk_widget_add_css_class(copy, "flat");
	gtk_widget_add_css_class(copy, "small");
	g_object_set_data_full(G_OBJECT(copy), "lattice-uri", lattice_location_dup_geo_uri(location), g_free);
	g_signal_connect(copy, "clicked", G_CALLBACK(on_copy_geo), chat);
	adw_wrap_box_append(ADW_WRAP_BOX(row), copy);
	return row;
}

/*
 * lattice_gtk_location_card:
 *
 * A LOCATION row's content: no tiles, the coordinates as text and the
 * links.  A row whose geo: URI did not validate shows its body only.
 */
GtkWidget *
lattice_gtk_location_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeLocation *location;
	GtkWidget *card;
	GtkWidget *head;
	GtkWidget *text;
	g_autofree gchar *coords = NULL;

	location = lattice_timeline_item_get_location(item);
	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "lattice-location-card");
	head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_box_append(GTK_BOX(head), gtk_image_new_from_icon_name("mark-location-symbolic"));
	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_box_append(GTK_BOX(text), plain_label(location != NULL && lattice_location_get_description(location) != NULL
	                                          ? lattice_location_get_description(location)
	                                          : (location != NULL ? "Location" : lattice_timeline_item_get_body(item)),
	                                          "lattice-location-title"));
	if (location != NULL)
	{
		GtkWidget *line;

		coords = lattice_location_format_coordinates(location);
		line = plain_label(coords, "lattice-meta");
		gtk_label_set_selectable(GTK_LABEL(line), TRUE);
		gtk_box_append(GTK_BOX(text), line);
	}
	else
		gtk_box_append(GTK_BOX(text), plain_label("This location could not be read", "lattice-meta"));
	gtk_box_append(GTK_BOX(head), text);
	gtk_box_append(GTK_BOX(card), head);
	if (location != NULL)
		gtk_box_append(GTK_BOX(card), location_buttons(chat, location));
	return card;
}

/* ── the live-location bar ───────────────────────────────────────────── */

typedef struct
{
	LatticeGtkChat *chat;
	GtkWidget      *bar;      /* weak (the bar owns this struct) */
	GListModel     *shares;   /* ref, or NULL */
	gulong          items_id;
	GPtrArray      *watched;  /* LatticeLiveLocation refs with a notify handler */
	guint           tick_id;
} LiveBar;

static void live_bar_rebuild(LiveBar *live);

static void
on_share_moved(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	live_bar_rebuild(user_data);
}

static void
live_bar_unwatch(
	LiveBar *live
){
	guint i;

	for (i = 0; i < live->watched->len; i++)
		g_signal_handlers_disconnect_by_func(live->watched->pdata[i], on_share_moved, live);
	g_ptr_array_set_size(live->watched, 0);
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;

	(void)button;
	chat = user_data;
	if (chat->controller != NULL && !lattice_chat_controller_stop_live_location(chat->controller, &error))
		lattice_gtk_toast(chat->backend, error->message);
}

static void
live_bar_rebuild(
	LiveBar *live
){
	GtkWidget *child;
	gint64 now;
	guint i;
	guint n;
	guint shown;

	live_bar_unwatch(live);
	while ((child = gtk_widget_get_first_child(live->bar)) != NULL)
		gtk_box_remove(GTK_BOX(live->bar), child);
	now = g_get_real_time() / 1000;
	n = (live->shares != NULL) ? g_list_model_get_n_items(live->shares) : 0;
	shown = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeLiveLocation) share = g_list_model_get_item(live->shares, i);
		g_autofree gchar *line = NULL;
		GtkWidget *row;
		GtkWidget *text;

		g_ptr_array_add(live->watched, g_object_ref(share));
		g_signal_connect(share, "notify::location", G_CALLBACK(on_share_moved), live);
		if (!lattice_live_location_is_live_at(share, now))
			continue;
		row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name("mark-location-symbolic"));
		line = lattice_live_location_describe(share, now);
		text = plain_label(line, NULL);
		gtk_widget_set_hexpand(text, TRUE);
		gtk_label_set_wrap(GTK_LABEL(text), FALSE);
		gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
		gtk_box_append(GTK_BOX(row), text);
		if (lattice_live_location_get_location(share) != NULL)
		{
			GtkWidget *map = gtk_button_new_with_label("Open map");

			gtk_widget_add_css_class(map, "flat");
			gtk_widget_add_css_class(map, "small");
			g_object_set_data_full(G_OBJECT(map), "lattice-uri",
			                       lattice_location_dup_map_url(lattice_live_location_get_location(share)), g_free);
			g_signal_connect(map, "clicked", G_CALLBACK(on_open_map), live->chat);
			gtk_box_append(GTK_BOX(row), map);
		}
		if (lattice_live_location_get_own(share))
		{
			GtkWidget *stop = gtk_button_new_with_label("Stop sharing");

			gtk_widget_add_css_class(stop, "destructive-action");
			gtk_widget_add_css_class(stop, "small");
			g_signal_connect(stop, "clicked", G_CALLBACK(on_stop_clicked), live->chat);
			gtk_box_append(GTK_BOX(row), stop);
		}
		gtk_box_append(GTK_BOX(live->bar), row);
		shown++;
	}
	gtk_widget_set_visible(live->bar, shown > 0);
}

static void
on_shares_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	live_bar_rebuild(user_data);
}

static gboolean
on_live_tick(
	gpointer user_data
){
	live_bar_rebuild(user_data);
	return G_SOURCE_CONTINUE;
}

static void
live_bar_free(
	gpointer data
){
	LiveBar *live;

	live = data;
	live_bar_unwatch(live);
	g_ptr_array_unref(live->watched);
	if (live->shares != NULL)
	{
		g_clear_signal_handler(&live->items_id, live->shares);
		g_object_unref(live->shares);
	}
	if (live->tick_id != 0)
		g_source_remove(live->tick_id);
	g_free(live);
}

/*
 * lattice_gtk_live_bar_new:
 *
 * The bar of running live-location shares above the transcript (hidden
 * while there are none).
 */
GtkWidget *
lattice_gtk_live_bar_new(
	LatticeGtkChat *chat
){
	LiveBar *live;

	live = g_new0(LiveBar, 1);
	live->chat = chat;
	live->bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	live->watched = g_ptr_array_new_with_free_func(g_object_unref);
	gtk_widget_add_css_class(live->bar, "lattice-live-bar");
	gtk_widget_set_visible(live->bar, FALSE);
	g_object_set_data_full(G_OBJECT(live->bar), "lattice-live-bar", live, live_bar_free);
	return live->bar;
}

/*
 * lattice_gtk_live_bar_bind:
 *
 * Follows @room_id's shares (NULL: none).  Thread panes show no bar.
 */
void
lattice_gtk_live_bar_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
){
	LiveBar *live;
	GListModel *shares;

	if (chat->live_bar == NULL)
		return;
	live = g_object_get_data(G_OBJECT(chat->live_bar), "lattice-live-bar");
	if (live->shares != NULL)
	{
		g_clear_signal_handler(&live->items_id, live->shares);
		g_clear_object(&live->shares);
	}
	if (live->tick_id != 0)
	{
		g_source_remove(live->tick_id);
		live->tick_id = 0;
	}
	shares = (room_id != NULL && chat->thread_root == NULL)
	         ? lattice_app_get_live_locations(chat->backend->app, room_id) : NULL;
	if (shares != NULL)
	{
		live->shares = g_object_ref(shares);
		live->items_id = g_signal_connect(shares, "items-changed", G_CALLBACK(on_shares_changed), live);
		live->tick_id = g_timeout_add_seconds(LIVE_REFRESH_S, on_live_tick, live);
	}
	live_bar_rebuild(live);
}

/* ── the "New poll" dialog ───────────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget *target;      /* the room the poll is for */
	AdwDialog        *dialog;
	GtkWidget        *question;
	GtkWidget        *answers_group;
	GPtrArray        *answers;     /* AdwEntryRow (owned by the group) */
	GtkWidget        *add_button;
	GtkWidget        *hidden;
	GtkWidget        *max;
} PollDialog;

static void
poll_dialog_free(
	gpointer data
){
	PollDialog *pd;

	pd = data;
	lattice_gtk_target_free(pd->target);
	g_ptr_array_unref(pd->answers);
	g_free(pd);
}

static void
add_answer_row(
	PollDialog *pd
){
	GtkWidget *row;
	g_autofree gchar *title = NULL;

	if (pd->answers->len >= LATTICE_POLL_MAX_ANSWERS)
		return;
	title = g_strdup_printf("Answer %u", pd->answers->len + 1);
	row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(pd->answers_group), row);
	g_ptr_array_add(pd->answers, row);
	gtk_widget_set_sensitive(pd->add_button, pd->answers->len < LATTICE_POLL_MAX_ANSWERS);
	adw_spin_row_set_range(ADW_SPIN_ROW(pd->max), 1, MAX(pd->answers->len, 1));
}

static void
on_add_answer(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	add_answer_row(user_data);
}

static void on_poll_create(GtkButton *button, gpointer user_data);

/* "Send anyway": the poll as the dialog (@data) has it, unless it was closed. */
static void
poll_create_again(
	gpointer data
){
	if (gtk_widget_get_parent(GTK_WIDGET(data)) != NULL)
		on_poll_create(NULL, g_object_get_data(G_OBJECT(data), "lattice-poll-dialog"));
}

static void
on_poll_create(
	GtkButton *button,
	gpointer   user_data
){
	PollDialog *pd;
	g_autoptr(GPtrArray) texts = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	(void)button;
	pd = user_data;
	texts = g_ptr_array_new();
	for (i = 0; i < pd->answers->len; i++)
	{
		const gchar *text = gtk_editable_get_text(GTK_EDITABLE(pd->answers->pdata[i]));

		/* empty extra rows are left out; the library judges the rest */
		if (text != NULL && *text != '\0')
			g_ptr_array_add(texts, (gpointer)text);
	}
	g_ptr_array_add(texts, NULL);
	if (!lattice_gtk_target_check(pd->target))
		return;
	if (!lattice_chat_controller_send_poll(pd->target->controller, gtk_editable_get_text(GTK_EDITABLE(pd->question)),
	                                       (const gchar * const *)texts->pdata,
	                                       adw_switch_row_get_active(ADW_SWITCH_ROW(pd->hidden))
	                                       ? LATTICE_POLL_KIND_UNDISCLOSED : LATTICE_POLL_KIND_DISCLOSED,
	                                       (guint)adw_spin_row_get_value(ADW_SPIN_ROW(pd->max)), &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			lattice_gtk_unverified_ask(pd->target, error->message, poll_create_again, g_object_ref(pd->dialog),
			                           g_object_unref);
			return;
		}
		lattice_gtk_target_toast(pd->target, error->message);
		return;
	}
	adw_dialog_close(pd->dialog);
}

/*
 * lattice_gtk_poll_dialog:
 *
 * "New poll": a question, two to twenty answers, whether results stay
 * hidden until the poll ends, and how many answers a vote may name.
 */
void
lattice_gtk_poll_dialog(
	LatticeGtkChat *chat
){
	PollDialog *pd;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *cancel;
	GtkWidget *create;
	GtkWidget *page;
	GtkWidget *group;
	guint i;

	if (chat->controller == NULL)
		return;
	pd = g_new0(PollDialog, 1);
	pd->target = lattice_gtk_target_new(chat);
	pd->answers = g_ptr_array_new();
	pd->dialog = adw_dialog_new();
	adw_dialog_set_title(pd->dialog, "New poll");
	adw_dialog_set_content_width(pd->dialog, 440);
	adw_dialog_set_content_height(pd->dialog, 560);
	g_object_set_data_full(G_OBJECT(pd->dialog), "lattice-poll-dialog", pd, poll_dialog_free);

	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	cancel = gtk_button_new_with_label("Cancel");
	g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(adw_dialog_close), pd->dialog);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), cancel);
	create = gtk_button_new_with_label("Create");
	gtk_widget_add_css_class(create, "suggested-action");
	g_signal_connect(create, "clicked", G_CALLBACK(on_poll_create), pd);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), create);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

	page = adw_preferences_page_new();
	group = adw_preferences_group_new();
	pd->question = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(pd->question), "Question");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), pd->question);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	pd->answers_group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(pd->answers_group), "Answers");
	pd->add_button = gtk_button_new_from_icon_name("list-add-symbolic");
	gtk_widget_add_css_class(pd->add_button, "flat");
	gtk_widget_set_tooltip_text(pd->add_button, "Add an answer");
	g_signal_connect(pd->add_button, "clicked", G_CALLBACK(on_add_answer), pd);
	adw_preferences_group_set_header_suffix(ADW_PREFERENCES_GROUP(pd->answers_group), pd->add_button);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(pd->answers_group));

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Options");
	pd->hidden = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(pd->hidden), "Hide results until the poll ends");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), pd->hidden);
	pd->max = adw_spin_row_new_with_range(1, 2, 1);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(pd->max), "Answers per vote");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), pd->max);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	for (i = 0; i < LATTICE_POLL_MIN_ANSWERS; i++)
		add_answer_row(pd);

	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), page);
	adw_dialog_set_child(pd->dialog, view);
	adw_dialog_present(pd->dialog, chat->backend->window);
	gtk_widget_grab_focus(pd->question);
}

/* ── the "Share location" dialog ─────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget *target;      /* the room the location is for */
	AdwDialog        *dialog;
	GtkWidget        *coords;
	GtkWidget        *description;
	GtkWidget        *live;
	GtkWidget        *minutes;
	GtkWidget        *locate;
	LatticeLocator   *locator;     /* the desktop's location portal */
} ShareDialog;

static void
share_dialog_free(
	gpointer data
){
	ShareDialog *sd;

	sd = data;
	lattice_locator_free(sd->locator);
	lattice_gtk_target_free(sd->target);
	g_free(sd);
}

/* There is a location portal: "Use my location" can be offered. */
static void
on_locator_ready(
	gpointer user_data
){
	gtk_widget_set_visible(((ShareDialog *)user_data)->locate, TRUE);
}

static void
on_located(
	const gchar *coordinates,
	gpointer     user_data
){
	ShareDialog *sd;

	sd = user_data;
	gtk_widget_set_sensitive(sd->locate, TRUE);
	if (coordinates != NULL)
		gtk_editable_set_text(GTK_EDITABLE(sd->coords), coordinates);
	else
		lattice_gtk_target_toast(sd->target, "Your location is not available; enter coordinates instead");
}

/* "Use my location": the portal, street accuracy, one position. */
static void
on_locate_clicked(
	GtkButton *button,
	gpointer   user_data
){
	ShareDialog *sd;

	(void)button;
	sd = user_data;
	if (!lattice_locator_can_ask(sd->locator))
		return;
	gtk_widget_set_sensitive(sd->locate, FALSE);
	lattice_locator_ask(sd->locator);
}

static void on_share_send(GtkButton *button, gpointer user_data);

/* "Send anyway": the place as the dialog (@data) has it, unless it was closed. */
static void
share_send_again(
	gpointer data
){
	if (gtk_widget_get_parent(GTK_WIDGET(data)) != NULL)
		on_share_send(NULL, g_object_get_data(G_OBJECT(data), "lattice-share-dialog"));
}

static void
on_share_send(
	GtkButton *button,
	gpointer   user_data
){
	ShareDialog *sd;
	g_autoptr(LatticeLocation) location = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *description;
	gboolean ok;

	(void)button;
	sd = user_data;
	description = gtk_editable_get_text(GTK_EDITABLE(sd->description));
	if (description != NULL && *description == '\0')
		description = NULL;
	if (!lattice_gtk_target_check(sd->target))
		return;
	if (adw_switch_row_get_active(ADW_SWITCH_ROW(sd->live)))
	{
		const gchar *coords = gtk_editable_get_text(GTK_EDITABLE(sd->coords));

		/* a live share may start without a first position */
		if (coords != NULL && *coords != '\0')
		{
			location = lattice_location_parse_coordinates(coords, NULL, &error);
			if (location == NULL)
			{
				lattice_gtk_target_toast(sd->target, error->message);
				return;
			}
		}
		ok = lattice_chat_controller_start_live_location(
			sd->target->controller, description,
			(gint64)adw_spin_row_get_value(ADW_SPIN_ROW(sd->minutes)) * 60 * 1000, location, &error);
	}
	else
	{
		location = lattice_location_parse_coordinates(gtk_editable_get_text(GTK_EDITABLE(sd->coords)), description,
		                                              &error);
		ok = location != NULL && lattice_chat_controller_share_location(sd->target->controller, location, &error);
	}
	if (!ok)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_gtk_unverified_ask(sd->target, error->message, share_send_again, g_object_ref(sd->dialog),
			                           g_object_unref);
		else
			lattice_gtk_target_toast(sd->target, error->message);
		return;
	}
	adw_dialog_close(sd->dialog);
}

/*
 * lattice_gtk_location_dialog:
 *
 * "Share location": coordinates (typed, or from the location portal when
 * one answers), a description, and whether to share live for a while.
 */
void
lattice_gtk_location_dialog(
	LatticeGtkChat *chat
){
	ShareDialog *sd;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *cancel;
	GtkWidget *send;
	GtkWidget *page;
	GtkWidget *group;

	if (chat->controller == NULL)
		return;
	sd = g_new0(ShareDialog, 1);
	sd->target = lattice_gtk_target_new(chat);
	sd->dialog = adw_dialog_new();
	adw_dialog_set_title(sd->dialog, "Share location");
	adw_dialog_set_content_width(sd->dialog, 440);
	g_object_set_data_full(G_OBJECT(sd->dialog), "lattice-share-dialog", sd, share_dialog_free);

	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	cancel = gtk_button_new_with_label("Cancel");
	g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(adw_dialog_close), sd->dialog);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), cancel);
	send = gtk_button_new_with_label("Share");
	gtk_widget_add_css_class(send, "suggested-action");
	g_signal_connect(send, "clicked", G_CALLBACK(on_share_send), sd);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), send);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

	page = adw_preferences_page_new();
	group = adw_preferences_group_new();
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Latitude and longitude, for example 52.5163, 13.3777. lattice never "
	                                      "loads a map; the people in the room get a link they can open.");
	sd->coords = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(sd->coords), "Coordinates");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), sd->coords);
	sd->locate = gtk_button_new_from_icon_name("find-location-symbolic");
	gtk_widget_add_css_class(sd->locate, "flat");
	gtk_widget_set_valign(sd->locate, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(sd->locate, "Use my location");
	gtk_widget_set_visible(sd->locate, FALSE);
	g_signal_connect(sd->locate, "clicked", G_CALLBACK(on_locate_clicked), sd);
	adw_entry_row_add_suffix(ADW_ENTRY_ROW(sd->coords), sd->locate);
	sd->description = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(sd->description), "Description (optional)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), sd->description);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	group = adw_preferences_group_new();
	sd->live = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(sd->live), "Share live location");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(sd->live), "Others see your position until the time runs out");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), sd->live);
	sd->minutes = adw_spin_row_new_with_range(1, LATTICE_LIVE_LOCATION_MAX_MS / 60000, 5);
	adw_spin_row_set_value(ADW_SPIN_ROW(sd->minutes), 15);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(sd->minutes), "For (minutes)");
	g_object_bind_property(sd->live, "active", sd->minutes, "sensitive", G_BINDING_SYNC_CREATE);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), sd->minutes);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), page);
	adw_dialog_set_child(sd->dialog, view);

	/* the location portal, only if the session has one (never activated by
	 * us); the bus is asked for without waiting */
	sd->locator = lattice_locator_new(NULL, on_locator_ready, on_located, sd);
	adw_dialog_present(sd->dialog, chat->backend->window);
	gtk_widget_grab_focus(sd->coords);
}

/*
 * lattice_gtk_poll_composer_buttons:
 *
 * The composer's "New poll" and "Share location" buttons, appended to
 * @row (the composer's button row) after the attachment button.
 */
static void
on_poll_button(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;

	(void)button;
	/* polls belong to the room's main timeline, not to a thread */
	if (chat->thread_root != NULL)
		lattice_gtk_toast(chat->backend, "Start polls from the room, not from a thread");
	else
		lattice_gtk_poll_dialog(chat);
}

static void
on_location_button(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;

	(void)button;
	if (chat->thread_root != NULL)
		lattice_gtk_toast(chat->backend, "Share locations from the room, not from a thread");
	else
		lattice_gtk_location_dialog(chat);
}

void
lattice_gtk_poll_composer_buttons(
	LatticeGtkChat *chat,
	GtkWidget      *row
){
	GtkWidget *poll;
	GtkWidget *location;
	GtkWidget *game;
	GtkWidget *extra;

	/* "New game" (lattice-gtk-game.c) sits with them */
	game = gtk_button_new_from_icon_name("applications-games-symbolic");
	gtk_widget_set_tooltip_text(game, "New game");
	gtk_widget_add_css_class(game, "flat");
	gtk_widget_add_css_class(game, "circular");
	gtk_widget_set_valign(game, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(game, 6);
	g_signal_connect_swapped(game, "clicked", G_CALLBACK(lattice_gtk_game_dialog), chat);
	poll = gtk_button_new_from_icon_name("view-list-bullet-symbolic");
	location = gtk_button_new_from_icon_name("mark-location-symbolic");
	gtk_widget_set_tooltip_text(poll, "New poll");
	gtk_widget_set_tooltip_text(location, "Share location");
	gtk_widget_add_css_class(poll, "flat");
	gtk_widget_add_css_class(poll, "circular");
	gtk_widget_add_css_class(location, "flat");
	gtk_widget_add_css_class(location, "circular");
	gtk_widget_set_valign(poll, GTK_ALIGN_END);
	gtk_widget_set_valign(location, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(poll, 6);
	gtk_widget_set_margin_bottom(location, 6);
	g_signal_connect(poll, "clicked", G_CALLBACK(on_poll_button), chat);
	g_signal_connect(location, "clicked", G_CALLBACK(on_location_button), chat);
	/* together, so that a narrow window can put them behind one button
	 * (lattice_gtk_composer_set_narrow()) */
	extra = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_box_append(GTK_BOX(extra), poll);
	gtk_box_append(GTK_BOX(extra), location);
	gtk_box_append(GTK_BOX(extra), game);
	chat->composer_extra = extra;
	gtk_box_append(GTK_BOX(row), extra);
}
