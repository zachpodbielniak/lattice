/* lattice-gtk-query.c - search results and the query pane (GTK)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two things only a frontend can do for search:
 *
 *   jumping    a result chosen in the minibuffer (::open-event) opens its
 *              room, has liblattice load history back to it
 *              (lattice_app_reveal_event_async()) and scrolls the
 *              transcript to the row, which takes the focus;
 *   the pane   C-c q (::open-query): a dialog with the query editor
 *              (highlighted as typed, Tab completes), the status line, a
 *              table of the result (one column per result column; RET or
 *              a double click on a message jumps to it) and, when the
 *              query ends in `chart`, the chart drawn as bars.
 *
 * Keys in the editor: RET runs, Shift+RET a new line, M-p / M-n past
 * queries, Tab completes, Ctrl+S saves (search.saved), C-c C-f saves as a
 * smart folder (with nothing selected; Ctrl+C with a selection copies),
 * Ctrl+C on the table copies the row, Esc closes.  State and decisions live in
 * LatticeQueryPane (liblattice); this file draws.
 */

#include "lattice-gtk-private.h"

#include <string.h>
#include <math.h>

/* ── jumping to a message ────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;   /* ref */
	gchar             *room_id;
	gchar             *event_id;
} Jump;

static void
jump_free(
	Jump *jump
){
	g_object_unref(jump->backend);
	g_free(jump->room_id);
	g_free(jump->event_id);
	g_free(jump);
}

/* The transcript showing @room_id: the focused one, or any pane's. */
static LatticeGtkChat *
chat_for_room(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeGtkChat *chat;

	if (self->chat != NULL && g_strcmp0(self->chat->room_id, room_id) == 0)
		return self->chat;
	chat = lattice_gtk_tiles_find(self, room_id);
	return chat;
}

static void
on_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Jump *jump = user_data;
	g_autoptr(GError) error = NULL;
	LatticeGtkChat *chat;
	gint position;

	position = lattice_app_reveal_event_finish(LATTICE_APP(source), result, &error);
	chat = chat_for_room(jump->backend, jump->room_id);
	if (position < 0 || chat == NULL)
	{
		if (error != NULL && jump->backend->commands != NULL)
			lattice_minibuffer_message(jump->backend->minibuffer, error->message);
		jump_free(jump);
		return;
	}
	lattice_gtk_chat_scroll_to_message(chat, (guint)position);
	jump_free(jump);
}

/**
 * lattice_gtk_query_jump:
 * @self: the backend
 * @room_id: the message's room
 * @event_id: the message
 * @ts_ms: when it was sent, or 0
 *
 * Shows the room and scrolls to the message once its history is loaded.
 */
void
lattice_gtk_query_jump(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	gint64             ts_ms
){
	Jump *jump;

	if (lattice_gtk_tiles_find(self, room_id) != NULL)
		lattice_gtk_tiles_focus(self, lattice_gtk_tiles_find(self, room_id));
	else
		lattice_gtk_sidebar_select_room(self, room_id);
	lattice_gtk_threads_uncover(self);
	jump = g_new0(Jump, 1);
	jump->backend = g_object_ref(self);
	jump->room_id = g_strdup(room_id);
	jump->event_id = g_strdup(event_id);
	lattice_app_reveal_event_async(self->app, room_id, event_id, ts_ms, NULL, on_revealed, jump);
}

/* ── the query pane ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;     /* weak: the window owns the dialog */
	LatticeQueryPane  *pane;        /* ref */
	gulong             changed_id;
	AdwDialog         *dialog;
	GtkTextView       *editor;
	GtkTextBuffer     *buffer;
	gboolean           syncing;     /* the buffer follows the pane: no echo */
	GtkWidget         *status;
	GtkWidget         *error;
	GtkWidget         *stack;       /* "table" | "empty" */
	GtkColumnView     *table;
	GListStore        *rows;        /* GtkStringObject: the row number */
	GtkSingleSelection *selection;
	GtkWidget         *chart;       /* GtkDrawingArea */
	LatticeQueryResult *shown;      /* the result the table shows (ref) */
	gboolean           prefix_c;    /* C-c was pressed: C-f saves as a smart folder */
} QueryView;

