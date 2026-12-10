/* lattice-dashboard.c - dashboards and room sidebar widgets, synced
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The layout of every widget the user placed:
 *
 *   - dashboards (LatticeDashboardBoard): a name, a grid of 1 to 12
 *     columns, and widgets placed on it; one is active (the home screen
 *     shows it);
 *   - room sidebar widgets: some for every room, some for one room.  A
 *     sidebar widget is stored once (a "template") and made into a widget
 *     per room on demand, given that room (lattice_dashboard_get_room_
 *     widgets()); a widget for every room edited in one room changes in
 *     all of them.
 *
 * Storage.  For a signed-in account the layout is account data
 * (org.lattice.dashboard, LATTICE_DASHBOARD_EVENT), so every device of
 * the account shows the same dashboards.  Changes are saved half a
 * second after the last edit (one write for a drag), and a layout that
 * arrives from another device replaces this one unless an edit of ours is
 * still waiting to be saved (the last writer wins).  The offline demo, and
 * a dashboard made with lattice_dashboard_new(), keep the layout in
 * memory.  With nothing stored yet, the default layout is shown and only
 * stored once the user changes it.
 *
 * The stored layout is untrusted (another client of the account, or a
 * homeserver, may have written it).  Reading it:
 *
 *   - the text is at most LATTICE_DASHBOARD_JSON_MAX bytes and nested at
 *     most a few levels; a newer format (version above
 *     LATTICE_DASHBOARD_VERSION) is not read, and nothing is written over
 *     it from this device;
 *   - every id, type id, room id, name, title, setting, size and count is
 *     checked, and an entry that fails is skipped (the rest survive);
 *   - settings are checked again by the widget's type when it binds; a
 *     widget whose type is unknown here stays, UNAVAILABLE, and is written
 *     back unchanged.
 *
 * The grid.  Widgets never overlap: after every load, add, move and resize
 * the board is packed (the widget just moved keeps its place, the others
 * move down until they fit).
 */

#include "lattice.h"
#include "widget/lattice-widget-private.h"
#include "core/lattice-app-groups-private.h"
#include "account/lattice-account-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* the deepest nesting a stored layout has (a widget's config is 5 deep) */
#define LAYOUT_MAX_DEPTH (8)

/* the farthest row a widget may sit on */
#define LAYOUT_MAX_ROW (1023)

/* milliseconds after the last edit before the layout is written */
#define SAVE_DELAY_MS (500)

/* ── a stored sidebar widget ─────────────────────────────────────────── */

typedef struct
{
	gchar      *id;
	gchar      *type_id;
	gchar      *title;        /* nullable */
	GHashTable *config;       /* utf8 -> utf8 */
	guint       refresh;
	gboolean    own_refresh;
} Template;

static void
template_free(
	gpointer data
){
	Template *t = data;

	g_free(t->id);
	g_free(t->type_id);
	g_free(t->title);
	g_hash_table_unref(t->config);
	g_free(t);
}

static GHashTable *
string_table_new(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

static GHashTable *
string_table_copy(
	GHashTable *table
){
	GHashTable *copy = string_table_new();
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (table == NULL)
		return copy;
	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, &key, &value))
		g_hash_table_insert(copy, g_strdup(key), g_strdup(value));
	return copy;
}

/* ── the objects ─────────────────────────────────────────────────────── */

struct _LatticeDashboardBoard
{
	GObject           parent_instance;
	LatticeDashboard *dashboard;  /* weak: the dashboard owns the board */
	gchar            *id;
	gchar            *name;
	guint             columns;
	GListStore       *widgets;    /* LatticeWidgetInstance */
};

struct _LatticeDashboard
{
	GObject                parent_instance;
	LatticeApp            *app;            /* weak, nullable */
	LatticeWidgetRegistry *registry;       /* ref */
	GListStore            *boards;         /* LatticeDashboardBoard */
	gchar                 *active;
	GPtrArray             *every_room;     /* Template */
	GHashTable            *room_templates; /* room id -> GPtrArray of Template */
	GHashTable            *room_lists;     /* room id -> GListStore of LatticeWidgetInstance */
	guint                  quiet;          /* > 0 while loading: edits are not saved */
	gboolean               dirty;          /* an edit not saved yet */
	gboolean               newer;          /* the stored layout is a newer format: never write */
	guint                  save_id;
	MatrixClient          *client;         /* ref, the account's; NULL: memory only */
	gulong                 account_data_id;
	gulong                 active_account_id;
	gulong                 rooms_changed_id;
	gchar                 *last_written;   /* our last write, to ignore its echo */
};

enum
{
	BOARD_SIGNAL_CHANGED,
	BOARD_N_SIGNALS
};

static guint board_signals[BOARD_N_SIGNALS];

enum
{
	SIGNAL_CHANGED,
	SIGNAL_ROOM_WIDGETS_CHANGED,
	SIGNAL_SAVE_FAILED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeDashboardBoard, lattice_dashboard_board, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE(LatticeDashboard, lattice_dashboard, G_TYPE_OBJECT)

static void schedule_save(LatticeDashboard *self);
static void on_widget_settings_changed(LatticeWidgetInstance *widget, gpointer user_data);
static void rebuild_room_lists(LatticeDashboard *self);
static void show_default(LatticeDashboard *self);

/* ── names and ids ───────────────────────────────────────────────────── */

/* a dashboard id: [a-z0-9_-], 1..32 */
static gboolean
valid_board_id(
	const gchar *id
){
	const gchar *p;
	gsize len = id != NULL ? strlen(id) : 0;

	if (len == 0 || len > 32)
		return FALSE;
	for (p = id; *p != '\0'; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_' && *p != '-')
			return FALSE;
	}
	return TRUE;
}

/* @text as one line of at most @max bytes, trimmed; NULL when blank */
static gchar *
clean_name(
	const gchar *text,
	gsize        max
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	g_strstrip(valid);
	if (valid[0] == '\0')
		return NULL;
	out = g_string_new(NULL);
	for (p = valid; *p != '\0' && out->len + 6 <= max; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(out, g_unichar_iscntrl(c) ? ' ' : c);
	}
	return g_string_free(out, FALSE);
}

/* a board id from a name, made unique among the boards */
static gchar *
new_board_id(
	LatticeDashboard *self,
	const gchar      *name
){
	GString *base = g_string_new(NULL);
	g_autofree gchar *base_id = NULL;
	gchar *id;
	const gchar *p;
	guint n = 2;

	for (p = name; *p != '\0' && base->len < 24; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(base, g_ascii_tolower(*p));
		else if (base->len > 0 && base->str[base->len - 1] != '-')
			g_string_append_c(base, '-');
	}
	while (base->len > 0 && base->str[base->len - 1] == '-')
		g_string_truncate(base, base->len - 1);
	if (base->len == 0)
		g_string_append(base, "board");
	base_id = g_string_free(base, FALSE);
	id = g_strdup(base_id);
	while (lattice_dashboard_lookup_board(self, id) != NULL)
	{
		g_free(id);
		id = g_strdup_printf("%s-%u", base_id, n++);
	}
	return id;
}

/* ── LatticeDashboardBoard ───────────────────────────────────────────── */

static void
board_emit_changed(
	LatticeDashboardBoard *self
){
	g_signal_emit(self, board_signals[BOARD_SIGNAL_CHANGED], 0);
	if (self->dashboard != NULL)
		schedule_save(self->dashboard);
}

static void
lattice_dashboard_board_dispose(
	GObject *object
){
	LatticeDashboardBoard *self = LATTICE_DASHBOARD_BOARD(object);
	guint n = self->widgets != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->widgets)) : 0;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);

		g_signal_handlers_disconnect_by_data(w, self);
	}
	g_clear_object(&self->widgets);
	G_OBJECT_CLASS(lattice_dashboard_board_parent_class)->dispose(object);
}

static void
lattice_dashboard_board_finalize(
	GObject *object
){
	LatticeDashboardBoard *self = LATTICE_DASHBOARD_BOARD(object);

	g_free(self->id);
	g_free(self->name);
	G_OBJECT_CLASS(lattice_dashboard_board_parent_class)->finalize(object);
}

static void
lattice_dashboard_board_class_init(
	LatticeDashboardBoardClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_dashboard_board_dispose;
	object_class->finalize = lattice_dashboard_board_finalize;

	/**
	 * LatticeDashboardBoard::changed:
	 * @self: the dashboard
	 *
	 * Its name, columns or widgets changed, or a widget moved: lay the
	 * grid out again.
	 */
	board_signals[BOARD_SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                                   NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_dashboard_board_init(
	LatticeDashboardBoard *self
){
	self->widgets = g_list_store_new(LATTICE_TYPE_WIDGET_INSTANCE);
	self->columns = 4;
}

static LatticeDashboardBoard *
board_new(
	LatticeDashboard *dashboard,
	const gchar      *id,
	const gchar      *name,
	guint             columns
){
	LatticeDashboardBoard *self = g_object_new(LATTICE_TYPE_DASHBOARD_BOARD, NULL);

	self->dashboard = dashboard;
	self->id = g_strdup(id);
	self->name = clean_name(name, LATTICE_DASHBOARD_NAME_MAX);
	if (self->name == NULL)
		self->name = g_strdup(id);
	self->columns = CLAMP(columns, 1, LATTICE_DASHBOARD_MAX_COLUMNS);
	return self;
}

/* the widget's index on the board, or -1 */
static gint
board_find(
	LatticeDashboardBoard *self,
	const gchar           *widget_id
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->widgets));
	guint i;

	for (i = 0; widget_id != NULL && i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);

		if (strcmp(lattice_widget_instance_get_id(w), widget_id) == 0)
			return (gint)i;
	}
	return -1;
}

