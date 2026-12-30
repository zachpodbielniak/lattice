/* lattice-gtk-widget-view.c - widget cards, their settings, "Add widget"
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A widget (LatticeWidgetInstance) drawn as a card: a header with its
 * icon, title, state (a spinner while loading, a warning while its data is
 * stale) and buttons (refresh, a menu), the content, and a footer.  The
 * content is the widget's data drawn by kind: text, one big number, list
 * rows, name/value rows, a table, a chart (lattice-gtk-chart.c), a
 * progress bar, or a message for empty, error and unavailable.
 *
 * Every string is plain text from the library (labels never parse
 * markup).  What a row does is the library's LatticeWidgetAction, carried
 * out here: open a room or a message, a link (always after asking, showing
 * the whole link), a lattice command (built-in widgets only), or the
 * plugin's own action.
 *
 * A card tells its widget whether it is on screen (map / unmap): only a
 * visible widget refreshes on its own.
 *
 * Also here: the settings dialog (made from the widget type's fields) and
 * the "Add widget" dialog (the registry's types for a dashboard or a
 * room).
 */

#include "lattice-gtk-private.h"

#include <string.h>

typedef struct
{
	LatticeGtkBackend     *backend;
	LatticeWidgetInstance *widget;     /* ref */
	LatticeGtkWidgetPlace  place;
	gchar                 *room_id;    /* the sidebar's room, or NULL */
	GtkWidget             *card;
	GtkWidget             *icon;
	GtkWidget             *title;
	GtkWidget             *spinner;
	GtkWidget             *warning;
	GtkWidget             *body;       /* AdwBin */
	GtkWidget             *footer;
	gulong                 changed_id;
	gboolean               mapped;
} Card;

static void
card_free(
	gpointer data
){
	Card *card = data;

	if (card->changed_id != 0)
		g_signal_handler_disconnect(card->widget, card->changed_id);
	if (card->mapped)
		lattice_widget_instance_set_visible(card->widget, FALSE);
	g_object_unref(card->widget);
	g_free(card->room_id);
	g_free(card);
}

/* a plain-text label: never markup */
static GtkWidget *
text_label(
	const gchar *text,
	const gchar *css,
	gboolean     wrap
){
	GtkWidget *label = gtk_label_new(text != NULL ? text : "");

	gtk_label_set_use_markup(GTK_LABEL(label), FALSE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), wrap);
	if (wrap)
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	else
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	if (css != NULL)
		gtk_widget_add_css_class(label, css);
	return label;
}

/* ── actions ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	gchar             *uri;
} OpenLink;

static void
on_link_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	OpenLink *link = user_data;

	(void)dialog;
	if (g_strcmp0(response, "open") == 0)
	{
		g_autoptr(GtkUriLauncher) launcher = gtk_uri_launcher_new(link->uri);

		gtk_uri_launcher_launch(launcher, GTK_WINDOW(link->backend->window), NULL, NULL, NULL);
	}
	g_free(link->uri);
	g_free(link);
}

/*
 * lattice_gtk_widget_activate:
 *
 * Carries out what a widget's row does: a room or message opens, a link
 * opens after the user agreed (the whole link shown), a command runs, a
 * plugin action goes to its plugin.
 */
void
lattice_gtk_widget_activate(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeWidgetAction   *action
){
	g_autoptr(GError) error = NULL;

	if (action == NULL)
		return;
	switch (lattice_widget_action_get_kind(action))
	{
	case LATTICE_WIDGET_ACTION_OPEN_ROOM:
		if (!lattice_gtk_sidebar_select_room(self, lattice_widget_action_get_room_id(action)))
			lattice_gtk_toast(self, "That room is not in your list");
		break;
	case LATTICE_WIDGET_ACTION_OPEN_EVENT:
		lattice_gtk_query_jump(self, lattice_widget_action_get_room_id(action),
		                       lattice_widget_action_get_event_id(action), 0);
		break;
	case LATTICE_WIDGET_ACTION_OPEN_URI:
	{
		g_autofree gchar *body = lattice_widget_action_describe(action);
		AdwDialog *dialog = adw_alert_dialog_new("Open this link?", body);
		OpenLink *link = g_new0(OpenLink, 1);

		link->backend = self;
		link->uri = g_strdup(lattice_widget_action_get_uri(action));
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "open", "Open", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "open", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		g_signal_connect(dialog, "response", G_CALLBACK(on_link_response), link);
		adw_dialog_present(dialog, self->window);
		break;
	}
	case LATTICE_WIDGET_ACTION_RUN_COMMAND:
		lattice_gtk_run_command(self, lattice_widget_action_get_command(action));
		break;
	case LATTICE_WIDGET_ACTION_PLUGIN:
	default:
		if (widget != NULL && !lattice_widget_instance_activate(widget, action, &error))
			lattice_gtk_toast(self, error->message);
		break;
	}
}

static void
on_row_activated(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	Card *card = user_data;
	LatticeWidgetAction *action = g_object_get_data(G_OBJECT(row), "lattice-action");

	(void)box;
	lattice_gtk_widget_activate(card->backend, card->widget, action);
}

/* ── the content by kind ─────────────────────────────────────────────── */