static void
query_view_free(
	gpointer data
){
	QueryView *view = data;

	if (view->changed_id != 0)
		g_signal_handler_disconnect(view->pane, view->changed_id);
	lattice_query_pane_cancel(view->pane);
	g_clear_object(&view->pane);
	g_clear_object(&view->shown);
	g_clear_object(&view->rows);
	g_free(view);
}

/* Highlight tags: weight and style only, so every theme reads them. */
static void
make_tags(
	GtkTextBuffer *buffer
){
	gtk_text_buffer_create_tag(buffer, "lql-command", "weight", PANGO_WEIGHT_BOLD, NULL);
	gtk_text_buffer_create_tag(buffer, "lql-source", "weight", PANGO_WEIGHT_BOLD, "underline", PANGO_UNDERLINE_SINGLE,
	                           NULL);
	gtk_text_buffer_create_tag(buffer, "lql-function", "style", PANGO_STYLE_ITALIC, NULL);
	gtk_text_buffer_create_tag(buffer, "lql-string", "foreground", "#2ec27e", NULL);
	gtk_text_buffer_create_tag(buffer, "lql-number", "foreground", "#e5a50a", NULL);
	gtk_text_buffer_create_tag(buffer, "lql-keyword", "weight", PANGO_WEIGHT_SEMIBOLD, NULL);
	gtk_text_buffer_create_tag(buffer, "lql-comment", "style", PANGO_STYLE_ITALIC, "foreground", "#77767b", NULL);
	gtk_text_buffer_create_tag(buffer, "lql-error", "underline", PANGO_UNDERLINE_ERROR, NULL);
}

/* The tag for a span kind, or NULL. */
static const gchar *
tag_for(
	const gchar *kind
){
	if (g_strcmp0(kind, "command") == 0 || g_strcmp0(kind, "pipe") == 0)
		return "lql-command";
	if (g_strcmp0(kind, "source") == 0)
		return "lql-source";
	if (g_strcmp0(kind, "function") == 0)
		return "lql-function";
	if (g_strcmp0(kind, "string") == 0)
		return "lql-string";
	if (g_strcmp0(kind, "number") == 0 || g_strcmp0(kind, "duration") == 0 || g_strcmp0(kind, "constant") == 0)
		return "lql-number";
	if (g_strcmp0(kind, "keyword") == 0 || g_strcmp0(kind, "parameter-name") == 0)
		return "lql-keyword";
	if (g_strcmp0(kind, "comment") == 0)
		return "lql-comment";
	if (g_strcmp0(kind, "error") == 0)
		return "lql-error";
	return NULL;
}

/* Re-applies the highlight to the editor's text. */
static void
highlight(
	QueryView *view
){
	g_autoptr(GPtrArray) spans = NULL;
	g_autofree gchar *text = NULL;
	GtkTextIter start;
	GtkTextIter end;
	guint i;

	gtk_text_buffer_get_bounds(view->buffer, &start, &end);
	gtk_text_buffer_remove_all_tags(view->buffer, &start, &end);
	text = gtk_text_buffer_get_text(view->buffer, &start, &end, FALSE);
	spans = lattice_query_engine_highlight(lattice_app_get_query_engine(view->backend->app), text);
	for (i = 0; i < spans->len; i++)
	{
		LatticeQuerySpan *span = g_ptr_array_index(spans, i);
		const gchar *tag = tag_for(span->kind);
		GtkTextIter a;
		GtkTextIter b;

		if (tag == NULL || span->offset + span->length > strlen(text))
			continue;
		gtk_text_buffer_get_iter_at_offset(view->buffer, &a, (gint)g_utf8_pointer_to_offset(text, text + span->offset));
		gtk_text_buffer_get_iter_at_offset(view->buffer, &b,
		                                   (gint)g_utf8_pointer_to_offset(text, text + span->offset + span->length));
		gtk_text_buffer_apply_tag_by_name(view->buffer, tag, &a, &b);
	}
}