typedef struct
{
	LatticeWidgetInstance *widget;
	guint                  column;
	guint                  row;
	guint                  width;
	guint                  height;
	gboolean               first;
} Slot;

/* top to bottom, left to right; the widget being moved first of all */
static gint
compare_slots(
	gconstpointer a,
	gconstpointer b
){
	const Slot *sa = a;
	const Slot *sb = b;

	if (sa->first != sb->first)
		return sa->first ? -1 : 1;
	if (sa->row != sb->row)
		return sa->row < sb->row ? -1 : 1;
	if (sa->column != sb->column)
		return sa->column < sb->column ? -1 : 1;
	return 0;
}

/* whether a @width x @height block at (@column, @row) is free in @taken */
static gboolean
block_free(
	GHashTable *taken,
	guint       columns,
	guint       column,
	guint       row,
	guint       width,
	guint       height
){
	guint r;
	guint c;

	for (r = row; r < row + height; r++)
	{
		for (c = column; c < column + width; c++)
		{
			if (g_hash_table_contains(taken, GUINT_TO_POINTER(r * columns + c + 1)))
				return FALSE;
		}
	}
	return TRUE;
}

static void
block_take(
	GHashTable *taken,
	guint       columns,
	guint       column,
	guint       row,
	guint       width,
	guint       height
){
	guint r;
	guint c;

	for (r = row; r < row + height; r++)
		for (c = column; c < column + width; c++)
			g_hash_table_add(taken, GUINT_TO_POINTER(r * columns + c + 1));
}

/*
 * board_pack:
 *
 * Lays the board out so no two widgets overlap: in reading order (with
 * @first, the widget just moved or resized, placed before all others),
 * each widget is narrowed to the grid, kept in its columns, and moved
 * down until its block is free.  Returns whether anything moved.
 */
static gboolean
board_pack(
	LatticeDashboardBoard *self,
	LatticeWidgetInstance *first
){
	g_autoptr(GHashTable) taken = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_autoptr(GArray) slots = g_array_new(FALSE, TRUE, sizeof(Slot));
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->widgets));
	gboolean moved = FALSE;
	guint i;

	for (i = 0; i < n; i++)
	{
		Slot slot = { 0 };

		slot.widget = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);
		lattice_widget_instance_get_geometry(slot.widget, &slot.column, &slot.row, &slot.width, &slot.height);
		slot.first = slot.widget == first;
		g_array_append_val(slots, slot);
	}
	g_array_sort(slots, compare_slots);
	for (i = 0; i < slots->len; i++)
	{
		Slot *s = &g_array_index(slots, Slot, i);
		guint width = MIN(s->width, self->columns);
		guint column = MIN(s->column, self->columns - width);
		guint row = MIN(s->row, LAYOUT_MAX_ROW);

		while (row < LAYOUT_MAX_ROW && !block_free(taken, self->columns, column, row, width, s->height))
			row++;
		block_take(taken, self->columns, column, row, width, s->height);
		if (column != s->column || row != s->row || width != s->width)
		{
			lattice_widget_instance_set_geometry(s->widget, column, row, width, s->height);
			moved = TRUE;
		}
		g_object_unref(s->widget);
	}
	return moved;
}

/* the first free place for a @width x @height block, top to bottom */
static void
board_first_free(
	LatticeDashboardBoard *self,
	guint                  width,
	guint                  height,
	guint                 *column,
	guint                 *row
){
	g_autoptr(GHashTable) taken = g_hash_table_new(g_direct_hash, g_direct_equal);
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->widgets));
	guint r;
	guint c;
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);
		guint wc;
		guint wr;
		guint ww;
		guint wh;

		lattice_widget_instance_get_geometry(w, &wc, &wr, &ww, &wh);
		block_take(taken, self->columns, wc, wr, MIN(ww, self->columns), wh);
	}
	width = MIN(width, self->columns);
	for (r = 0; r <= LAYOUT_MAX_ROW; r++)
	{
		for (c = 0; c + width <= self->columns; c++)
		{
			if (block_free(taken, self->columns, c, r, width, height))
			{
				*column = c;
				*row = r;
				return;
			}
		}
	}
	*column = 0;
	*row = LAYOUT_MAX_ROW;
}

static void
board_watch(
	LatticeDashboardBoard *self,
	LatticeWidgetInstance *widget
){
	g_signal_connect(widget, "settings-changed", G_CALLBACK(on_widget_settings_changed), self);
}

/**
 * lattice_dashboard_board_get_id:
 * @self: a #LatticeDashboardBoard
 *
 * Returns: the dashboard's id
 */
const gchar *
lattice_dashboard_board_get_id(
	LatticeDashboardBoard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), NULL);
	return self->id;
}

/**
 * lattice_dashboard_board_get_name:
 * @self: a #LatticeDashboardBoard
 *
 * Returns: the dashboard's name
 */
const gchar *
lattice_dashboard_board_get_name(
	LatticeDashboardBoard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), NULL);
	return self->name;
}

/**
 * lattice_dashboard_board_rename:
 * @self: a #LatticeDashboardBoard
 * @name: the new name (one line, at most %LATTICE_DASHBOARD_NAME_MAX
 *   bytes)
 * @error: return location for a #GError, or %NULL
 *
 * Renames the dashboard; a blank or too long name is
 * %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_dashboard_board_rename(
	LatticeDashboardBoard  *self,
	const gchar            *name,
	GError                **error
){
	g_autofree gchar *clean = NULL;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), FALSE);
	clean = name != NULL && strlen(name) <= LATTICE_DASHBOARD_NAME_MAX ? clean_name(name, LATTICE_DASHBOARD_NAME_MAX)
	                                                                   : NULL;
	if (clean == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a dashboard name is one line of 1 to %u bytes",
		            LATTICE_DASHBOARD_NAME_MAX);
		return FALSE;
	}
	g_free(self->name);
	self->name = g_steal_pointer(&clean);
	board_emit_changed(self);
	if (self->dashboard != NULL)
		g_signal_emit(self->dashboard, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/**
 * lattice_dashboard_board_get_columns:
 * @self: a #LatticeDashboardBoard
 *
 * Returns: the grid's columns
 */
guint
lattice_dashboard_board_get_columns(
	LatticeDashboardBoard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), 1);
	return self->columns;
}

/**
 * lattice_dashboard_board_set_columns:
 * @self: a #LatticeDashboardBoard
 * @columns: grid columns (1 .. %LATTICE_DASHBOARD_MAX_COLUMNS)
 *
 * Changes the grid's width; widgets are narrowed and moved to fit.
 */
void
lattice_dashboard_board_set_columns(
	LatticeDashboardBoard *self,
	guint                  columns
){
	g_return_if_fail(LATTICE_IS_DASHBOARD_BOARD(self));
	columns = CLAMP(columns, 1, LATTICE_DASHBOARD_MAX_COLUMNS);
	if (columns == self->columns)
		return;
	self->columns = columns;
	board_pack(self, NULL);
	board_emit_changed(self);
}

/**
 * lattice_dashboard_board_get_widgets:
 * @self: a #LatticeDashboardBoard
 *
 * Returns: (transfer none): a #GListModel of #LatticeWidgetInstance, in
 *   the order they were added
 */
GListModel *
lattice_dashboard_board_get_widgets(
	LatticeDashboardBoard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), NULL);
	return G_LIST_MODEL(self->widgets);
}

/**
 * lattice_dashboard_board_lookup:
 * @self: a #LatticeDashboardBoard
 * @widget_id: a widget id
 *
 * Returns: (transfer none) (nullable): the widget, or %NULL
 */
LatticeWidgetInstance *
lattice_dashboard_board_lookup(
	LatticeDashboardBoard *self,
	const gchar           *widget_id
){
	gint i;
	LatticeWidgetInstance *w;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), NULL);
	i = board_find(self, widget_id);
	if (i < 0)
		return NULL;
	w = g_list_model_get_item(G_LIST_MODEL(self->widgets), (guint)i);
	g_object_unref(w);  /* the store keeps it */
	return w;
}

/**
 * lattice_dashboard_board_get_n_rows:
 * @self: a #LatticeDashboardBoard
 *
 * Returns: the rows the widgets take (the bottom of the lowest one)
 */
guint
lattice_dashboard_board_get_n_rows(
	LatticeDashboardBoard *self
){
	guint n;
	guint rows = 0;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), 0);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->widgets));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);
		guint row;
		guint height;

		lattice_widget_instance_get_geometry(w, NULL, &row, NULL, &height);
		rows = MAX(rows, row + height);
	}
	return rows;
}

/**
 * lattice_dashboard_board_add:
 * @self: a #LatticeDashboardBoard
 * @widget: a dashboard widget (no room), not on a board yet
 * @error: return location for a #GError, or %NULL
 *
 * Places a widget in the first free spot that fits its size.  A widget
 * with a room, one with an id already on the board, or a board already
 * holding %LATTICE_DASHBOARD_MAX_WIDGETS is %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_dashboard_board_add(
	LatticeDashboardBoard  *self,
	LatticeWidgetInstance  *widget,
	GError                **error
){
	guint column;
	guint row;
	guint width;
	guint height;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(widget), FALSE);
	if (lattice_widget_instance_get_room_id(widget) != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a room's widget cannot go on a dashboard");
		return FALSE;
	}
	if (board_find(self, lattice_widget_instance_get_id(widget)) >= 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the widget is already on this dashboard");
		return FALSE;
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->widgets)) >= LATTICE_DASHBOARD_MAX_WIDGETS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a dashboard holds at most %u widgets",
		            LATTICE_DASHBOARD_MAX_WIDGETS);
		return FALSE;
	}
	lattice_widget_instance_get_geometry(widget, NULL, NULL, &width, &height);
	board_first_free(self, width, height, &column, &row);
	lattice_widget_instance_set_geometry(widget, column, row, MIN(width, self->columns), height);
	g_list_store_append(self->widgets, widget);
	board_watch(self, widget);
	board_emit_changed(self);
	return TRUE;
}

/**
 * lattice_dashboard_board_remove:
 * @self: a #LatticeDashboardBoard
 * @widget_id: a widget on it
 *
 * Takes a widget off the dashboard.
 *
 * Returns: %TRUE if it was there
 */
