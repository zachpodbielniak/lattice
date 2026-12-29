/* lattice-lrg-viewer.c - one picture, as large as the window
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Opened by a click on a picture.  It shows the original (not the server's
 * thumbnail), decoded at VIEWER_SIDE at most, over a dimmed window.  The
 * wheel zooms at the pointer, a drag moves, Left and Right go to the other
 * pictures of the room, a click beside the picture or Escape closes.
 *
 * Only what the room sent is ever asked for, and only mxc://
 * (lattice_lrg_media_get_original()).  The lock, another room or another
 * page closes it.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define BAR_HEIGHT (46.0f)

enum
{
	HIT_CLOSE = 1,
	HIT_BEFORE,
	HIT_AFTER,
	HIT_IN,
	HIT_OUT,
	HIT_FIT,
	HIT_SAVE,
	HIT_COPY,
	HIT_PICTURE
};

typedef struct
{
	gchar              *key;      /* the message; NULL for an avatar */
	gchar              *room_id;  /* the room it was sent in, or NULL */
	gchar              *mxc;
	gchar              *mime;
	gchar              *title;
	LatticeLrgViewport  port;
	gboolean            fitted;   /* the picture's own size is known */
	gboolean            dragging;
	gfloat              drag_x;
	gfloat              drag_y;
	LrgSpring           open;
} Viewer;

static void
viewer_free(
	gpointer data
){
	Viewer *v = data;

	g_free(v->key);
	g_free(v->room_id);
	g_free(v->mxc);
	g_free(v->mime);
	g_free(v->title);
	g_free(v);
}

static Viewer *
viewer_of(
	LatticeLrgBackend *self
){
	return self->viewer_view != NULL ? self->viewer_view->data : NULL;
}

gboolean
lattice_lrg_viewer_is_open(
	LatticeLrgBackend *self
){
	return viewer_of(self) != NULL;
}

void
lattice_lrg_close_viewer(
	LatticeLrgBackend *self
){
	if (!lattice_lrg_viewer_is_open(self))
		return;
	viewer_free(g_steal_pointer(&self->viewer_view->data));
	lrg_widget_set_visible(LRG_WIDGET(self->viewer_view), FALSE);
	lattice_lrg_wake(self);
}

/* Shows any picture, e.g. an avatar.  @room_id: the room it was sent in,
 * which says whether it may play, or NULL. */
void
lattice_lrg_view_picture(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *mxc,
	const gchar       *mime,
	const gchar       *title
){
	Viewer *v;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self))
		return;
	lattice_lrg_close_viewer(self);
	lattice_lrg_close_menu(self);
	v = g_new0(Viewer, 1);
	v->room_id = g_strdup(room_id);
	v->mxc = g_strdup(mxc);
	v->mime = g_strdup(mime);
	v->title = g_strdup(title != NULL ? title : "Picture");
	lrg_spring_init_full(&v->open, 0.0f, 0.22f, 1.0f);
	lrg_spring_set_target(&v->open, 1.0f);
	self->viewer_view->data = v;
	lrg_canvas_set_focused_widget(self->canvas, NULL);
	lrg_widget_set_visible(LRG_WIDGET(self->viewer_view), TRUE);
	lattice_lrg_shell_relayout(self);
}

/* Shows a message's picture. */
void
lattice_lrg_view_message(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	const gchar *name = lattice_timeline_item_get_media_filename(item);
	Viewer *v;

	if (!lattice_lrg_is_picture(item))
		return;
	lattice_lrg_view_picture(self, self->pane != NULL ? self->pane->room_id : NULL,
	                         lattice_timeline_item_get_media_mxc(item), lattice_timeline_item_get_media_mimetype(item),
	                         name != NULL && *name != '\0' ? name : lattice_timeline_item_get_body(item));
	v = viewer_of(self);
	if (v != NULL)
		v->key = g_strdup(lattice_timeline_cursor_key(item));
}

static void
go(
	LatticeLrgBackend *self,
	gint               step
){
	Viewer *v = viewer_of(self);
	gint at = v != NULL && v->key != NULL && self->pane->timeline != NULL
	          ? lattice_lrg_next_picture(G_LIST_MODEL(self->pane->timeline), v->key, step) : -1;
	g_autoptr(LatticeTimelineItem) item = NULL;

	if (at < 0)
		return;
	item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), (guint)at);
	lattice_lrg_view_message(self, item);
	/* one after the other, not each one opening anew */
	v = viewer_of(self);
	if (v != NULL)
		lrg_spring_snap(&v->open, 1.0f);
}

static void
save(
	LatticeLrgBackend *self
){
	Viewer *v = viewer_of(self);
	g_autofree gchar *mxc = NULL;
	g_autofree gchar *title = NULL;

	if (v == NULL)
		return;
	mxc = g_strdup(v->mxc);
	title = g_strdup(v->title);
	lattice_lrg_close_viewer(self);
	lattice_commands_save_attachment(self->commands, mxc, title);
}