/* the time beside a row: "5 min ago", "in 2 h" */
static GtkWidget *
time_label(
	gint64 when
){
	g_autofree gchar *text = lattice_text_relative_label(when, g_get_real_time() / G_USEC_PER_SEC);

	return text_label(text, "lattice-time", FALSE);
}

static GtkWidget *
badge_label(
	const gchar *text
){
	GtkWidget *badge = text_label(text, "lattice-widget-badge", FALSE);

	gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
	return badge;
}

/* What a screen reader says for a row: its texts.  The tooltip says what a
 * click does, with the id of a room, and would be read instead. */
static void
name_row(
	GtkWidget             *row,
	LatticeWidgetItem     *item,
	LatticeWidgetDataKind  kind
){
	g_autoptr(GString) name = g_string_new(lattice_widget_item_get_title(item));
	const gchar *more = kind == LATTICE_WIDGET_DATA_KEY_VALUE ? lattice_widget_item_get_value(item)
	                                                           : lattice_widget_item_get_subtitle(item);
	const gchar *badge = lattice_widget_item_get_badge(item);

	if (more != NULL && more[0] != '\0')
		g_string_append_printf(name, ", %s", more);
	if (badge != NULL && badge[0] != '\0')
		g_string_append_printf(name, ", %s", badge);
	gtk_accessible_update_property(GTK_ACCESSIBLE(row), GTK_ACCESSIBLE_PROPERTY_LABEL, name->str, -1);
}

/* a list box row for @item (activatable when it does something) */
static GtkWidget *
item_row(
	LatticeWidgetItem     *item,
	LatticeWidgetDataKind  kind
){
	GtkWidget *row = gtk_list_box_row_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
	LatticeWidgetAction *action = lattice_widget_item_get_action(item);
	g_autofree gchar *tip = NULL;

	gtk_widget_set_margin_top(box, 4);
	gtk_widget_set_margin_bottom(box, 4);
	gtk_widget_set_margin_start(box, 4);
	gtk_widget_set_margin_end(box, 4);
	if (lattice_widget_item_get_icon(item) != NULL)
	{
		GtkWidget *icon = gtk_image_new_from_icon_name(lattice_widget_item_get_icon(item));

		gtk_widget_add_css_class(icon, "dim-label");
		gtk_box_append(GTK_BOX(box), icon);
	}
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(text), text_label(lattice_widget_item_get_title(item), NULL, FALSE));
	if (kind != LATTICE_WIDGET_DATA_KEY_VALUE && lattice_widget_item_get_subtitle(item) != NULL &&
	    lattice_widget_item_get_subtitle(item)[0] != '\0')
		gtk_box_append(GTK_BOX(text), text_label(lattice_widget_item_get_subtitle(item), "dim-label", FALSE));
	gtk_box_append(GTK_BOX(box), text);
	if (kind == LATTICE_WIDGET_DATA_KEY_VALUE)
		gtk_box_append(GTK_BOX(box), text_label(lattice_widget_item_get_value(item), "heading", FALSE));
	if (lattice_widget_item_get_time(item) > 0)
		gtk_box_append(GTK_BOX(box), time_label(lattice_widget_item_get_time(item)));
	if (lattice_widget_item_get_badge(item) != NULL && lattice_widget_item_get_badge(item)[0] != '\0')
		gtk_box_append(GTK_BOX(box), badge_label(lattice_widget_item_get_badge(item)));
	if (action != NULL)
	{
		gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(
			lattice_widget_action_get_kind(action) == LATTICE_WIDGET_ACTION_OPEN_URI ? "adw-external-link-symbolic"
			                                                                         : "go-next-symbolic"));
		tip = lattice_widget_action_describe(action);
		gtk_widget_set_tooltip_text(row, tip);
		name_row(row, item, kind);
		g_object_set_data_full(G_OBJECT(row), "lattice-action", lattice_widget_action_ref(action),
		                       (GDestroyNotify)lattice_widget_action_unref);
	}
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), action != NULL);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
	return row;
}