gboolean
lattice_dashboard_board_remove(
	LatticeDashboardBoard *self,
	const gchar           *widget_id
){
	g_autoptr(LatticeWidgetInstance) w = NULL;
	gint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), FALSE);
	i = board_find(self, widget_id);
	if (i < 0)
		return FALSE;
	w = g_list_model_get_item(G_LIST_MODEL(self->widgets), (guint)i);
	g_signal_handlers_disconnect_by_data(w, self);
	lattice_widget_instance_set_visible(w, FALSE);
	g_list_store_remove(self->widgets, (guint)i);
	board_emit_changed(self);
	return TRUE;
}

/**
 * lattice_dashboard_board_move:
 * @self: a #LatticeDashboardBoard
 * @widget_id: a widget on it
 * @column: the new first column
 * @row: the new first row
 *
 * Moves a widget (kept inside the grid); widgets in the way move down.
 *
 * Returns: %TRUE if it was there
 */
gboolean
lattice_dashboard_board_move(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	guint                  column,
	guint                  row
){
	LatticeWidgetInstance *w;
	guint width;
	guint height;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), FALSE);
	w = lattice_dashboard_board_lookup(self, widget_id);
	if (w == NULL)
		return FALSE;
	lattice_widget_instance_get_geometry(w, NULL, NULL, &width, &height);
	width = MIN(width, self->columns);
	lattice_widget_instance_set_geometry(w, MIN(column, self->columns - width), MIN(row, LAYOUT_MAX_ROW), width,
	                                     height);
	board_pack(self, w);
	board_emit_changed(self);
	return TRUE;
}

/**
 * lattice_dashboard_board_resize:
 * @self: a #LatticeDashboardBoard
 * @widget_id: a widget on it
 * @width: columns (1 .. the grid's columns)
 * @height: rows (1 .. %LATTICE_WIDGET_MAX_SPAN)
 *
 * Resizes a widget; widgets in the way move down.
 *
 * Returns: %TRUE if it was there
 */
gboolean
lattice_dashboard_board_resize(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	guint                  width,
	guint                  height
){
	LatticeWidgetInstance *w;
	guint column;
	guint row;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), FALSE);
	w = lattice_dashboard_board_lookup(self, widget_id);
	if (w == NULL)
		return FALSE;
	lattice_widget_instance_get_geometry(w, &column, &row, NULL, NULL);
	width = CLAMP(width, 1, self->columns);
	height = CLAMP(height, 1, LATTICE_WIDGET_MAX_SPAN);
	lattice_widget_instance_set_geometry(w, MIN(column, self->columns - width), row, width, height);
	board_pack(self, w);
	board_emit_changed(self);
	return TRUE;
}

/**
 * lattice_dashboard_board_find_neighbour:
 * @self: a #LatticeDashboardBoard
 * @widget_id: (nullable): the widget the cursor is on; %NULL for none
 * @dx: -1 left, 1 right, 0 neither
 * @dy: -1 up, 1 down, 0 neither
 *
 * The widget to move the keyboard cursor to (h, j, k, l): the nearest one
 * whose centre lies in that direction, nearer along the direction counting
 * more than sideways.  With no @widget_id, the top-left widget.
 *
 * Returns: (transfer none) (nullable): the widget, or %NULL when there is
 *   none that way
 */
LatticeWidgetInstance *
lattice_dashboard_board_find_neighbour(
	LatticeDashboardBoard *self,
	const gchar           *widget_id,
	gint                   dx,
	gint                   dy
){
	LatticeWidgetInstance *from;
	LatticeWidgetInstance *best = NULL;
	gdouble best_score = G_MAXDOUBLE;
	gdouble fx;
	gdouble fy;
	guint fc;
	guint fr;
	guint fw;
	guint fh;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(self), NULL);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->widgets));
	from = lattice_dashboard_board_lookup(self, widget_id);
	if (from == NULL)
	{
		/* no cursor yet: the top-left widget */
		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);
			guint c;
			guint r;
			gdouble score;

			lattice_widget_instance_get_geometry(w, &c, &r, NULL, NULL);
			score = (gdouble)r * 1000.0 + (gdouble)c;
			if (score < best_score)
			{
				best_score = score;
				best = w;
			}
		}
		return best;
	}
	lattice_widget_instance_get_geometry(from, &fc, &fr, &fw, &fh);
	fx = (gdouble)fc + (gdouble)fw / 2.0;
	fy = (gdouble)fr + (gdouble)fh / 2.0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(self->widgets), i);
		guint c;
		guint r;
		guint width;
		guint height;
		gdouble x;
		gdouble y;
		gdouble along;
		gdouble across;
		gdouble score;

		if (w == from)
			continue;
		lattice_widget_instance_get_geometry(w, &c, &r, &width, &height);
		x = (gdouble)c + (gdouble)width / 2.0;
		y = (gdouble)r + (gdouble)height / 2.0;
		along = dx != 0 ? (x - fx) * dx : (y - fy) * dy;
		across = dx != 0 ? ABS(y - fy) : ABS(x - fx);
		if (along <= 0.0)
			continue;
		score = along + across * 2.0;
		if (score < best_score)
		{
			best_score = score;
			best = w;
		}
	}
	return best;
}

/* ── room sidebar templates ──────────────────────────────────────────── */

/* the templates of @room_id (NULL: every room), created when @create */
static GPtrArray *
templates_for(
	LatticeDashboard *self,
	const gchar      *room_id,
	gboolean          create
){
	GPtrArray *list;

	if (room_id == NULL)
		return self->every_room;
	list = g_hash_table_lookup(self->room_templates, room_id);
	if (list == NULL && create)
	{
		list = g_ptr_array_new_with_free_func(template_free);
		g_hash_table_insert(self->room_templates, g_strdup(room_id), list);
	}
	return list;
}

static Template *
template_find(
	GPtrArray   *list,
	const gchar *id,
	guint       *index
){
	guint i;

	for (i = 0; list != NULL && i < list->len; i++)
	{
		Template *t = g_ptr_array_index(list, i);

		if (strcmp(t->id, id) == 0)
		{
			if (index != NULL)
				*index = i;
			return t;
		}
	}
	return NULL;
}

/* a placed widget for @room_id from @t */
static LatticeWidgetInstance *
instance_from_template(
	LatticeDashboard *self,
	Template         *t,
	const gchar      *room_id
){
	LatticeWidgetInstance *w = lattice_widget_instance_new_internal(self->registry, t->id, t->type_id, room_id,
	                                                                t->config);

	lattice_widget_instance_set_stored_title_internal(w, t->title);
	if (t->own_refresh)
		lattice_widget_instance_set_stored_refresh_internal(w, t->refresh);
	return w;
}

/* copies what a room widget's user changed back into its template */
static void
template_update_from(
	Template              *t,
	LatticeWidgetInstance *w
){
	g_free(t->title);
	t->title = g_strdup(lattice_widget_instance_get_custom_title(w));
	g_hash_table_unref(t->config);
	t->config = string_table_copy(lattice_widget_instance_get_stored_config_internal(w));
	t->own_refresh = lattice_widget_instance_has_own_refresh_internal(w);
	t->refresh = lattice_widget_instance_get_refresh(w);
}

static void
on_room_widget_settings_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	LatticeDashboard *self = user_data;
	const gchar *room_id = lattice_widget_instance_get_room_id(widget);
	Template *t;

	if (self->quiet > 0)
		return;
	t = template_find(self->every_room, lattice_widget_instance_get_id(widget), NULL);
	if (t != NULL)
	{
		/* a widget for every room: the change reaches the other rooms too */
		template_update_from(t, widget);
		rebuild_room_lists(self);
	}
	else if ((t = template_find(templates_for(self, room_id, FALSE), lattice_widget_instance_get_id(widget), NULL))
	         != NULL)
		template_update_from(t, widget);
	schedule_save(self);
}

/*
 * fill_room_list:
 *
 * Makes @store hold the widgets of @room_id: every room's, then the
 * room's own.  Widgets already in it with the same id and type are kept
 * (with their data), their stored settings brought up to date.
 */