static void
on_buffer_changed(
	GtkTextBuffer *buffer,
	gpointer       user_data
){
	QueryView *view = user_data;
	g_autofree gchar *text = NULL;
	GtkTextIter start;
	GtkTextIter end;

	if (view->syncing)
		return;
	gtk_text_buffer_get_bounds(buffer, &start, &end);
	text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
	view->syncing = TRUE;
	lattice_query_pane_set_text(view->pane, text);
	view->syncing = FALSE;
	highlight(view);
}

/* One cell of the table: the row number in the item, the column in the factory. */
static void
on_cell_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	GtkWidget *label;

	(void)factory;
	(void)user_data;
	label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(label), 0);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 60);
	gtk_list_item_set_child(item, label);
}

static void
on_cell_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	QueryView *view = user_data;
	GtkStringObject *row = gtk_list_item_get_item(item);
	guint column = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(factory), "lattice-column"));
	guint r = (guint)g_ascii_strtoull(gtk_string_object_get_string(row), NULL, 10);
	const gchar *cell = view->shown != NULL ? lattice_query_result_get_cell(view->shown, r, column) : NULL;

	gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), cell != NULL ? cell : "");
	gtk_widget_set_tooltip_text(gtk_list_item_get_child(item), cell != NULL && strlen(cell) > 60 ? cell : NULL);
}

/* Rebuilds the table's columns and rows for @result. */
static void
show_result(
	QueryView          *view,
	LatticeQueryResult *result
){
	GListModel *columns;
	guint n;
	guint i;

	g_set_object(&view->shown, result);
	columns = gtk_column_view_get_columns(view->table);
	while (g_list_model_get_n_items(columns) > 0)
	{
		g_autoptr(GtkColumnViewColumn) column = g_list_model_get_item(columns, 0);

		gtk_column_view_remove_column(view->table, column);
	}
	g_list_store_remove_all(view->rows);
	if (result == NULL)
		return;
	for (i = 0; i < lattice_query_result_get_n_columns(result); i++)
	{
		GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
		g_autoptr(GtkColumnViewColumn) column = NULL;

		g_object_set_data(G_OBJECT(factory), "lattice-column", GUINT_TO_POINTER(i));
		g_signal_connect(factory, "setup", G_CALLBACK(on_cell_setup), view);
		g_signal_connect(factory, "bind", G_CALLBACK(on_cell_bind), view);
		column = gtk_column_view_column_new(lattice_query_result_get_column_name(result, i), factory);
		gtk_column_view_column_set_resizable(column, TRUE);
		gtk_column_view_append_column(view->table, column);
	}
	n = lattice_query_result_get_n_rows(result);
	for (i = 0; i < n; i++)
	{
		g_autofree gchar *number = g_strdup_printf("%u", i);
		g_autoptr(GtkStringObject) row = gtk_string_object_new(number);

		g_list_store_append(view->rows, row);
	}
}

/* The query's chart, drawn like a chart widget (lattice-gtk-chart.c). */
static void
draw_chart(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	QueryView *view = user_data;
	g_autoptr(LatticeWidgetData) data = NULL;

	if (view->shown == NULL || lattice_query_result_get_chart_kind(view->shown) == NULL)
		return;
	data = lattice_widget_data_new_from_query_result(view->shown, "chart");
	lattice_gtk_chart_draw(GTK_WIDGET(area), cr, width, height, data);
}

/* "Pin to dashboard": the query as an lql.query widget */
static void
on_pin_clicked(
	GtkButton *button,
	gpointer   user_data
){
	QueryView *view = user_data;
	g_autoptr(GError) error = NULL;

	(void)button;
	if (lattice_dashboard_pin_query(lattice_app_get_dashboard(view->backend->app), lattice_query_pane_get_text(view->pane),
	                                NULL, &error) == NULL)
		lattice_gtk_toast(view->backend, error->message);
	else
		lattice_gtk_toast(view->backend, "Pinned to the dashboard");
}