/* ── drawing ──────────────────────────────────────────────────────────── */

static void
viewer_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	Viewer *v = view->data;
	GrlTexture *texture;
	gboolean failed = FALSE;
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor veil;
	gfloat room = MAX(1.0f, height - BAR_HEIGHT);
	gfloat at;

	if (v == NULL)
		return;
	veil = lattice_lrg_color(p->window, 0.86 * CLAMP(v->open.value, 0.0f, 1.0f));
	lrg_paint_list_rect(list, x, y, width, height, 0.0f, &veil);
	texture = lattice_lrg_media_get_original(self, v->room_id, v->mxc, v->mime, &failed);
	if (texture != NULL)
	{
		gfloat shown = 0.94f + 0.06f * v->open.value;
		gfloat w;
		gfloat h;

		if (!v->fitted)
		{
			lattice_lrg_viewport_fit(&v->port, grl_texture_get_width(texture), grl_texture_get_height(texture), width, room);
			v->fitted = TRUE;
		}
		lattice_lrg_viewport_resize(&v->port, width, room);
		w = (gfloat)(v->port.picture_width * v->port.zoom) * shown;
		h = (gfloat)(v->port.picture_height * v->port.zoom) * shown;
		at = x + width * 0.5f + (gfloat)v->port.x - w * 0.5f;
		(void)lattice_lrg_view_hit(view, at, y + BAR_HEIGHT + room * 0.5f + (gfloat)v->port.y - h * 0.5f, w, h,
		                           HIT_PICTURE, NULL);
		lrg_paint_list_push_clip(list, x, y + BAR_HEIGHT, width, room);
		lrg_paint_list_image(list, texture, NULL, at, y + BAR_HEIGHT + room * 0.5f + (gfloat)v->port.y - h * 0.5f, w, h,
		                     6.0f, NULL);
		lrg_paint_list_pop_clip(list);
	}
	else
	{
		const gchar *text = failed ? "This picture could not be shown" : "Loading\xe2\x80\xa6";
		gfloat w = lattice_lrg_label_width(self, text, 14.0f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, text, x + (width - w) * 0.5f, y + height * 0.5f, 0.0f, 14.0f, LRG_FACE_REGULAR,
		                        &fg);
	}

	/* the bar: what it is, and what can be done with it */
	lattice_lrg_paint_sheet(self, list, x + 8.0f, y + 6.0f, width - 16.0f, BAR_HEIGHT - 8.0f);
	at = x + width - 16.0f;
	at -= 34.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_CROSS, NULL, at, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_CLOSE);
	at -= 36.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_DOWNLOAD, NULL, at, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_SAVE);
	lattice_lrg_view_tip(view, "Save");
	at -= 36.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_FILE, NULL, at, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_COPY);
	lattice_lrg_view_tip(view, "Copy the picture");
	at -= 36.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_PLUS, NULL, at, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_IN);
	if (v->fitted)
	{
		g_autofree gchar *zoom = g_strdup_printf("%d%%", (gint)lround(v->port.zoom * 100.0));

		at -= 58.0f;
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, zoom, at, y + 8.0f, 56.0f, 32.0f, FALSE, HIT_FIT);
	}
	at -= 36.0f;
	lattice_lrg_paint_button(view, list, LRG_ICON_MINUS, NULL, at, y + 8.0f, 32.0f, 32.0f, FALSE, HIT_OUT);
	lattice_lrg_paint_label(self, list, v->title, x + 24.0f, y + 15.0f, MAX(40.0f, at - x - 36.0f), 14.0f, LRG_FACE_BOLD, &fg);
	if (v->key != NULL && self->pane->timeline != NULL)
	{
		if (lattice_lrg_next_picture(G_LIST_MODEL(self->pane->timeline), v->key, -1) >= 0)
			lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_LEFT, NULL, x + 12.0f, y + height * 0.5f - 22.0f, 44.0f,
			                         44.0f, FALSE, HIT_BEFORE);
		if (lattice_lrg_next_picture(G_LIST_MODEL(self->pane->timeline), v->key, 1) >= 0)
			lattice_lrg_paint_button(view, list, LRG_ICON_CHEVRON_RIGHT, NULL, x + width - 56.0f, y + height * 0.5f - 22.0f,
			                         44.0f, 44.0f, FALSE, HIT_AFTER);
	}
}

static gboolean
viewer_step(
	LatticeLrgView *view,
	gfloat          delta
){
	Viewer *v = view->data;

	if (v == NULL)
		return FALSE;
	if (!view->lattice->effects.animations)
	{
		lrg_spring_snap(&v->open, 1.0f);
		return FALSE;
	}
	return lrg_spring_step(&v->open, delta);
}

/* ── input ────────────────────────────────────────────────────────────── */

/* From the window's coordinates to those from the middle of the picture's
 * room, which the viewport counts in. */