static void
fill_room_list(
	LatticeDashboard *self,
	const gchar      *room_id,
	GListStore       *store
){
	g_autoptr(GHashTable) old = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_object_unref);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	GPtrArray *lists[2];
	guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
	guint l;
	guint i;

	for (i = 0; i < n; i++)
	{
		LatticeWidgetInstance *w = g_list_model_get_item(G_LIST_MODEL(store), i);

		g_hash_table_insert(old, (gpointer)lattice_widget_instance_get_id(w), w);
	}
	lists[0] = self->every_room;
	lists[1] = templates_for(self, room_id, FALSE);
	self->quiet++;
	for (l = 0; l < 2; l++)
	{
		for (i = 0; lists[l] != NULL && i < lists[l]->len; i++)
		{
			Template *t = g_ptr_array_index(lists[l], i);
			LatticeWidgetInstance *w = g_hash_table_lookup(old, t->id);

			if (w != NULL && strcmp(lattice_widget_instance_get_type_id(w), t->type_id) == 0)
			{
				lattice_widget_instance_set_stored_config_internal(w, t->config);
				lattice_widget_instance_set_stored_title_internal(w, t->title);
				if (t->own_refresh)
					lattice_widget_instance_set_stored_refresh_internal(w, t->refresh);
				g_ptr_array_add(items, g_object_ref(w));
			}
			else
			{
				w = instance_from_template(self, t, room_id);
				g_signal_connect(w, "settings-changed", G_CALLBACK(on_room_widget_settings_changed), self);
				g_ptr_array_add(items, w);
			}
		}
	}
	self->quiet--;
	/* widgets that are gone stop listening and stop refreshing */
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(store), i);

		if (!g_ptr_array_find(items, w, NULL))
		{
			g_signal_handlers_disconnect_by_data(w, self);
			lattice_widget_instance_set_visible(w, FALSE);
		}
	}
	g_list_store_splice(store, 0, n, items->pdata, items->len);
}

/* every room list handed out made again from the templates */
static void
rebuild_room_lists(
	LatticeDashboard *self
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&iter, self->room_lists);
	while (g_hash_table_iter_next(&iter, &key, &value))
		fill_room_list(self, key, value);
	g_signal_emit(self, signals[SIGNAL_ROOM_WIDGETS_CHANGED], 0, NULL);
}

/* ── reading a stored layout ─────────────────────────────────────────── */

/* whether @json nests at most @max deep (outside strings) */
static gboolean
nesting_ok(
	const gchar *json,
	guint        max
){
	gboolean in_string = FALSE;
	gboolean escaped = FALSE;
	guint depth = 0;
	const gchar *p;

	for (p = json; *p != '\0'; p++)
	{
		if (in_string)
		{
			if (escaped)
				escaped = FALSE;
			else if (*p == '\\')
				escaped = TRUE;
			else if (*p == '"')
				in_string = FALSE;
			continue;
		}
		if (*p == '"')
			in_string = TRUE;
		else if (*p == '[' || *p == '{')
		{
			if (++depth > max)
				return FALSE;
		}
		else if ((*p == ']' || *p == '}') && depth > 0)
			depth--;
	}
	return TRUE;
}

static const gchar *
obj_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* an integer member in [@min, @max], else @fallback */
static gint64
obj_int(
	JsonObject  *object,
	const gchar *name,
	gint64       min,
	gint64       max,
	gint64       fallback
){
	JsonNode *node = json_object_get_member(object, name);
	gint64 value;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
		return fallback;
	value = json_node_get_int(node);
	return value < min || value > max ? fallback : value;
}

static JsonArray *
obj_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
obj_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* a widget's stored settings: string values only, keys [a-z0-9_], capped */
static GHashTable *
config_from_json(
	JsonObject *object
){
	GHashTable *config = string_table_new();
	g_autoptr(GList) members = object != NULL ? json_object_get_members(object) : NULL;
	GList *l;

	for (l = members; l != NULL && g_hash_table_size(config) < LATTICE_WIDGET_TYPE_MAX_FIELDS; l = l->next)
	{
		const gchar *key = l->data;
		const gchar *value = obj_string(object, key);
		const gchar *p;
		gboolean ok = value != NULL && strlen(key) > 0 && strlen(key) <= 32 &&
		              strlen(value) <= LATTICE_WIDGET_FIELD_VALUE_MAX && g_utf8_validate(value, -1, NULL);

		for (p = key; ok && *p != '\0'; p++)
			ok = g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_';
		if (ok)
			g_hash_table_insert(config, g_strdup(key), g_strdup(value));
	}
	return config;
}

/* one stored widget's common part as a template, or NULL when invalid */
static Template *
template_from_json(
	JsonNode *node
){
	JsonObject *object;
	const gchar *id;
	const gchar *type;
	Template *t;
	gint64 refresh;

	if (!JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	object = json_node_get_object(node);
	id = obj_string(object, "id");
	type = obj_string(object, "type");
	if (!lattice_widget_instance_validate_id(id, NULL) || !lattice_widget_type_validate_id(type, NULL))
		return NULL;
	t = g_new0(Template, 1);
	t->id = g_strdup(id);
	t->type_id = g_strdup(type);
	t->title = clean_name(obj_string(object, "title"), LATTICE_WIDGET_TITLE_MAX);
	t->config = config_from_json(obj_object(object, "config"));
	refresh = obj_int(object, "refresh", 0, LATTICE_WIDGET_MAX_REFRESH, -1);
	t->own_refresh = refresh >= 0;
	t->refresh = refresh >= 0 ? (guint)refresh : 0;
	return t;
}

/* a list of stored sidebar widgets, capped, ids unique */
static GPtrArray *
templates_from_json(
	JsonArray *array
){
	GPtrArray *list = g_ptr_array_new_with_free_func(template_free);
	guint n = array != NULL ? json_array_get_length(array) : 0;
	guint i;

	for (i = 0; i < n && list->len < LATTICE_DASHBOARD_MAX_ROOM_WIDGETS; i++)
	{
		Template *t = template_from_json(json_array_get_element(array, i));

		if (t == NULL)
			continue;
		if (template_find(list, t->id, NULL) != NULL)
		{
			template_free(t);
			continue;
		}
		g_ptr_array_add(list, t);
	}
	return list;
}

/* the widgets of @board from JSON; existing ones (@reuse: id -> widget) kept */
static void
board_fill_from_json(
	LatticeDashboard      *self,
	LatticeDashboardBoard *board,
	JsonArray             *array,
	GHashTable            *reuse
){
	guint n = array != NULL ? json_array_get_length(array) : 0;
	guint i;

	for (i = 0; i < n && g_list_model_get_n_items(G_LIST_MODEL(board->widgets)) < LATTICE_DASHBOARD_MAX_WIDGETS; i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		g_autoptr(LatticeWidgetInstance) w = NULL;
		Template *t = template_from_json(node);
		JsonObject *object;

		if (t == NULL)
			continue;
		if (board_find(board, t->id) >= 0)
		{
			template_free(t);
			continue;
		}
		object = json_node_get_object(node);
		w = g_hash_table_lookup(reuse, t->id);
		if (w != NULL && strcmp(lattice_widget_instance_get_type_id(w), t->type_id) == 0)
		{
			g_object_ref(w);
			g_hash_table_remove(reuse, t->id);
			lattice_widget_instance_set_stored_config_internal(w, t->config);
			lattice_widget_instance_set_stored_title_internal(w, t->title);
			if (t->own_refresh)
				lattice_widget_instance_set_stored_refresh_internal(w, t->refresh);
		}
		else
			w = instance_from_template(self, t, NULL);
		lattice_widget_instance_set_geometry(w, (guint)obj_int(object, "col", 0, LAYOUT_MAX_ROW, 0),
		                                     (guint)obj_int(object, "row", 0, LAYOUT_MAX_ROW, 0),
		                                     (guint)obj_int(object, "w", 1, LATTICE_WIDGET_MAX_SPAN, 1),
		                                     (guint)obj_int(object, "h", 1, LATTICE_WIDGET_MAX_SPAN, 1));
		g_list_store_append(board->widgets, w);
		board_watch(board, w);
		template_free(t);
	}
	board_pack(board, NULL);
}

/* every widget on every board, by id, for reuse across a reload */
static GHashTable *
collect_board_widgets(
	LatticeDashboard *self
){
	GHashTable *all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	guint nb = g_list_model_get_n_items(G_LIST_MODEL(self->boards));
	guint b;

	for (b = 0; b < nb; b++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(G_LIST_MODEL(self->boards), b);
		guint n = g_list_model_get_n_items(G_LIST_MODEL(board->widgets));
		guint i;

		for (i = 0; i < n; i++)
		{
			LatticeWidgetInstance *w = g_list_model_get_item(G_LIST_MODEL(board->widgets), i);

			g_signal_handlers_disconnect_by_data(w, board);
			g_hash_table_replace(all, g_strdup(lattice_widget_instance_get_id(w)), w);
		}
	}
	return all;
}

/* ── the default layout ──────────────────────────────────────────────── */

/* a widget of the default layout */
static void
default_widget(
	LatticeDashboard      *self,
	LatticeDashboardBoard *board,
	const gchar           *id,
	const gchar           *type,
	const gchar           *title,
	guint                  column,
	guint                  row,
	guint                  width,
	guint                  height,
	const gchar           *key,
	const gchar           *value
){
	g_autoptr(GHashTable) config = string_table_new();
	g_autoptr(LatticeWidgetInstance) w = NULL;

	if (key != NULL)
		g_hash_table_insert(config, g_strdup(key), g_strdup(value));
	if (g_strcmp0(type, "lql.query") == 0)
		g_hash_table_insert(config, g_strdup("display"), g_strdup("chart"));
	w = lattice_widget_instance_new_internal(self->registry, id, type, NULL, config);
	lattice_widget_instance_set_stored_title_internal(w, title);
	lattice_widget_instance_set_geometry(w, column, row, width, height);
	g_list_store_append(board->widgets, w);
	board_watch(board, w);
}

/*
 * fill_default_boards:
 *
 * The dashboard shown before the user stored one: "Home", with unread
 * rooms, mentions, invites, a few numbers, a week of messages as a chart
 * and recent files.
 */
static void
fill_default_boards(
	LatticeDashboard *self
){
	g_autoptr(LatticeDashboardBoard) home = board_new(self, "home", "Home", 4);

	default_widget(self, home, "inbox", "matrix.inbox", NULL, 0, 0, 2, 2, NULL, NULL);
	default_widget(self, home, "mentions", "matrix.mentions", NULL, 2, 0, 2, 1, NULL, NULL);
	default_widget(self, home, "invites", "matrix.invites", NULL, 2, 1, 1, 1, NULL, NULL);
	default_widget(self, home, "stats", "matrix.stats", NULL, 3, 1, 1, 1, NULL, NULL);
	default_widget(self, home, "week", "lql.query", "Messages this week", 0, 2, 4, 2, "query",
	               "messages | filter ts > ago(7d) | summarize n = count(), by: {day = bin(ts, 1d)} | sort day"
	               " | chart bar, x: day, y: n");
	default_widget(self, home, "files", "matrix.files", NULL, 0, 4, 4, 2, NULL, NULL);
	g_list_store_append(self->boards, home);
	g_free(self->active);
	self->active = g_strdup("home");
}

/* the default sidebar: who talks most in the room, in every room */
static void
fill_default_sidebar(
	LatticeDashboard *self
){
	Template *t = g_new0(Template, 1);

	t->id = g_strdup("talkers");
	t->type_id = g_strdup("lql.query");
	t->title = g_strdup("Who talks here");
	t->config = string_table_new();
	g_hash_table_insert(t->config, g_strdup("query"),
	                    g_strdup("messages | filter room_id == here() | summarize n = count(), by: {sender_name}"
	                             " | sort n DESC | limit 5 | chart hbar, x: sender_name, y: n"));
	g_hash_table_insert(t->config, g_strdup("display"), g_strdup("chart"));
	g_ptr_array_add(self->every_room, t);
}

static void
fill_default(
	LatticeDashboard *self
){
	fill_default_boards(self);
	fill_default_sidebar(self);
}

/* drops every board and sidebar template (the room lists stay, emptied later) */
static void
clear_layout(
	LatticeDashboard *self
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->boards));
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(G_LIST_MODEL(self->boards), i);

		board->dashboard = NULL;
	}
	g_list_store_remove_all(self->boards);
	g_ptr_array_set_size(self->every_room, 0);
	g_hash_table_remove_all(self->room_templates);
}