static GtkWidget *
list_box(
	Card *card
){
	GtkWidget *box = gtk_list_box_new();

	gtk_list_box_set_selection_mode(GTK_LIST_BOX(box), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(box, "lattice-widget-list");
	gtk_widget_set_valign(box, GTK_ALIGN_START);
	g_signal_connect(box, "row-activated", G_CALLBACK(on_row_activated), card);
	return box;
}

/* a message instead of data: empty, an error, nothing yet */
static GtkWidget *
message(
	const gchar *icon,
	const gchar *text,
	const gchar *css
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *image = gtk_image_new_from_icon_name(icon);
	GtkWidget *label = text_label(text, css, TRUE);

	gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
	gtk_widget_set_vexpand(box, TRUE);
	gtk_widget_add_css_class(image, "dim-label");
	gtk_image_set_pixel_size(GTK_IMAGE(image), 24);
	gtk_label_set_xalign(GTK_LABEL(label), 0.5f);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_box_append(GTK_BOX(box), image);
	gtk_box_append(GTK_BOX(box), label);
	return box;
}

/*
 * lattice_gtk_widget_data_view:
 *
 * @data drawn as widgets, for @card (rows activate through it).
 */
static GtkWidget *
data_view(
	Card              *card,
	LatticeWidgetData *data
){
	LatticeWidgetDataKind kind = lattice_widget_data_get_kind(data);
	guint i;

	switch (kind)
	{
	case LATTICE_WIDGET_DATA_TEXT:
	{
		GtkWidget *label = text_label(lattice_widget_data_get_text(data), NULL, TRUE);

		gtk_label_set_selectable(GTK_LABEL(label), TRUE);
		gtk_widget_set_valign(label, GTK_ALIGN_START);
		return label;
	}
	case LATTICE_WIDGET_DATA_STAT:
	{
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *value = text_label(lattice_widget_data_get_text(data), "lattice-widget-stat", FALSE);
		gint trend = lattice_widget_data_get_stat_trend(data);

		gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
		gtk_widget_set_vexpand(box, TRUE);
		gtk_box_append(GTK_BOX(line), value);
		if (lattice_widget_data_get_stat_delta(data) != NULL || trend != 0)
		{
			g_autofree gchar *delta = g_strdup_printf("%s%s%s",
			                                          lattice_widget_data_get_stat_delta(data) != NULL
			                                          ? lattice_widget_data_get_stat_delta(data) : "",
			                                          trend != 0 ? " " : "",
			                                          trend > 0 ? "\xe2\x96\xb2" : trend < 0 ? "\xe2\x96\xbc" : "");
			GtkWidget *d = text_label(delta, trend > 0 ? "success" : trend < 0 ? "error" : "dim-label", FALSE);

			gtk_widget_set_valign(d, GTK_ALIGN_BASELINE_CENTER);
			gtk_box_append(GTK_BOX(line), d);
		}
		gtk_box_append(GTK_BOX(box), line);
		if (lattice_widget_data_get_stat_label(data) != NULL)
			gtk_box_append(GTK_BOX(box), text_label(lattice_widget_data_get_stat_label(data), "dim-label", FALSE));
		return box;
	}
	case LATTICE_WIDGET_DATA_LIST:
	case LATTICE_WIDGET_DATA_KEY_VALUE:
	case LATTICE_WIDGET_DATA_LINKS:
	{
		GtkWidget *box = list_box(card);

		for (i = 0; i < lattice_widget_data_get_n_items(data); i++)
			gtk_list_box_append(GTK_LIST_BOX(box), item_row(lattice_widget_data_get_item(data, i), kind));
		return box;
	}
	case LATTICE_WIDGET_DATA_TABLE:
	{
		GtkWidget *box = list_box(card);
		GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		GtkWidget *head_row = gtk_list_box_row_new();
		guint c;

		gtk_box_set_homogeneous(GTK_BOX(head), TRUE);
		for (c = 0; c < lattice_widget_data_get_n_columns(data); c++)
			gtk_box_append(GTK_BOX(head), text_label(lattice_widget_data_get_column(data, c), "heading", FALSE));
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(head_row), head);
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(head_row), FALSE);
		gtk_list_box_append(GTK_LIST_BOX(box), head_row);
		for (i = 0; i < lattice_widget_data_get_n_rows(data); i++)
		{
			GtkWidget *row = gtk_list_box_row_new();
			GtkWidget *cells = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
			LatticeWidgetAction *action = lattice_widget_data_get_row_action(data, i);

			gtk_box_set_homogeneous(GTK_BOX(cells), TRUE);
			for (c = 0; c < lattice_widget_data_get_n_columns(data); c++)
				gtk_box_append(GTK_BOX(cells), text_label(lattice_widget_data_get_cell(data, i, c), NULL, FALSE));
			gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), cells);
			gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), action != NULL);
			if (action != NULL)
				g_object_set_data_full(G_OBJECT(row), "lattice-action", lattice_widget_action_ref(action),
				                       (GDestroyNotify)lattice_widget_action_unref);
			gtk_list_box_append(GTK_LIST_BOX(box), row);
		}
		return box;
	}
	case LATTICE_WIDGET_DATA_CHART:
		return lattice_gtk_chart_new(data);
	case LATTICE_WIDGET_DATA_PROGRESS:
	{
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
		GtkWidget *bar = gtk_progress_bar_new();
		g_autofree gchar *percent = g_strdup_printf("%.0f%%", lattice_widget_data_get_fraction(data) * 100.0);

		gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
		gtk_widget_set_vexpand(box, TRUE);
		gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), lattice_widget_data_get_fraction(data));
		gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), percent);
		gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
		gtk_box_append(GTK_BOX(box), bar);
		if (lattice_widget_data_get_text(data) != NULL && lattice_widget_data_get_text(data)[0] != '\0')
			gtk_box_append(GTK_BOX(box), text_label(lattice_widget_data_get_text(data), "dim-label", FALSE));
		return box;
	}
	case LATTICE_WIDGET_DATA_EMPTY:
		return message("checkbox-checked-symbolic", lattice_widget_data_get_text(data), "dim-label");
	case LATTICE_WIDGET_DATA_ERROR:
	default:
		return message("dialog-warning-symbolic", lattice_widget_data_get_text(data), "error");
	}
}