/* The pane's state into the widgets. */
static void
on_pane_changed(
	LatticeQueryPane *pane,
	gpointer          user_data
){
	QueryView *view = user_data;
	g_autofree gchar *status = lattice_query_pane_get_status(pane);
	LatticeQueryResult *result = lattice_query_pane_get_result(pane);
	const gchar *error = lattice_query_pane_get_error(pane);
	g_autofree gchar *text = NULL;
	GtkTextIter start;
	GtkTextIter end;

	gtk_label_set_text(GTK_LABEL(view->status), status);
	gtk_label_set_text(GTK_LABEL(view->error), error != NULL ? error : "");
	gtk_widget_set_visible(view->error, error != NULL);
	/* the text changed from the model (history, a saved query) */
	gtk_text_buffer_get_bounds(view->buffer, &start, &end);
	text = gtk_text_buffer_get_text(view->buffer, &start, &end, FALSE);
	if (!view->syncing && g_strcmp0(text, lattice_query_pane_get_text(pane)) != 0)
	{
		view->syncing = TRUE;
		gtk_text_buffer_set_text(view->buffer, lattice_query_pane_get_text(pane), -1);
		view->syncing = FALSE;
		highlight(view);
	}
	if (result != view->shown)
	{
		show_result(view, result);
		gtk_widget_set_visible(view->chart, result != NULL && lattice_query_result_get_chart_kind(result) != NULL);
		gtk_widget_queue_draw(view->chart);
	}
	gtk_stack_set_visible_child_name(GTK_STACK(view->stack),
	                                 result != NULL && lattice_query_result_get_n_rows(result) > 0 ? "table" : "empty");
}

/* A row chosen: a message jumps (the dialog closes); other rows nothing. */
static void
on_row_activate(
	GtkColumnView *table,
	guint          position,
	gpointer       user_data
){
	QueryView *view = user_data;
	const gchar *room_id;
	const gchar *event_id;
	gint ts;
	gdouble seconds = 0;

	(void)table;
	if (view->shown == NULL)
		return;
	room_id = lattice_query_result_get_row_room_id(view->shown, position);
	event_id = lattice_query_result_get_row_event_id(view->shown, position);
	if (room_id == NULL || event_id == NULL)
		return;
	ts = lattice_query_result_find_column(view->shown, "ts");
	if (ts >= 0)
		lattice_query_result_get_number(view->shown, position, (guint)ts, &seconds);
	lattice_gtk_query_jump(view->backend, room_id, event_id, (gint64)(seconds * 1000));
	adw_dialog_close(view->dialog);
}

/* Tab: the first completion at the cursor. */
static void
complete(
	QueryView *view
){
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *applied = NULL;
	GtkTextIter start;
	GtkTextIter end;
	GtkTextIter cursor;
	guint byte_cursor = 0;
	gint offset;

	gtk_text_buffer_get_bounds(view->buffer, &start, &end);
	text = gtk_text_buffer_get_text(view->buffer, &start, &end, FALSE);
	gtk_text_buffer_get_iter_at_mark(view->buffer, &cursor, gtk_text_buffer_get_insert(view->buffer));
	offset = gtk_text_iter_get_offset(&cursor);
	byte_cursor = (guint)(g_utf8_offset_to_pointer(text, offset) - text);
	found = lattice_query_engine_complete(lattice_app_get_query_engine(view->backend->app), text, byte_cursor);
	if (found->len == 0)
		return;
	applied = lattice_query_completion_apply(g_ptr_array_index(found, 0), text, &byte_cursor);
	gtk_text_buffer_set_text(view->buffer, applied, -1);
	gtk_text_buffer_get_iter_at_offset(view->buffer, &cursor, (gint)g_utf8_pointer_to_offset(applied, applied + byte_cursor));
	gtk_text_buffer_place_cursor(view->buffer, &cursor);
}

static void
on_save_response(
	AdwAlertDialog *alert,
	const gchar    *response,
	gpointer        user_data
){
	QueryView *view = user_data;
	GtkWidget *entry = adw_alert_dialog_get_extra_child(alert);
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(response, "save") != 0)
		return;
	if (lattice_query_pane_save(view->pane, gtk_editable_get_text(GTK_EDITABLE(entry)), &error))
		gtk_label_set_text(GTK_LABEL(view->status), "Saved (search.saved): SPC s h or M-x saved-queries lists it");
	else
		gtk_label_set_text(GTK_LABEL(view->status), error->message);
}