/* ── writing it ──────────────────────────────────────────────────────── */

static void
add_config(
	JsonBuilder *builder,
	GHashTable  *config
){
	g_autoptr(GList) keys = g_hash_table_get_keys(config);
	GList *l;

	keys = g_list_sort(keys, (GCompareFunc)strcmp);
	json_builder_set_member_name(builder, "config");
	json_builder_begin_object(builder);
	for (l = keys; l != NULL; l = l->next)
	{
		json_builder_set_member_name(builder, l->data);
		json_builder_add_string_value(builder, g_hash_table_lookup(config, l->data));
	}
	json_builder_end_object(builder);
}

static void
add_template(
	JsonBuilder *builder,
	Template    *t
){
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, t->id);
	json_builder_set_member_name(builder, "type");
	json_builder_add_string_value(builder, t->type_id);
	if (t->title != NULL)
	{
		json_builder_set_member_name(builder, "title");
		json_builder_add_string_value(builder, t->title);
	}
	if (t->own_refresh)
	{
		json_builder_set_member_name(builder, "refresh");
		json_builder_add_int_value(builder, t->refresh);
	}
	add_config(builder, t->config);
	json_builder_end_object(builder);
}

static gint
compare_strings(
	gconstpointer a,
	gconstpointer b
){
	return strcmp(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* ── LatticeDashboard ────────────────────────────────────────────────── */

static void
lattice_dashboard_dispose(
	GObject *object
){
	LatticeDashboard *self = LATTICE_DASHBOARD(object);

	g_clear_handle_id(&self->save_id, g_source_remove);
	if (self->client != NULL && self->account_data_id != 0)
		g_signal_handler_disconnect(self->client, self->account_data_id);
	self->account_data_id = 0;
	g_clear_object(&self->client);
	if (self->app != NULL)
	{
		g_clear_signal_handler(&self->active_account_id, self->app);
		g_clear_signal_handler(&self->rooms_changed_id, self->app);
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
		self->app = NULL;
	}
	if (self->boards != NULL)
		clear_layout(self);
	if (self->room_lists != NULL)
	{
		GHashTableIter iter;
		gpointer value;

		g_hash_table_iter_init(&iter, self->room_lists);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			guint n = g_list_model_get_n_items(G_LIST_MODEL(value));
			guint i;

			for (i = 0; i < n; i++)
			{
				g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(value), i);

				g_signal_handlers_disconnect_by_data(w, self);
			}
		}
		g_hash_table_remove_all(self->room_lists);
	}
	g_clear_object(&self->registry);
	G_OBJECT_CLASS(lattice_dashboard_parent_class)->dispose(object);
}

static void
lattice_dashboard_finalize(
	GObject *object
){
	LatticeDashboard *self = LATTICE_DASHBOARD(object);

	g_clear_object(&self->boards);
	g_free(self->active);
	g_free(self->last_written);
	g_ptr_array_unref(self->every_room);
	g_hash_table_unref(self->room_templates);
	g_hash_table_unref(self->room_lists);
	G_OBJECT_CLASS(lattice_dashboard_parent_class)->finalize(object);
}

static void
lattice_dashboard_class_init(
	LatticeDashboardClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_dashboard_dispose;
	object_class->finalize = lattice_dashboard_finalize;

	/**
	 * LatticeDashboard::changed:
	 * @self: the dashboards
	 *
	 * The list of dashboards, their names or the active one changed (a
	 * layout arrived from another device, or was reset).
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeDashboard::room-widgets-changed:
	 * @self: the dashboards
	 * @room_id: (nullable): the room whose sidebar widgets changed, or
	 *   %NULL for every room
	 *
	 * The lists from lattice_dashboard_get_room_widgets() changed (they
	 * update themselves; this says which).
	 */
	signals[SIGNAL_ROOM_WIDGETS_CHANGED] = g_signal_new("room-widgets-changed", G_TYPE_FROM_CLASS(klass),
	                                                    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
	                                                    G_TYPE_STRING);
	/**
	 * LatticeDashboard::save-failed:
	 * @self: the dashboards
	 * @message: why
	 *
	 * The layout could not be stored with the account (too large, or
	 * refused by the homeserver).  It stays as it is on this device.
	 */
	signals[SIGNAL_SAVE_FAILED] = g_signal_new("save-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_dashboard_init(
	LatticeDashboard *self
){
	self->boards = g_list_store_new(LATTICE_TYPE_DASHBOARD_BOARD);
	self->every_room = g_ptr_array_new_with_free_func(template_free);
	self->room_templates = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                             (GDestroyNotify)g_ptr_array_unref);
	self->room_lists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
}

static void
on_widget_settings_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	LatticeDashboardBoard *board = user_data;

	(void)widget;
	if (board->dashboard != NULL)
		schedule_save(board->dashboard);
}

/**
 * lattice_dashboard_new:
 * @registry: the widget types to place
 *
 * Dashboards kept in memory, starting with the default layout.  lattice's
 * own, stored with the account, is lattice_app_get_dashboard().
 *
 * Returns: (transfer full): the dashboards
 */
LatticeDashboard *
lattice_dashboard_new(
	LatticeWidgetRegistry *registry
){
	LatticeDashboard *self;

	g_return_val_if_fail(LATTICE_IS_WIDGET_REGISTRY(registry), NULL);
	self = g_object_new(LATTICE_TYPE_DASHBOARD, NULL);
	self->registry = g_object_ref(registry);
	self->quiet++;
	fill_default(self);
	self->quiet--;
	return self;
}

/* ── saving ──────────────────────────────────────────────────────────── */

static void
on_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeDashboard *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result, &error))
	{
		g_warning("could not store the dashboards: %s", error->message);
		g_signal_emit(self, signals[SIGNAL_SAVE_FAILED], 0, error->message);
	}
	g_object_unref(self);
}

static gboolean
on_save_timeout(
	gpointer data
){
	LatticeDashboard *self = data;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	self->save_id = 0;
	if (self->client == NULL || self->newer)
	{
		self->dirty = FALSE;
		return G_SOURCE_REMOVE;
	}
	json = lattice_dashboard_to_json(self);
	if (strlen(json) > LATTICE_DASHBOARD_JSON_MAX)
	{
		g_signal_emit(self, signals[SIGNAL_SAVE_FAILED], 0,
		              "the dashboards are too large to store with the account; remove widgets or shorten queries");
		return G_SOURCE_REMOVE;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, NULL) || (root = json_parser_get_root(parser)) == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(root))
		return G_SOURCE_REMOVE;
	self->dirty = FALSE;
	g_free(self->last_written);
	self->last_written = g_steal_pointer(&json);
	matrix_client_set_account_data_async(self->client, LATTICE_DASHBOARD_EVENT, json_node_get_object(root), NULL,
	                                     on_saved, g_object_ref(self));
	return G_SOURCE_REMOVE;
}

/* a store half a second after the last edit (memory-only: just "dirty") */
static void
schedule_save(
	LatticeDashboard *self
){
	if (self->quiet > 0)
		return;
	self->dirty = TRUE;
	if (self->client == NULL)
		return;
	g_clear_handle_id(&self->save_id, g_source_remove);
	self->save_id = g_timeout_add(SAVE_DELAY_MS, on_save_timeout, self);
}

/* ── the account ─────────────────────────────────────────────────────── */

/* the stored layout, as JSON text, or NULL when none is stored */
static gchar *
stored_layout(
	LatticeDashboard *self
){
	JsonObject *content = self->client != NULL ? matrix_client_get_account_data(self->client, LATTICE_DASHBOARD_EVENT)
	                                           : NULL;
	g_autoptr(JsonNode) node = NULL;

	if (content == NULL)
		return NULL;
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, content);
	return json_to_string(node, FALSE);
}