/* the card drawn again from its widget */
static void
card_update(
	Card *card
){
	LatticeWidgetInstance *w = card->widget;
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(w);
	LatticeWidgetData *data = lattice_widget_instance_get_data(w);
	LatticeWidgetState state = lattice_widget_instance_get_state(w);
	GtkWidget *content;

	gtk_label_set_text(GTK_LABEL(card->title), lattice_widget_instance_get_title(w));
	gtk_image_set_from_icon_name(GTK_IMAGE(card->icon), type != NULL && lattice_widget_type_get_icon(type) != NULL
	                                                    ? lattice_widget_type_get_icon(type)
	                                                    : "application-x-addon-symbolic");
	gtk_widget_set_visible(card->spinner, state == LATTICE_WIDGET_STATE_LOADING);
	gtk_widget_set_visible(card->warning, state == LATTICE_WIDGET_STATE_STALE);
	if (state == LATTICE_WIDGET_STATE_STALE)
		gtk_widget_set_tooltip_text(card->warning, lattice_widget_instance_get_error(w));

	if (state == LATTICE_WIDGET_STATE_UNAVAILABLE)
	{
		g_autofree gchar *text = g_strdup_printf("%s is not available here.\nIts plugin may be off, missing on "
		                                         "this device, or not allowed to show widgets.",
		                                         lattice_widget_instance_get_type_id(w));

		content = message("application-x-addon-symbolic", text, "dim-label");
	}
	else if (data == NULL)
	{
		GtkWidget *spinner = adw_spinner_new();

		gtk_widget_set_valign(spinner, GTK_ALIGN_CENTER);
		gtk_widget_set_vexpand(spinner, TRUE);
		content = spinner;
	}
	else
		content = data_view(card, data);
	adw_bin_set_child(ADW_BIN(card->body), content);

	if (data != NULL && lattice_widget_data_get_footer(data) != NULL)
	{
		gtk_label_set_text(GTK_LABEL(card->footer), lattice_widget_data_get_footer(data));
		gtk_widget_set_visible(card->footer, TRUE);
	}
	else
		gtk_widget_set_visible(card->footer, FALSE);
}

static void
on_widget_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	(void)widget;
	card_update(user_data);
}

static void
on_card_map(
	GtkWidget *widget,
	gpointer   user_data
){
	Card *card = user_data;

	(void)widget;
	card->mapped = TRUE;
	lattice_widget_instance_set_visible(card->widget, TRUE);
}

static void
on_card_unmap(
	GtkWidget *widget,
	gpointer   user_data
){
	Card *card = user_data;

	(void)widget;
	card->mapped = FALSE;
	lattice_widget_instance_set_visible(card->widget, FALSE);
}

/* ── the card's menu ─────────────────────────────────────────────────── */

static LatticeDashboardBoard *
card_board(
	Card *card
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(card->backend->app);
	LatticeDashboardBoard *board = lattice_dashboard_get_active(dashboard);

	return lattice_dashboard_board_lookup(board, lattice_widget_instance_get_id(card->widget)) != NULL ? board : NULL;
}

static void
on_card_action(
	GSimpleAction *simple,
	GVariant      *parameter,
	gpointer       user_data
){
	Card *card = user_data;
	const gchar *name = g_action_get_name(G_ACTION(simple));
	LatticeWidgetInstance *w = card->widget;
	LatticeDashboardBoard *board = card_board(card);
	const gchar *id = lattice_widget_instance_get_id(w);
	guint c;
	guint r;
	guint width;
	guint height;

	(void)parameter;
	lattice_widget_instance_get_geometry(w, &c, &r, &width, &height);
	if (strcmp(name, "refresh") == 0)
		lattice_widget_instance_refresh(w);
	else if (strcmp(name, "settings") == 0)
		lattice_gtk_widget_settings_show(card->backend, w);
	else if (strcmp(name, "remove") == 0)
	{
		if (board != NULL)
			lattice_dashboard_board_remove(board, id);
		else if (card->room_id != NULL)
			lattice_dashboard_remove_room_widget(lattice_app_get_dashboard(card->backend->app), card->room_id, id);
	}
	else if (board == NULL)
		return;
	else if (strcmp(name, "wider") == 0)
		lattice_dashboard_board_resize(board, id, width + 1, height);
	else if (strcmp(name, "narrower") == 0)
		lattice_dashboard_board_resize(board, id, MAX(width, 2) - 1, height);
	else if (strcmp(name, "taller") == 0)
		lattice_dashboard_board_resize(board, id, width, height + 1);
	else if (strcmp(name, "shorter") == 0)
		lattice_dashboard_board_resize(board, id, width, MAX(height, 2) - 1);
	else if (strcmp(name, "left") == 0)
		lattice_dashboard_board_move(board, id, c > 0 ? c - 1 : 0, r);
	else if (strcmp(name, "right") == 0)
		lattice_dashboard_board_move(board, id, c + 1, r);
	else if (strcmp(name, "up") == 0)
		lattice_dashboard_board_move(board, id, c, r > 0 ? r - 1 : 0);
	else if (strcmp(name, "down") == 0)
		lattice_dashboard_board_move(board, id, c, r + 1);
}