/* Ctrl+S: a name, then search.saved. */
static void
save(
	QueryView *view
){
	AdwDialog *alert;
	GtkWidget *entry;

	alert = adw_alert_dialog_new("Save query", "Saved queries are in search.saved and SPC s h.");
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Name");
	gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(alert), entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(alert), "cancel", "Cancel", "save", "Save", NULL);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(alert), "save");
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(alert), "save", ADW_RESPONSE_SUGGESTED);
	g_signal_connect(alert, "response", G_CALLBACK(on_save_response), view);
	adw_dialog_present(alert, GTK_WIDGET(view->dialog));
}

static void
on_folder_response(
	AdwAlertDialog *alert,
	const gchar    *response,
	gpointer        user_data
){
	QueryView *view = user_data;
	GtkWidget *entry = adw_alert_dialog_get_extra_child(alert);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	LatticeSmartFolder *folder;

	if (g_strcmp0(response, "save") != 0 || view->backend == NULL)
		return;
	folder = lattice_smart_folders_add(lattice_app_get_smart_folders(view->backend->app),
	                                   gtk_editable_get_text(GTK_EDITABLE(entry)),
	                                   lattice_query_pane_get_text(view->pane), &error);
	if (folder == NULL)
	{
		gtk_label_set_text(GTK_LABEL(view->status), error->message);
		return;
	}
	text = g_strdup_printf("Smart folder \xe2\x80\x9c%s\xe2\x80\x9d added to the room list",
	                       lattice_smart_folder_get_name(folder));
	gtk_label_set_text(GTK_LABEL(view->status), text);
}

/* C-c C-f: a name, then a smart folder of this query (checked first). */
static void
save_as_folder(
	QueryView *view
){
	g_autoptr(GError) error = NULL;
	AdwDialog *alert;
	GtkWidget *entry;

	if (view->backend == NULL)
		return;
	if (!lattice_smart_folders_check_query(lattice_app_get_smart_folders(view->backend->app),
	                                       lattice_query_pane_get_text(view->pane), &error))
	{
		gtk_label_set_text(GTK_LABEL(view->status), error->message);
		return;
	}
	alert = adw_alert_dialog_new("Save as smart folder",
	                             "The folder shows in the room list with its new matches, on every device.");
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Name");
	gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(alert), entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(alert), "cancel", "Cancel", "save", "Save", NULL);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(alert), "save");
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(alert), "save", ADW_RESPONSE_SUGGESTED);
	g_signal_connect(alert, "response", G_CALLBACK(on_folder_response), view);
	adw_dialog_present(alert, GTK_WIDGET(view->dialog));
}

static gboolean
on_editor_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	QueryView *view = user_data;

	(void)controller;
	(void)keycode;
	/* C-c C-f (or C-c f): save as a smart folder; C-c then anything else
	 * is that key as usual */
	if (view->prefix_c)
	{
		if (keyval == GDK_KEY_Control_L || keyval == GDK_KEY_Control_R)
			return FALSE;
		view->prefix_c = FALSE;
		if (keyval == GDK_KEY_f || keyval == GDK_KEY_F)
		{
			save_as_folder(view);
			return TRUE;
		}
	}
	if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_c && !gtk_text_buffer_get_has_selection(view->buffer))
	{
		view->prefix_c = TRUE;
		gtk_label_set_text(GTK_LABEL(view->status), "C-c-  (C-f: save as a smart folder)");
		return TRUE;
	}
	if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && !(state & GDK_SHIFT_MASK))
	{
		lattice_query_pane_run(view->pane);
		return TRUE;
	}
	if ((state & GDK_ALT_MASK) && keyval == GDK_KEY_p)
	{
		lattice_query_pane_history_previous(view->pane);
		return TRUE;
	}
	if ((state & GDK_ALT_MASK) && keyval == GDK_KEY_n)
	{
		lattice_query_pane_history_next(view->pane);
		return TRUE;
	}
	if (keyval == GDK_KEY_Tab)
	{
		complete(view);
		return TRUE;
	}
	if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_s)
	{
		save(view);
		return TRUE;
	}
	if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_g)
	{
		lattice_query_pane_cancel(view->pane);
		return TRUE;
	}
	if (keyval == GDK_KEY_Down && view->shown != NULL && lattice_query_result_get_n_rows(view->shown) > 0)
	{
		gtk_widget_grab_focus(GTK_WIDGET(view->table));
		return TRUE;
	}
	return FALSE;
}