/* the stored layout read again (skipping our own write echoed back) */
static void
reload_from_account(
	LatticeDashboard *self
){
	g_autofree gchar *json = stored_layout(self);
	g_autoptr(GError) error = NULL;

	if (json == NULL)
		return;
	if (self->last_written != NULL)
	{
		g_autoptr(JsonParser) ours = json_parser_new();
		g_autoptr(JsonParser) theirs = json_parser_new();

		/* compared as JSON values, not text: the server (or the store)
		 * may give the members back in another order */
		if (json_parser_load_from_data(ours, self->last_written, -1, NULL) &&
		    json_parser_load_from_data(theirs, json, -1, NULL) &&
		    json_node_equal(json_parser_get_root(ours), json_parser_get_root(theirs)))
			return;
	}
	/* an edit of ours still waiting: ours is written over it (last writer wins) */
	if (self->dirty && self->save_id != 0)
		return;
	if (!lattice_dashboard_load_json(self, json, &error))
		g_warning("the stored dashboards were not read: %s", error->message);
}

static void
on_account_data_changed(
	MatrixClient *client,
	const gchar  *event_type,
	gpointer      user_data
){
	(void)client;
	if (g_strcmp0(event_type, LATTICE_DASHBOARD_EVENT) == 0)
		reload_from_account(user_data);
}

/*
 * attach_account:
 *
 * Follows the app's active account: its stored layout (or the default
 * while it has none), written back on edits.  The demo and no account:
 * the default, in memory.
 */
static void
attach_account(
	LatticeDashboard *self
){
	LatticeAccount *account = NULL;
	MatrixClient *client = NULL;
	g_autofree gchar *json = NULL;

	if (self->app != NULL && lattice_app_get_demo_source_internal(self->app) == NULL)
		account = lattice_app_get_active_account(self->app);
	if (account != NULL)
		client = lattice_account_get_client_internal(account);
	if (client == self->client)
		return;
	if (self->client != NULL)
	{
		/* an edit still waiting goes to the account it was made on */
		if (self->save_id != 0)
		{
			g_source_remove(self->save_id);
			on_save_timeout(self);
		}
		g_clear_signal_handler(&self->account_data_id, self->client);
		g_clear_object(&self->client);
	}
	g_clear_pointer(&self->last_written, g_free);
	self->newer = FALSE;
	self->dirty = FALSE;
	if (client != NULL)
	{
		self->client = g_object_ref(client);
		self->account_data_id = g_signal_connect(client, "account-data-changed",
		                                         G_CALLBACK(on_account_data_changed), self);
	}
	json = stored_layout(self);
	if (json != NULL)
		reload_from_account(self);
	else
		show_default(self);
	self->dirty = FALSE;
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	attach_account(user_data);
}

static void
on_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	attach_account(user_data);
}

/**
 * lattice_app_get_dashboard:
 * @self: a #LatticeApp
 *
 * The user's dashboards and room sidebar widgets, made on first use.
 * They follow the active account (stored with it as account data
 * %LATTICE_DASHBOARD_EVENT, on every device); the demo's are in memory.
 *
 * Returns: (transfer none): the dashboards
 */
LatticeDashboard *
lattice_app_get_dashboard(
	LatticeApp *self
){
	LatticeDashboard *dashboard;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	dashboard = g_object_get_data(G_OBJECT(self), "lattice-dashboard");
	if (dashboard != NULL)
		return dashboard;
	dashboard = lattice_dashboard_new(lattice_app_get_widget_registry(self));
	dashboard->app = self;
	g_object_add_weak_pointer(G_OBJECT(self), (gpointer *)&dashboard->app);
	dashboard->active_account_id = g_signal_connect(self, "notify::active-account", G_CALLBACK(on_active_account),
	                                                dashboard);
	dashboard->rooms_changed_id = g_signal_connect(self, "rooms-changed", G_CALLBACK(on_rooms_changed), dashboard);
	g_object_set_data_full(G_OBJECT(self), "lattice-dashboard", dashboard, g_object_unref);
	attach_account(dashboard);
	return dashboard;
}

/**
 * lattice_dashboard_get_registry:
 * @self: a #LatticeDashboard
 *
 * Returns: (transfer none): the widget types it places
 */
LatticeWidgetRegistry *
lattice_dashboard_get_registry(
	LatticeDashboard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	return self->registry;
}

/**
 * lattice_dashboard_get_boards:
 * @self: a #LatticeDashboard
 *
 * Returns: (transfer none): a #GListModel of #LatticeDashboardBoard, in
 *   the user's order (never empty)
 */
GListModel *
lattice_dashboard_get_boards(
	LatticeDashboard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	return G_LIST_MODEL(self->boards);
}

/**
 * lattice_dashboard_lookup_board:
 * @self: a #LatticeDashboard
 * @board_id: a dashboard id
 *
 * Returns: (transfer none) (nullable): the dashboard, or %NULL
 */
LatticeDashboardBoard *
lattice_dashboard_lookup_board(
	LatticeDashboard *self,
	const gchar      *board_id
){
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->boards));
	for (i = 0; board_id != NULL && i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(G_LIST_MODEL(self->boards), i);

		if (strcmp(board->id, board_id) == 0)
			return board;
	}
	return NULL;
}

/**
 * lattice_dashboard_get_active:
 * @self: a #LatticeDashboard
 *
 * Returns: (transfer none): the dashboard the home screen shows
 */
LatticeDashboardBoard *
lattice_dashboard_get_active(
	LatticeDashboard *self
){
	LatticeDashboardBoard *board;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	board = lattice_dashboard_lookup_board(self, self->active);
	if (board == NULL && g_list_model_get_n_items(G_LIST_MODEL(self->boards)) > 0)
	{
		board = g_list_model_get_item(G_LIST_MODEL(self->boards), 0);
		g_object_unref(board);
	}
	return board;
}

/**
 * lattice_dashboard_set_active:
 * @self: a #LatticeDashboard
 * @board_id: a dashboard id
 *
 * Makes a dashboard the one the home screen shows (stored with the
 * layout).
 *
 * Returns: %TRUE if it exists
 */
gboolean
lattice_dashboard_set_active(
	LatticeDashboard *self,
	const gchar      *board_id
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	if (lattice_dashboard_lookup_board(self, board_id) == NULL)
		return FALSE;
	if (g_strcmp0(self->active, board_id) == 0)
		return TRUE;
	g_free(self->active);
	self->active = g_strdup(board_id);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	schedule_save(self);
	return TRUE;
}

/**
 * lattice_dashboard_add_board:
 * @self: a #LatticeDashboard
 * @name: its name (one line, at most %LATTICE_DASHBOARD_NAME_MAX bytes)
 * @error: return location for a #GError, or %NULL
 *
 * A new, empty dashboard of 4 columns, after the others.  A bad name, or
 * %LATTICE_DASHBOARD_MAX_BOARDS already, is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer none) (nullable): the dashboard, or %NULL on error
 */
LatticeDashboardBoard *
lattice_dashboard_add_board(
	LatticeDashboard  *self,
	const gchar       *name,
	GError           **error
){
	g_autofree gchar *clean = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(LatticeDashboardBoard) board = NULL;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	clean = name != NULL && strlen(name) <= LATTICE_DASHBOARD_NAME_MAX ? clean_name(name, LATTICE_DASHBOARD_NAME_MAX)
	                                                                   : NULL;
	if (clean == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a dashboard name is one line of 1 to %u bytes",
		            LATTICE_DASHBOARD_NAME_MAX);
		return NULL;
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->boards)) >= LATTICE_DASHBOARD_MAX_BOARDS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "at most %u dashboards",
		            LATTICE_DASHBOARD_MAX_BOARDS);
		return NULL;
	}
	id = new_board_id(self, clean);
	board = board_new(self, id, clean, 4);
	g_list_store_append(self->boards, board);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	schedule_save(self);
	return board;
}

/**
 * lattice_dashboard_remove_board:
 * @self: a #LatticeDashboard
 * @board_id: a dashboard id
 * @error: return location for a #GError, or %NULL
 *
 * Removes a dashboard and its widgets.  The last one cannot go
 * (%LATTICE_ERROR_INVALID); an unknown id is %LATTICE_ERROR_NOT_FOUND.
 * When the active one goes, the first becomes active.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_dashboard_remove_board(
	LatticeDashboard  *self,
	const gchar       *board_id,
	GError           **error
){
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->boards));
	for (i = 0; board_id != NULL && i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(G_LIST_MODEL(self->boards), i);
		guint w;
		guint nw;

		if (strcmp(board->id, board_id) != 0)
			continue;
		if (n == 1)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the last dashboard cannot be removed");
			return FALSE;
		}
		nw = g_list_model_get_n_items(G_LIST_MODEL(board->widgets));
		for (w = 0; w < nw; w++)
		{
			g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(G_LIST_MODEL(board->widgets), w);

			lattice_widget_instance_set_visible(widget, FALSE);
		}
		board->dashboard = NULL;
		g_list_store_remove(self->boards, i);
		if (g_strcmp0(self->active, board_id) == 0)
		{
			g_autoptr(LatticeDashboardBoard) first = g_list_model_get_item(G_LIST_MODEL(self->boards), 0);

			g_free(self->active);
			self->active = g_strdup(first->id);
		}
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
		schedule_save(self);
		return TRUE;
	}
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no dashboard %s", board_id != NULL ? board_id : "");
	return FALSE;
}

/**
 * lattice_dashboard_add_widget:
 * @self: a #LatticeDashboard
 * @board: one of its dashboards
 * @type_id: a widget type that fits a dashboard
 * @config: (nullable) (element-type utf8 utf8): its settings
 * @error: return location for a #GError, or %NULL
 *
 * Creates a widget (lattice_widget_registry_create_instance()) and places
 * it in the first free spot (lattice_dashboard_board_add()).
 *
 * Returns: (transfer none) (nullable): the widget, or %NULL on error
 */