static GtkWidget *
card_menu_button(
	Card *card
){
	static const gchar * const names[] = {
		"refresh", "settings", "remove", "wider", "narrower", "taller", "shorter", "left", "right", "up", "down", NULL
	};
	g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
	g_autoptr(GMenu) menu = g_menu_new();
	GtkWidget *button = gtk_menu_button_new();
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

		g_signal_connect(action, "activate", G_CALLBACK(on_card_action), card);
		g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
	}
	g_menu_append(menu, "Refresh", "card.refresh");
	g_menu_append(menu, "Settings\xe2\x80\xa6", "card.settings");
	if (card->place == LATTICE_GTK_WIDGET_PLACE_DASHBOARD)
	{
		g_autoptr(GMenu) size = g_menu_new();
		g_autoptr(GMenu) move = g_menu_new();

		g_menu_append(size, "Wider", "card.wider");
		g_menu_append(size, "Narrower", "card.narrower");
		g_menu_append(size, "Taller", "card.taller");
		g_menu_append(size, "Shorter", "card.shorter");
		g_menu_append_submenu(menu, "Size", G_MENU_MODEL(size));
		g_menu_append(move, "Left", "card.left");
		g_menu_append(move, "Right", "card.right");
		g_menu_append(move, "Up", "card.up");
		g_menu_append(move, "Down", "card.down");
		g_menu_append_submenu(menu, "Move", G_MENU_MODEL(move));
	}
	if (card->place != LATTICE_GTK_WIDGET_PLACE_PAGE)
		g_menu_append(menu, "Remove", "card.remove");
	gtk_widget_insert_action_group(card->card, "card", G_ACTION_GROUP(group));
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "view-more-symbolic");
	gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(button), G_MENU_MODEL(menu));
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, "Widget menu");
	return button;
}

static void
on_refresh_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Card *card = user_data;

	(void)button;
	lattice_widget_instance_refresh(card->widget);
}

/*
 * lattice_gtk_widget_card_new:
 *
 * A card drawing @widget, kept up to date.  @place decides the menu (a
 * dashboard card can be resized and moved; a page has no Remove) and
 * @room_id is the sidebar's room (for Remove).
 */
GtkWidget *
lattice_gtk_widget_card_new(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeGtkWidgetPlace  place,
	const gchar           *room_id
){
	Card *card = g_new0(Card, 1);
	GtkWidget *header;
	GtkWidget *refresh;
	GtkWidget *scroller;

	card->backend = self;
	card->widget = g_object_ref(widget);
	card->place = place;
	card->room_id = g_strdup(room_id);
	card->card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_add_css_class(card->card, "card");
	gtk_widget_add_css_class(card->card, "lattice-widget-card");
	g_object_set_data_full(G_OBJECT(card->card), "lattice-card", card, card_free);

	/* the header: icon, title, state, refresh, menu */
	header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_add_css_class(header, "lattice-widget-header");
	card->icon = gtk_image_new();
	gtk_widget_add_css_class(card->icon, "dim-label");
	card->title = text_label(NULL, "heading", FALSE);
	gtk_widget_set_hexpand(card->title, TRUE);
	card->spinner = adw_spinner_new();
	card->warning = gtk_image_new_from_icon_name("dialog-warning-symbolic");
	gtk_widget_add_css_class(card->warning, "warning");
	refresh = gtk_button_new_from_icon_name("view-refresh-symbolic");
	gtk_widget_add_css_class(refresh, "flat");
	gtk_widget_set_tooltip_text(refresh, "Refresh");
	g_signal_connect(refresh, "clicked", G_CALLBACK(on_refresh_clicked), card);
	gtk_box_append(GTK_BOX(header), card->icon);
	gtk_box_append(GTK_BOX(header), card->title);
	gtk_box_append(GTK_BOX(header), card->spinner);
	gtk_box_append(GTK_BOX(header), card->warning);
	gtk_box_append(GTK_BOX(header), refresh);
	gtk_box_append(GTK_BOX(card->card), header);
	gtk_box_append(GTK_BOX(header), card_menu_button(card));

	/* the content, scrolling inside the card when it does not fit */
	card->body = adw_bin_new();
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), card->body);
	gtk_widget_set_vexpand(scroller, TRUE);
	if (place != LATTICE_GTK_WIDGET_PLACE_DASHBOARD)
	{
		/* a sidebar card is as tall as its content, up to a limit */
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller),
		                                           place == LATTICE_GTK_WIDGET_PLACE_PAGE ? 2000 : 320);
	}
	gtk_box_append(GTK_BOX(card->card), scroller);
	card->footer = text_label(NULL, "lattice-time", FALSE);
	gtk_box_append(GTK_BOX(card->card), card->footer);

	card->changed_id = g_signal_connect(widget, "changed", G_CALLBACK(on_widget_changed), card);
	g_signal_connect(card->card, "map", G_CALLBACK(on_card_map), card);
	g_signal_connect(card->card, "unmap", G_CALLBACK(on_card_unmap), card);
	gtk_accessible_update_property(GTK_ACCESSIBLE(card->card), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               lattice_widget_instance_get_title(widget), -1);
	card_update(card);
	return card->card;
}

/*
 * lattice_gtk_widget_card_get_widget:
 *
 * Returns: (transfer none) (nullable): the widget a card draws
 */