static void
from_middle(
	LatticeLrgView   *view,
	const LrgUIEvent *event,
	gdouble          *x,
	gdouble          *y
){
	gfloat w = lrg_widget_get_width(LRG_WIDGET(view));
	gfloat h = lrg_widget_get_height(LRG_WIDGET(view));

	*x = lrg_ui_event_get_x(event) - lrg_widget_get_world_x(LRG_WIDGET(view)) - w * 0.5f;
	*y = lrg_ui_event_get_y(event) - lrg_widget_get_world_y(LRG_WIDGET(view)) - BAR_HEIGHT - (h - BAR_HEIGHT) * 0.5f;
}

/* The viewer takes the pointer everywhere. */
static gboolean
viewer_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Viewer *v = view->data;
	const LatticeLrgHit *at;
	const LatticeLrgHit *hit;
	gdouble x;
	gdouble y;

	if (v == NULL)
		return FALSE;
	at = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
	hit = lattice_lrg_view_clicked(view, event);
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_SCROLL:
		from_middle(view, event, &x, &y);
		if (v->fitted)
			lattice_lrg_viewport_zoom(&v->port, pow(1.2, lrg_ui_event_get_scroll_y(event)), x, y);
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		if (at == NULL)
			lattice_lrg_close_viewer(self);
		else if (at->id == HIT_PICTURE)
		{
			v->dragging = TRUE;
			v->drag_x = lrg_ui_event_get_x(event);
			v->drag_y = lrg_ui_event_get_y(event);
		}
		return TRUE;
	case LRG_UI_EVENT_MOUSE_MOVE:
		if (v->dragging)
		{
			lattice_lrg_viewport_pan(&v->port, lrg_ui_event_get_x(event) - v->drag_x, lrg_ui_event_get_y(event) - v->drag_y);
			v->drag_x = lrg_ui_event_get_x(event);
			v->drag_y = lrg_ui_event_get_y(event);
		}
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		v->dragging = FALSE;
		break;
	default:
		return TRUE;
	}
	switch (hit != NULL ? hit->id : 0)
	{
	case HIT_CLOSE:
		lattice_lrg_close_viewer(self);
		break;
	case HIT_BEFORE:
		go(self, -1);
		break;
	case HIT_AFTER:
		go(self, 1);
		break;
	case HIT_COPY:
		lattice_lrg_media_copy(self, v->mxc);
		break;
	case HIT_SAVE:
		save(self);
		break;
	default:
		if (hit != NULL && v->fitted && hit->id != HIT_PICTURE)
			(void)lattice_lrg_viewer_key(self, hit->id == HIT_IN ? "+" : hit->id == HIT_OUT ? "-" : "0");
		break;
	}
	return TRUE;
}

/* Keys while a picture is shown: it takes them all. */
gboolean
lattice_lrg_viewer_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	Viewer *v = viewer_of(self);

	if (v == NULL)
		return FALSE;
	lattice_lrg_wake(self);
	if (strcmp(key, "ESC") == 0 || strcmp(key, "q") == 0 || strcmp(key, "C-g") == 0 || strcmp(key, "RET") == 0)
		lattice_lrg_close_viewer(self);
	else if (strcmp(key, "Left") == 0 || strcmp(key, "h") == 0 || strcmp(key, "k") == 0)
		go(self, -1);
	else if (strcmp(key, "Right") == 0 || strcmp(key, "l") == 0 || strcmp(key, "j") == 0)
		go(self, 1);
	else if (strcmp(key, "s") == 0 || strcmp(key, "C-s") == 0)
		save(self);
	else if (strcmp(key, "c") == 0 || strcmp(key, "C-c") == 0)
		lattice_lrg_media_copy(self, v->mxc);
	else if (!v->fitted)
		return TRUE;
	else if (strcmp(key, "+") == 0 || strcmp(key, "=") == 0)
		lattice_lrg_viewport_zoom(&v->port, 1.25, 0.0, 0.0);
	else if (strcmp(key, "-") == 0)
		lattice_lrg_viewport_zoom(&v->port, 0.8, 0.0, 0.0);
	else if (strcmp(key, "0") == 0)
		lattice_lrg_viewport_fit(&v->port, v->port.picture_width, v->port.picture_height, v->port.width, v->port.height);
	else if (strcmp(key, "1") == 0)
		lattice_lrg_viewport_zoom(&v->port, 1.0 / v->port.zoom, 0.0, 0.0);
	else if (strcmp(key, "Up") == 0)
		lattice_lrg_viewport_pan(&v->port, 0.0, 80.0);
	else if (strcmp(key, "Down") == 0)
		lattice_lrg_viewport_pan(&v->port, 0.0, -80.0);
	return TRUE;
}

static const LatticeLrgViewFuncs viewer_funcs = { NULL, NULL, viewer_paint, NULL, viewer_step, viewer_event };

void
lattice_lrg_viewer_build(
	LatticeLrgBackend *self
){
	self->viewer_view = lattice_lrg_view_new(self, &viewer_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->viewer_view));
	g_object_unref(self->viewer_view);
	lrg_widget_set_visible(LRG_WIDGET(self->viewer_view), FALSE);
}