LatticeWidgetInstance *
lattice_dashboard_add_widget(
	LatticeDashboard       *self,
	LatticeDashboardBoard  *board,
	const gchar            *type_id,
	GHashTable             *config,
	GError                **error
){
	g_autoptr(LatticeWidgetInstance) w = NULL;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	g_return_val_if_fail(LATTICE_IS_DASHBOARD_BOARD(board), NULL);
	w = lattice_widget_registry_create_instance(self->registry, type_id, NULL, config, error);
	if (w == NULL || !lattice_dashboard_board_add(board, w, error))
		return NULL;
	return w;
}

/**
 * lattice_dashboard_pin_query:
 * @self: a #LatticeDashboard
 * @query: an LQL query (the query pane's)
 * @title: (nullable): the widget's title; %NULL for the type's name
 * @error: return location for a #GError, or %NULL
 *
 * "Pin to dashboard": an `lql.query` widget showing @query on the active
 * dashboard, 2 × 2, as the query asks (auto).  An empty or too long query
 * or title is %LATTICE_ERROR_INVALID; a full dashboard too.
 *
 * Returns: (transfer none) (nullable): the widget, or %NULL on error
 */
LatticeWidgetInstance *
lattice_dashboard_pin_query(
	LatticeDashboard  *self,
	const gchar       *query,
	const gchar       *title,
	GError           **error
){
	g_autoptr(GHashTable) config = string_table_new();
	g_autofree gchar *trimmed = NULL;
	LatticeWidgetInstance *w;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	trimmed = g_strstrip(g_strdup(query != NULL ? query : ""));
	if (trimmed[0] == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "there is no query to pin");
		return NULL;
	}
	g_hash_table_insert(config, g_strdup("query"), g_strdup(trimmed));
	g_hash_table_insert(config, g_strdup("display"), g_strdup("auto"));
	w = lattice_dashboard_add_widget(self, lattice_dashboard_get_active(self), "lql.query", config, error);
	if (w != NULL && title != NULL && !lattice_widget_instance_set_title(w, title, error))
	{
		lattice_dashboard_board_remove(lattice_dashboard_get_active(self), lattice_widget_instance_get_id(w));
		return NULL;
	}
	return w;
}

/**
 * lattice_dashboard_get_room_widgets:
 * @self: a #LatticeDashboard
 * @room_id: a room
 *
 * The widgets of a room's sidebar: those for every room, then the room's
 * own, each given @room_id.  The list stays up to date while the
 * dashboard lives (edits, layouts from other devices), and its widgets
 * keep their data between calls.
 *
 * Returns: (transfer none): a #GListModel of #LatticeWidgetInstance
 */
GListModel *
lattice_dashboard_get_room_widgets(
	LatticeDashboard *self,
	const gchar      *room_id
){
	GListStore *store;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	store = g_hash_table_lookup(self->room_lists, room_id);
	if (store == NULL)
	{
		store = g_list_store_new(LATTICE_TYPE_WIDGET_INSTANCE);
		g_hash_table_insert(self->room_lists, g_strdup(room_id), store);
		fill_room_list(self, room_id, store);
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_dashboard_is_every_room_widget:
 * @self: a #LatticeDashboard
 * @widget: a widget from lattice_dashboard_get_room_widgets()
 *
 * Returns: whether the widget is in every room's sidebar (not only this
 *   room's)
 */
gboolean
lattice_dashboard_is_every_room_widget(
	LatticeDashboard      *self,
	LatticeWidgetInstance *widget
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_WIDGET_INSTANCE(widget), FALSE);
	return template_find(self->every_room, lattice_widget_instance_get_id(widget), NULL) != NULL;
}

/**
 * lattice_dashboard_add_room_widget:
 * @self: a #LatticeDashboard
 * @room_id: the room whose sidebar it is added from
 * @every_room: %TRUE to show it in every room's sidebar, %FALSE for this
 *   room only
 * @type_id: a widget type that fits a room
 * @config: (nullable) (element-type utf8 utf8): its settings
 * @error: return location for a #GError, or %NULL
 *
 * Adds a sidebar widget.  A type that does not fit a room, a bad setting,
 * a bad room id, or a full list (%LATTICE_DASHBOARD_MAX_ROOM_WIDGETS, or
 * %LATTICE_DASHBOARD_MAX_ROOMS rooms with widgets of their own) is an
 * error.
 *
 * Returns: (transfer none) (nullable): the widget in @room_id's list, or
 *   %NULL on error
 */
LatticeWidgetInstance *
lattice_dashboard_add_room_widget(
	LatticeDashboard  *self,
	const gchar       *room_id,
	gboolean           every_room,
	const gchar       *type_id,
	GHashTable        *config,
	GError           **error
){
	g_autoptr(LatticeWidgetInstance) probe = NULL;
	GPtrArray *list;
	GListModel *widgets;
	Template *t;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	if (room_id == NULL || !matrix_id_is_valid_room_id(room_id))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room id");
		return NULL;
	}
	list = every_room ? self->every_room : templates_for(self, room_id, FALSE);
	if (list != NULL && list->len >= LATTICE_DASHBOARD_MAX_ROOM_WIDGETS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a sidebar holds at most %u widgets",
		            LATTICE_DASHBOARD_MAX_ROOM_WIDGETS);
		return NULL;
	}
	if (!every_room && list == NULL && g_hash_table_size(self->room_templates) >= LATTICE_DASHBOARD_MAX_ROOMS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "at most %u rooms have widgets of their own",
		            LATTICE_DASHBOARD_MAX_ROOMS);
		return NULL;
	}

	/* the registry checks the type, the place and the settings */
	probe = lattice_widget_registry_create_instance(self->registry, type_id, room_id, config, error);
	if (probe == NULL)
		return NULL;
	t = g_new0(Template, 1);
	t->id = g_strdup(lattice_widget_instance_get_id(probe));
	t->type_id = g_strdup(type_id);
	t->config = string_table_copy(lattice_widget_instance_get_stored_config_internal(probe));
	g_ptr_array_add(templates_for(self, every_room ? NULL : room_id, TRUE), t);

	/* the room lists show it; for every room, all of them */
	if (every_room)
		rebuild_room_lists(self);
	else
	{
		GListStore *store = g_hash_table_lookup(self->room_lists, room_id);

		if (store != NULL)
			fill_room_list(self, room_id, store);
		g_signal_emit(self, signals[SIGNAL_ROOM_WIDGETS_CHANGED], 0, room_id);
	}
	schedule_save(self);

	widgets = lattice_dashboard_get_room_widgets(self, room_id);
	n = g_list_model_get_n_items(widgets);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

		if (strcmp(lattice_widget_instance_get_id(w), t->id) == 0)
			return w;
	}
	return NULL;
}

/**
 * lattice_dashboard_remove_room_widget:
 * @self: a #LatticeDashboard
 * @room_id: the room whose sidebar it is removed from
 * @widget_id: the widget (for every room or this room only)
 *
 * Removes a sidebar widget; one for every room leaves every room.
 *
 * Returns: %TRUE if it was there
 */
gboolean
lattice_dashboard_remove_room_widget(
	LatticeDashboard *self,
	const gchar      *room_id,
	const gchar      *widget_id
){
	GPtrArray *list;
	guint index;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	if (widget_id == NULL)
		return FALSE;
	if (template_find(self->every_room, widget_id, &index) != NULL)
	{
		g_ptr_array_remove_index(self->every_room, index);
		rebuild_room_lists(self);
		schedule_save(self);
		return TRUE;
	}
	list = room_id != NULL ? templates_for(self, room_id, FALSE) : NULL;
	if (list != NULL && template_find(list, widget_id, &index) != NULL)
	{
		GListStore *store = g_hash_table_lookup(self->room_lists, room_id);

		g_ptr_array_remove_index(list, index);
		if (list->len == 0)
			g_hash_table_remove(self->room_templates, room_id);
		if (store != NULL)
			fill_room_list(self, room_id, store);
		g_signal_emit(self, signals[SIGNAL_ROOM_WIDGETS_CHANGED], 0, room_id);
		schedule_save(self);
		return TRUE;
	}
	return FALSE;
}

/**
 * lattice_dashboard_load_json:
 * @self: a #LatticeDashboard
 * @json: a stored layout (the content of %LATTICE_DASHBOARD_EVENT)
 * @error: return location for a #GError, or %NULL
 *
 * Replaces the layout with a stored one, read as untrusted (the format and
 * every check are in docs/widgets/dashboard.org).  Widgets already shown
 * with the same id and type are kept, with their data.  Text that is not
 * a layout (not JSON, not an object, over %LATTICE_DASHBOARD_JSON_MAX
 * bytes, nested too deep) is %LATTICE_ERROR_INVALID; a newer format is
 * %LATTICE_ERROR_NOT_SUPPORTED and, for an account, nothing is written
 * over it from this device.  Either way the layout stays as it was.
 * Entries that fail a check are skipped; with no dashboard left, the
 * default one is used.
 *
 * Returns: %TRUE if the layout was read
 */