LatticeWidgetInstance *
lattice_gtk_widget_card_get_widget(
	GtkWidget *card
){
	Card *c = card != NULL ? g_object_get_data(G_OBJECT(card), "lattice-card") : NULL;

	return c != NULL ? c->widget : NULL;
}

/* ── the settings dialog ─────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend     *backend;
	LatticeWidgetInstance *widget;   /* ref */
	AdwDialog             *dialog;
	AdwToastOverlay       *toasts;
	GtkWidget             *title;
	GtkWidget             *refresh;
	GPtrArray             *rows;     /* GtkWidget per field, in the type's order */
} Settings;

static void
settings_free(
	gpointer data
){
	Settings *s = data;

	g_object_unref(s->widget);
	g_ptr_array_unref(s->rows);
	g_free(s);
}

/* the text of a query field's text view */
static gchar *
view_text(
	GtkWidget *view
){
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_bounds(buffer, &start, &end);
	return gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
}

static void
on_query_changed(
	GtkTextBuffer *buffer,
	gpointer       user_data
){
	GtkWidget *status = user_data;
	LatticeGtkBackend *self = g_object_get_data(G_OBJECT(status), "lattice-backend");
	GtkTextIter start;
	GtkTextIter end;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	gtk_text_buffer_get_bounds(buffer, &start, &end);
	text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
	/* parsing only: no data is read here */
	if (lattice_query_engine_check(lattice_app_get_query_engine(self->app), text, &error))
	{
		gtk_label_set_text(GTK_LABEL(status), "The query is valid");
		gtk_widget_remove_css_class(status, "error");
	}
	else
	{
		gtk_label_set_text(GTK_LABEL(status), error->message);
		gtk_widget_add_css_class(status, "error");
	}
}

static void
on_settings_save(
	GtkButton *button,
	gpointer   user_data
){
	Settings *s = user_data;
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(s->widget);
	g_autoptr(GHashTable) config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autoptr(GError) error = NULL;
	guint i;

	(void)button;
	if (type == NULL)
	{
		adw_dialog_close(s->dialog);
		return;
	}
	for (i = 0; i < s->rows->len; i++)
	{
		LatticeWidgetField *field = lattice_widget_type_get_field(type, i);
		GtkWidget *row = g_ptr_array_index(s->rows, i);
		gchar *value = NULL;

		switch (lattice_widget_field_get_field_type(field))
		{
		case LATTICE_WIDGET_FIELD_CHOICE:
		{
			const gchar * const *choices = lattice_widget_field_get_choices(field);
			guint selected = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

			value = g_strdup(choices != NULL && selected < g_strv_length((gchar **)choices) ? choices[selected] : "");
			break;
		}
		case LATTICE_WIDGET_FIELD_TOGGLE:
			value = g_strdup(adw_switch_row_get_active(ADW_SWITCH_ROW(row)) ? "true" : "false");
			break;
		case LATTICE_WIDGET_FIELD_INT:
			value = g_strdup_printf("%.0f", adw_spin_row_get_value(ADW_SPIN_ROW(row)));
			break;
		case LATTICE_WIDGET_FIELD_QUERY:
			value = view_text(row);
			break;
		case LATTICE_WIDGET_FIELD_TEXT:
		case LATTICE_WIDGET_FIELD_URL:
		default:
			value = g_strdup(gtk_editable_get_text(GTK_EDITABLE(row)));
			break;
		}
		g_hash_table_insert(config, g_strdup(lattice_widget_field_get_key(field)), value);
	}
	if (!lattice_widget_instance_set_config(s->widget, config, &error) ||
	    !lattice_widget_instance_set_title(s->widget, gtk_editable_get_text(GTK_EDITABLE(s->title)), &error) ||
	    !lattice_widget_instance_set_refresh(s->widget, (guint)adw_spin_row_get_value(ADW_SPIN_ROW(s->refresh)),
	                                         &error))
	{
		AdwToast *toast = adw_toast_new(error->message);

		/* an error's text is never markup */
		adw_toast_set_use_markup(toast, FALSE);
		adw_toast_overlay_add_toast(s->toasts, toast);
		return;
	}
	adw_dialog_close(s->dialog);
}