/* Ctrl+C on the table: the selected row, tab-separated. */
static gboolean
on_table_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	QueryView *view = user_data;
	g_autofree gchar *row = NULL;

	(void)controller;
	(void)keycode;
	if (!((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_c) && keyval != GDK_KEY_y)
		return FALSE;
	row = lattice_query_pane_copy_row(view->pane, (gint)gtk_single_selection_get_selected(view->selection));
	if (row == NULL)
		return FALSE;
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(view->table)), row);
	gtk_label_set_text(GTK_LABEL(view->status), "Row copied");
	return TRUE;
}

/**
 * open_query:
 * @self: the backend
 * @query: (nullable): the query to show; run at once when not empty
 *
 * Opens the query pane (C-c q, a saved or past query, RET on a summary).
 */
static void
open_query(
	LatticeGtkBackend *self,
	const gchar       *query,
	gboolean           at_once
){
	QueryView *view;
	GtkWidget *toolbar;
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *empty;
	GtkWidget *editor_frame;
	GtkWidget *run;
	GtkWidget *header;
	GtkEventController *keys;

	view = g_new0(QueryView, 1);
	view->backend = self;
	view->pane = lattice_query_pane_new(lattice_app_get_query_engine(self->app));
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Query");
	adw_dialog_set_content_width(view->dialog, 980);
	adw_dialog_set_content_height(view->dialog, 640);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-query-view", view, query_view_free);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_bottom(box, 12);

	/* the editor: monospace, highlighted, a few lines high */
	view->editor = GTK_TEXT_VIEW(gtk_text_view_new());
	view->buffer = gtk_text_view_get_buffer(view->editor);
	make_tags(view->buffer);
	gtk_text_view_set_monospace(view->editor, TRUE);
	gtk_text_view_set_wrap_mode(view->editor, GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(view->editor, 6);
	gtk_text_view_set_bottom_margin(view->editor, 6);
	gtk_text_view_set_left_margin(view->editor, 8);
	gtk_text_view_set_right_margin(view->editor, 8);
	gtk_widget_add_css_class(GTK_WIDGET(view->editor), "card");
	g_signal_connect(view->buffer, "changed", G_CALLBACK(on_buffer_changed), view);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_editor_key), view);
	gtk_widget_add_controller(GTK_WIDGET(view->editor), keys);
	editor_frame = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(editor_frame), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(editor_frame), 64);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(editor_frame), 160);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(editor_frame), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(editor_frame), GTK_WIDGET(view->editor));
	gtk_box_append(GTK_BOX(box), editor_frame);

	view->status = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(view->status), 0);
	gtk_label_set_ellipsize(GTK_LABEL(view->status), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(view->status, "dim-label");
	gtk_box_append(GTK_BOX(box), view->status);
	/* the smoke test reads the pane's status (weak: the dialog owns it) */
	if (self->query_status != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->query_status), (gpointer *)&self->query_status);
	self->query_status = view->status;
	g_object_add_weak_pointer(G_OBJECT(view->status), (gpointer *)&self->query_status);
	view->error = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(view->error), 0);
	gtk_label_set_selectable(GTK_LABEL(view->error), TRUE);
	gtk_widget_add_css_class(view->error, "monospace");
	gtk_widget_add_css_class(view->error, "error");
	gtk_widget_set_visible(view->error, FALSE);
	gtk_box_append(GTK_BOX(box), view->error);

	view->chart = gtk_drawing_area_new();
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(view->chart), 180);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(view->chart), draw_chart, view, NULL);
	gtk_widget_set_visible(view->chart, FALSE);
	gtk_box_append(GTK_BOX(box), view->chart);

	/* the table */
	view->rows = g_list_store_new(GTK_TYPE_STRING_OBJECT);
	view->selection = gtk_single_selection_new(G_LIST_MODEL(g_object_ref(view->rows)));
	view->table = GTK_COLUMN_VIEW(gtk_column_view_new(GTK_SELECTION_MODEL(view->selection)));
	gtk_column_view_set_show_column_separators(view->table, TRUE);
	gtk_column_view_set_reorderable(view->table, TRUE);
	gtk_widget_add_css_class(GTK_WIDGET(view->table), "data-table");
	g_signal_connect(view->table, "activate", G_CALLBACK(on_row_activate), view);
	keys = gtk_event_controller_key_new();
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_table_key), view);
	gtk_widget_add_controller(GTK_WIDGET(view->table), keys);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(view->table));
	gtk_widget_set_vexpand(scroller, TRUE);
	empty = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty), "system-search-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(empty), "Search your history");
	adw_status_page_set_description(ADW_STATUS_PAGE(empty),
	                                "Words (from:alice in:room has:image since:7d), or LQL:\n"
	                                "attachments | filter kind == \"image\" | sort size DESC\n"
	                                "messages | summarize n = count(), by: {sender_name} | sort n DESC");
	gtk_widget_add_css_class(empty, "compact");
	view->stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(view->stack), scroller, "table");
	gtk_stack_add_named(GTK_STACK(view->stack), empty, "empty");
	gtk_stack_set_visible_child_name(GTK_STACK(view->stack), "empty");
	gtk_widget_set_vexpand(view->stack, TRUE);
	gtk_box_append(GTK_BOX(box), view->stack);

	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	run = gtk_button_new_with_label("Run");
	gtk_widget_add_css_class(run, "suggested-action");
	g_signal_connect_swapped(run, "clicked", G_CALLBACK(lattice_query_pane_run), view->pane);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), run);
	{
		/* the query as a widget on the active dashboard */
		GtkWidget *pin = gtk_button_new_from_icon_name("view-pin-symbolic");

		/* an icon: the words pushed the close button off a phone */
		gtk_widget_set_tooltip_text(pin, "Pin to dashboard");
		g_signal_connect(pin, "clicked", G_CALLBACK(on_pin_clicked), view);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), pin);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
	adw_dialog_set_child(view->dialog, toolbar);
	adw_dialog_set_focus(view->dialog, GTK_WIDGET(view->editor));

	view->changed_id = g_signal_connect(view->pane, "changed", G_CALLBACK(on_pane_changed), view);
	lattice_query_pane_set_text(view->pane, query);
	on_pane_changed(view->pane, view);
	if (at_once && query != NULL && *query != '\0')
		lattice_query_pane_run(view->pane);
	adw_dialog_present(view->dialog, self->window);
}

/* @query is run at once; NULL or "" opens an empty pane. */
void
lattice_gtk_query_open(
	LatticeGtkBackend *self,
	const gchar       *query
){
	open_query(self, query, TRUE);
}

/* One that a model wrote: the user reads it first, and runs it. */
void
lattice_gtk_query_propose(
	LatticeGtkBackend *self,
	const gchar       *query
){
	open_query(self, query, FALSE);
}

/*
 * lattice_gtk_query_running:
 * @self: the backend
 *
 * Whether the open query pane (if any) still runs its query: make
 * gui-smoke waits for its result rather than a fixed delay.
 *
 * Returns: TRUE while the open pane's query runs
 */
gboolean
lattice_gtk_query_running(
	LatticeGtkBackend *self
){
	GtkWidget *dialog;
	QueryView *view;

	if (self->query_status == NULL)
		return FALSE;
	dialog = gtk_widget_get_ancestor(self->query_status, ADW_TYPE_DIALOG);
	view = dialog != NULL ? g_object_get_data(G_OBJECT(dialog), "lattice-query-view") : NULL;
	return view != NULL && lattice_query_pane_get_state(view->pane) == LATTICE_QUERY_PANE_RUNNING;
}