gboolean
lattice_dashboard_load_json(
	LatticeDashboard  *self,
	const gchar       *json,
	GError           **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GHashTable) reuse = NULL;
	g_autoptr(GError) local = NULL;
	JsonObject *root;
	JsonObject *sidebar;
	JsonObject *rooms;
	JsonArray *boards;
	JsonNode *node;
	const gchar *active;
	gint64 version;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);

	/* text that can be a layout */
	if (json == NULL || strlen(json) > LATTICE_DASHBOARD_JSON_MAX || !g_utf8_validate(json, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a stored layout is UTF-8 of at most %u bytes",
		            LATTICE_DASHBOARD_JSON_MAX);
		return FALSE;
	}
	if (!nesting_ok(json, LAYOUT_MAX_DEPTH))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the stored layout is nested too deep");
		return FALSE;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the stored layout is not JSON: %s", local->message);
		return FALSE;
	}
	node = json_parser_get_root(parser);
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the stored layout is not an object");
		return FALSE;
	}
	root = json_node_get_object(node);
	version = obj_int(root, "version", 0, G_MAXINT32, 1);
	if (version > LATTICE_DASHBOARD_VERSION)
	{
		self->newer = TRUE;
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "the dashboards were stored by a newer lattice (format %" G_GINT64_FORMAT ")", version);
		return FALSE;
	}
	self->newer = FALSE;

	/* the dashboards, keeping the widgets we already show */
	self->quiet++;
	reuse = collect_board_widgets(self);
	clear_layout(self);
	boards = obj_array(root, "dashboards");
	n = boards != NULL ? json_array_get_length(boards) : 0;
	for (i = 0; i < n && g_list_model_get_n_items(G_LIST_MODEL(self->boards)) < LATTICE_DASHBOARD_MAX_BOARDS; i++)
	{
		JsonNode *b = json_array_get_element(boards, i);
		g_autoptr(LatticeDashboardBoard) board = NULL;
		JsonObject *object;
		const gchar *id;

		if (!JSON_NODE_HOLDS_OBJECT(b))
			continue;
		object = json_node_get_object(b);
		id = obj_string(object, "id");
		if (!valid_board_id(id) || lattice_dashboard_lookup_board(self, id) != NULL)
			continue;
		board = board_new(self, id, obj_string(object, "name"),
		                  (guint)obj_int(object, "columns", 1, LATTICE_DASHBOARD_MAX_COLUMNS, 4));
		board_fill_from_json(self, board, obj_array(object, "widgets"), reuse);
		g_list_store_append(self->boards, board);
	}

	/* widgets that are gone stop refreshing */
	{
		GHashTableIter iter;
		gpointer value;

		g_hash_table_iter_init(&iter, reuse);
		while (g_hash_table_iter_next(&iter, NULL, &value))
			lattice_widget_instance_set_visible(value, FALSE);
	}

	/* the sidebar widgets: for every room, and per room */
	sidebar = obj_object(root, "room_sidebar");
	g_ptr_array_unref(self->every_room);
	self->every_room = templates_from_json(sidebar != NULL ? obj_array(sidebar, "all") : NULL);
	rooms = sidebar != NULL ? obj_object(sidebar, "rooms") : NULL;
	if (rooms != NULL)
	{
		g_autoptr(GList) ids = json_object_get_members(rooms);
		GList *l;

		for (l = ids; l != NULL && g_hash_table_size(self->room_templates) < LATTICE_DASHBOARD_MAX_ROOMS; l = l->next)
		{
			GPtrArray *list;

			if (!matrix_id_is_valid_room_id(l->data))
				continue;
			list = templates_from_json(obj_array(rooms, l->data));
			if (list->len == 0)
			{
				g_ptr_array_unref(list);
				continue;
			}
			g_hash_table_replace(self->room_templates, g_strdup(l->data), list);
		}
	}

	/* nothing usable: the default dashboard; no sidebar stored: the default sidebar */
	if (g_list_model_get_n_items(G_LIST_MODEL(self->boards)) == 0)
		fill_default_boards(self);
	if (sidebar == NULL)
		fill_default_sidebar(self);
	active = obj_string(root, "active");
	{
		/* the new value first: lattice_dashboard_get_active() reads the old one */
		gchar *chosen = g_strdup(lattice_dashboard_lookup_board(self, active) != NULL
		                         ? active : lattice_dashboard_get_active(self)->id);

		g_free(self->active);
		self->active = chosen;
	}
	rebuild_room_lists(self);
	self->quiet--;
	self->dirty = FALSE;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/**
 * lattice_dashboard_to_json:
 * @self: a #LatticeDashboard
 *
 * The layout as stored (the content of %LATTICE_DASHBOARD_EVENT): every
 * dashboard and its widgets (id, type, title, refresh, place, settings),
 * the active one, and the room sidebar widgets.  A widget whose type is
 * unavailable here is written with its settings as read.
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
lattice_dashboard_to_json(
	LatticeDashboard *self
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GPtrArray) room_ids = NULL;
	GHashTableIter iter;
	gpointer key;
	guint nb;
	guint b;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), NULL);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, LATTICE_DASHBOARD_VERSION);
	json_builder_set_member_name(builder, "active");
	json_builder_add_string_value(builder, lattice_dashboard_get_active(self)->id);

	/* the dashboards */
	json_builder_set_member_name(builder, "dashboards");
	json_builder_begin_array(builder);
	nb = g_list_model_get_n_items(G_LIST_MODEL(self->boards));
	for (b = 0; b < nb; b++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(G_LIST_MODEL(self->boards), b);
		guint n = g_list_model_get_n_items(G_LIST_MODEL(board->widgets));

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_string_value(builder, board->id);
		json_builder_set_member_name(builder, "name");
		json_builder_add_string_value(builder, board->name);
		json_builder_set_member_name(builder, "columns");
		json_builder_add_int_value(builder, board->columns);
		json_builder_set_member_name(builder, "widgets");
		json_builder_begin_array(builder);
		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(G_LIST_MODEL(board->widgets), i);
			guint column;
			guint row;
			guint width;
			guint height;

			lattice_widget_instance_get_geometry(w, &column, &row, &width, &height);
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "id");
			json_builder_add_string_value(builder, lattice_widget_instance_get_id(w));
			json_builder_set_member_name(builder, "type");
			json_builder_add_string_value(builder, lattice_widget_instance_get_type_id(w));
			if (lattice_widget_instance_get_custom_title(w) != NULL)
			{
				json_builder_set_member_name(builder, "title");
				json_builder_add_string_value(builder, lattice_widget_instance_get_custom_title(w));
			}
			if (lattice_widget_instance_has_own_refresh_internal(w))
			{
				json_builder_set_member_name(builder, "refresh");
				json_builder_add_int_value(builder, lattice_widget_instance_get_refresh(w));
			}
			json_builder_set_member_name(builder, "col");
			json_builder_add_int_value(builder, column);
			json_builder_set_member_name(builder, "row");
			json_builder_add_int_value(builder, row);
			json_builder_set_member_name(builder, "w");
			json_builder_add_int_value(builder, width);
			json_builder_set_member_name(builder, "h");
			json_builder_add_int_value(builder, height);
			add_config(builder, lattice_widget_instance_get_stored_config_internal(w));
			json_builder_end_object(builder);
		}
		json_builder_end_array(builder);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	/* the sidebar widgets, rooms in a stable order */
	json_builder_set_member_name(builder, "room_sidebar");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "all");
	json_builder_begin_array(builder);
	for (i = 0; i < self->every_room->len; i++)
		add_template(builder, g_ptr_array_index(self->every_room, i));
	json_builder_end_array(builder);
	json_builder_set_member_name(builder, "rooms");
	json_builder_begin_object(builder);
	room_ids = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->room_templates);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(room_ids, key);
	g_ptr_array_sort(room_ids, compare_strings);
	for (i = 0; i < room_ids->len; i++)
	{
		GPtrArray *list = g_hash_table_lookup(self->room_templates, g_ptr_array_index(room_ids, i));
		guint t;

		json_builder_set_member_name(builder, g_ptr_array_index(room_ids, i));
		json_builder_begin_array(builder);
		for (t = 0; t < list->len; t++)
			add_template(builder, g_ptr_array_index(list, t));
		json_builder_end_array(builder);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/**
 * lattice_dashboard_reset:
 * @self: a #LatticeDashboard
 *
 * Goes back to the default layout (and stores it, for an account, like
 * any edit).
 */
void
lattice_dashboard_reset(
	LatticeDashboard *self
){
	g_return_if_fail(LATTICE_IS_DASHBOARD(self));
	show_default(self);
	schedule_save(self);
}

/* the default layout, shown without being stored (an account with none) */
static void
show_default(
	LatticeDashboard *self
){
	g_autoptr(GHashTable) gone = NULL;
	GHashTableIter iter;
	gpointer value;

	self->quiet++;
	gone = collect_board_widgets(self);
	g_hash_table_iter_init(&iter, gone);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		lattice_widget_instance_set_visible(value, FALSE);
	clear_layout(self);
	fill_default(self);
	rebuild_room_lists(self);
	self->quiet--;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_dashboard_get_synced:
 * @self: a #LatticeDashboard
 *
 * Returns: whether the layout is stored with an account (else it lives
 *   in memory: the demo, or no account)
 */
gboolean
lattice_dashboard_get_synced(
	LatticeDashboard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	return self->client != NULL && !self->newer;
}

/**
 * lattice_dashboard_get_dirty:
 * @self: a #LatticeDashboard
 *
 * Returns: whether an edit has not been stored yet (always %TRUE after an
 *   edit of a layout kept in memory)
 */
gboolean
lattice_dashboard_get_dirty(
	LatticeDashboard *self
){
	g_return_val_if_fail(LATTICE_IS_DASHBOARD(self), FALSE);
	return self->dirty;
}