/* the row for one setting, filled with its value */
static GtkWidget *
field_row(
	Settings           *s,
	LatticeWidgetField *field,
	GtkWidget          *group
){
	const gchar *value = lattice_widget_instance_get_config(s->widget, lattice_widget_field_get_key(field));
	GtkWidget *row;

	switch (lattice_widget_field_get_field_type(field))
	{
	case LATTICE_WIDGET_FIELD_CHOICE:
	{
		const gchar * const *choices = lattice_widget_field_get_choices(field);
		g_autoptr(GtkStringList) list = gtk_string_list_new(choices);
		guint i;

		row = adw_combo_row_new();
		adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(list));
		for (i = 0; choices != NULL && choices[i] != NULL; i++)
			if (g_strcmp0(choices[i], value) == 0)
				adw_combo_row_set_selected(ADW_COMBO_ROW(row), i);
		break;
	}
	case LATTICE_WIDGET_FIELD_TOGGLE:
		row = adw_switch_row_new();
		adw_switch_row_set_active(ADW_SWITCH_ROW(row), g_strcmp0(value, "true") == 0);
		break;
	case LATTICE_WIDGET_FIELD_INT:
		row = adw_spin_row_new_with_range((gdouble)lattice_widget_field_get_min(field),
		                                  (gdouble)lattice_widget_field_get_max(field), 1.0);
		adw_spin_row_set_value(ADW_SPIN_ROW(row), value != NULL ? g_ascii_strtod(value, NULL) : 0.0);
		break;
	case LATTICE_WIDGET_FIELD_QUERY:
	{
		GtkWidget *frame = gtk_frame_new(NULL);
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
		GtkWidget *view = gtk_text_view_new();
		GtkWidget *status = text_label(NULL, "dim-label", TRUE);

		gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
		gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
		gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 8);
		gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 8);
		gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 8);
		gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 8);
		gtk_widget_set_size_request(view, -1, 96);
		gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), value != NULL ? value : "", -1);
		gtk_accessible_update_property(GTK_ACCESSIBLE(view), GTK_ACCESSIBLE_PROPERTY_LABEL,
		                               lattice_widget_field_get_label(field), -1);
		gtk_frame_set_child(GTK_FRAME(frame), view);
		gtk_box_append(GTK_BOX(box), frame);
		g_object_set_data(G_OBJECT(status), "lattice-backend", s->backend);
		g_signal_connect(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), "changed", G_CALLBACK(on_query_changed),
		                 status);
		on_query_changed(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), status);
		gtk_box_append(GTK_BOX(box), status);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), box);
		return view;
	}
	case LATTICE_WIDGET_FIELD_TEXT:
	case LATTICE_WIDGET_FIELD_URL:
	default:
		row = adw_entry_row_new();
		gtk_editable_set_text(GTK_EDITABLE(row), value != NULL ? value : "");
		break;
	}
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_widget_field_get_label(field));
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	if (lattice_widget_field_get_description(field) != NULL)
	{
		if (ADW_IS_ACTION_ROW(row))
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), lattice_widget_field_get_description(field));
		else
			gtk_widget_set_tooltip_text(row, lattice_widget_field_get_description(field));
	}
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	return row;
}

/*
 * lattice_gtk_widget_settings_show:
 *
 * A dialog with the widget's title, refresh interval and its type's
 * settings, saved with the library's checks (an error keeps the dialog
 * open and says what is wrong).
 */
void
lattice_gtk_widget_settings_show(
	LatticeGtkBackend     *self,
	LatticeWidgetInstance *widget
){
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(widget);
	Settings *s = g_new0(Settings, 1);
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	GtkWidget *save = gtk_button_new_with_label("Save");
	GtkWidget *page = adw_preferences_page_new();
	GtkWidget *group = adw_preferences_group_new();
	g_autofree gchar *refresh_help = NULL;
	guint min_refresh = type != NULL ? lattice_widget_type_get_min_refresh(type) : LATTICE_WIDGET_MIN_REFRESH;
	guint i;

	s->backend = self;
	s->widget = g_object_ref(widget);
	s->rows = g_ptr_array_new();
	s->dialog = adw_dialog_new();
	adw_dialog_set_title(s->dialog, lattice_widget_instance_get_title(widget));
	adw_dialog_set_content_width(s->dialog, 520);
	g_object_set_data_full(G_OBJECT(s->dialog), "lattice-settings", s, settings_free);

	/* the widget itself */
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Widget");
	s->title = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(s->title), "Title");
	gtk_editable_set_text(GTK_EDITABLE(s->title), lattice_widget_instance_get_custom_title(widget) != NULL
	                                              ? lattice_widget_instance_get_custom_title(widget) : "");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), s->title);
	s->refresh = adw_spin_row_new_with_range(0, LATTICE_WIDGET_MAX_REFRESH, 30);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(s->refresh), "Refresh every (seconds)");
	refresh_help = g_strdup_printf("0: by hand only (or live); else at least %u", min_refresh);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(s->refresh), refresh_help);
	adw_spin_row_set_value(ADW_SPIN_ROW(s->refresh), lattice_widget_instance_get_refresh(widget));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), s->refresh);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	/* its type's settings */
	if (type != NULL && lattice_widget_type_get_n_fields(type) > 0)
	{
		GtkWidget *fields = adw_preferences_group_new();

		adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(fields), "Settings");
		if (lattice_widget_type_get_description(type) != NULL)
			lattice_gtk_group_set_description_plain(fields, lattice_widget_type_get_description(type));
		for (i = 0; i < lattice_widget_type_get_n_fields(type); i++)
			g_ptr_array_add(s->rows, field_row(s, lattice_widget_type_get_field(type, i), fields));
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(fields));
	}
	else if (type == NULL)
	{
		GtkWidget *gone = adw_preferences_group_new();

		adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(gone),
		                                      "This widget's type is not available here, so its settings cannot "
		                                      "be changed now. They are kept.");
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(gone));
		gtk_widget_set_sensitive(group, FALSE);
	}

	gtk_widget_add_css_class(save, "suggested-action");
	g_signal_connect(save, "clicked", G_CALLBACK(on_settings_save), s);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), save);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	s->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
	adw_toast_overlay_set_child(s->toasts, page);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), GTK_WIDGET(s->toasts));
	adw_dialog_set_child(s->dialog, toolbar);
	adw_dialog_present(s->dialog, self->window);
}

/* ── "Add widget" ────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	AdwDialog         *dialog;
	gchar             *room_id;      /* NULL: the active dashboard */
	GtkWidget         *every_room;   /* AdwSwitchRow, rooms only */
} Adder;

static void
adder_free(
	gpointer data
){
	Adder *a = data;

	g_free(a->room_id);
	g_free(a);
}

static void
on_add_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Adder *a = user_data;
	const gchar *type_id = g_object_get_data(G_OBJECT(button), "lattice-type");
	LatticeDashboard *dashboard = lattice_app_get_dashboard(a->backend->app);
	LatticeWidgetRegistry *registry = lattice_app_get_widget_registry(a->backend->app);
	LatticeWidgetType *type = lattice_widget_registry_lookup_type(registry, type_id);
	g_autoptr(GError) error = NULL;
	LatticeWidgetInstance *widget;
	LatticeGtkBackend *self = a->backend;

	if (a->room_id != NULL)
		widget = lattice_dashboard_add_room_widget(dashboard, a->room_id,
		                                           adw_switch_row_get_active(ADW_SWITCH_ROW(a->every_room)), type_id,
		                                           NULL, &error);
	else
		widget = lattice_dashboard_add_widget(dashboard, lattice_dashboard_get_active(dashboard), type_id, NULL,
		                                      &error);
	if (widget == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	adw_dialog_close(a->dialog);
	/* settings to fill in first */
	if (type != NULL && lattice_widget_type_get_n_fields(type) > 0)
		lattice_gtk_widget_settings_show(self, widget);
}

/*
 * lattice_gtk_widget_add_show:
 *
 * The "Add widget" dialog: every type that fits a dashboard (@room_id
 * %NULL) or a room's sidebar, grouped by where it comes from, each with
 * its description and an Add button.  A type with settings opens its
 * settings once added.
 */
void
lattice_gtk_widget_add_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeWidgetRegistry *registry = lattice_app_get_widget_registry(self->app);
	g_autoptr(GPtrArray) types = lattice_widget_registry_list_types(registry, room_id != NULL
	                                                                          ? LATTICE_WIDGET_CONTEXT_ROOM
	                                                                          : LATTICE_WIDGET_CONTEXT_DASHBOARD);
	Adder *a = g_new0(Adder, 1);
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *page = adw_preferences_page_new();
	GtkWidget *group = NULL;
	const gchar *source = NULL;
	guint i;

	a->backend = self;
	a->room_id = g_strdup(room_id);
	a->dialog = adw_dialog_new();
	adw_dialog_set_title(a->dialog, room_id != NULL ? "Add a widget to this room" : "Add a widget");
	adw_dialog_set_content_width(a->dialog, 520);
	adw_dialog_set_content_height(a->dialog, 600);
	g_object_set_data_full(G_OBJECT(a->dialog), "lattice-adder", a, adder_free);

	if (room_id != NULL)
	{
		GtkWidget *where = adw_preferences_group_new();

		a->every_room = adw_switch_row_new();
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(a->every_room), "Show in every room");
		adw_action_row_set_subtitle(ADW_ACTION_ROW(a->every_room), "Off: this room's sidebar only");
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(where), a->every_room);
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(where));
	}
	for (i = 0; i < types->len; i++)
	{
		LatticeWidgetType *type = g_ptr_array_index(types, i);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *add = gtk_button_new_with_label("Add");
		g_autofree gchar *label = g_strdup_printf("Add %s", lattice_widget_type_get_name(type));

		/* a group per source: built in, then each plugin */
		if (group == NULL || g_strcmp0(source, lattice_widget_type_get_source(type)) != 0)
		{
			source = lattice_widget_type_get_source(type);
			group = adw_preferences_group_new();
			/* a plugin's name is text, never markup */
			lattice_gtk_group_set_title_plain(group, source != NULL ? source : "Other");
			adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
		}
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_widget_type_get_name(type));
		if (lattice_widget_type_get_description(type) != NULL)
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), lattice_widget_type_get_description(type));
		if (lattice_widget_type_get_icon(type) != NULL)
			adw_action_row_add_prefix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name(lattice_widget_type_get_icon(type)));
		gtk_widget_set_valign(add, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(add, label);
		/* "Add" alone says nothing to a screen reader: name what it adds */
		gtk_accessible_update_property(GTK_ACCESSIBLE(add), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
		g_object_set_data_full(G_OBJECT(add), "lattice-type", g_strdup(lattice_widget_type_get_id(type)), g_free);
		g_signal_connect(add, "clicked", G_CALLBACK(on_add_clicked), a);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), add);
		adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row), add);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	}
	if (types->len == 0)
	{
		GtkWidget *none = adw_preferences_group_new();

		adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(none), "No widgets fit here.");
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(none));
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), page);
	adw_dialog_set_child(a->dialog, toolbar);
	adw_dialog_present(a->dialog, self->window);
}
