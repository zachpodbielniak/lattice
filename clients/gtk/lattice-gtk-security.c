/* lattice-gtk-security.c - Security & Privacy, verification dialogs, shields and the send confirmation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation of liblattice's LatticeSecurityCenter and
 * LatticeVerificationSession; every decision and every text the user
 * reads about state comes from the library.
 *
 *   Security & Privacy   this session (verified or not, its fingerprint),
 *                        recovery (set up, reset, enter the recovery key),
 *                        key backup (status, turn on, restore), sessions
 *                        (verify, rename, sign out)
 *   recovery key         shown once, selectable, a Copy button, closable
 *                        only after "I saved it"; the string is freed with
 *                        lattice_secret_free() when the dialog closes
 *   verification         one dialog for every state: accept, emoji (seven
 *                        tiles with names) or numbers, the QR code drawn
 *                        module by module with GtkSnapshot, waiting,
 *                        done, cancelled with the reason.  When the other
 *                        side shows a code: "Scan with camera" (GST=1)
 *                        and "Scan from image file…"
 *                        (lattice-gtk-scan.c; decoded by liblattice)
 *   banner               "verify this session" on a new, untrusted login
 *   toasts               an incoming verification request
 *   shields              the room header and member rows
 *   send confirmation    unverified sessions in the room: send anyway,
 *                        verify, or cancel
 */

#include "lattice-gtk-private.h"
#ifdef LATTICE_GTK_IOS
#include "../ios/lattice-ios.h"
#endif

#include <string.h>

/* ── the QR code as a paintable ──────────────────────────────────────── */

#define LATTICE_TYPE_GTK_QR (lattice_gtk_qr_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkQr, lattice_gtk_qr, LATTICE, GTK_QR, GObject)

/*
 * LatticeGtkQr:
 *
 * The module bitmap from lattice_verification_session_get_qr_modules(),
 * drawn as dark squares on white with a four-module quiet zone.  The
 * modules encode a one-time secret: they are never saved anywhere and
 * the copy is wiped on finalize.
 */
struct _LatticeGtkQr
{
	GObject  parent_instance;
	guint8  *modules;
	guint    width;
};

static void lattice_gtk_qr_paintable_init(GdkPaintableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkQr, lattice_gtk_qr, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, lattice_gtk_qr_paintable_init))

static void
lattice_gtk_qr_finalize(
	GObject *object
){
	LatticeGtkQr *self = LATTICE_GTK_QR(object);

	if (self->modules != NULL)
	{
		memset(self->modules, 0, (gsize)self->width * self->width);
		g_free(self->modules);
	}
	G_OBJECT_CLASS(lattice_gtk_qr_parent_class)->finalize(object);
}

static void
lattice_gtk_qr_class_init(
	LatticeGtkQrClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_gtk_qr_finalize;
}

static void
lattice_gtk_qr_init(
	LatticeGtkQr *self
){
}

static void
qr_snapshot(
	GdkPaintable *paintable,
	GdkSnapshot  *snapshot,
	gdouble       width,
	gdouble       height
){
	LatticeGtkQr *self = LATTICE_GTK_QR(paintable);
	GdkRGBA white = { 1, 1, 1, 1 };
	GdkRGBA black = { 0, 0, 0, 1 };
	gdouble side;
	gdouble cell;
	gdouble x0;
	gdouble y0;
	guint total;
	guint x;
	guint y;

	if (self->width == 0)
		return;
	total = self->width + 8;
	side = MIN(width, height);
	cell = side / total;
	x0 = (width - cell * total) / 2;
	y0 = (height - cell * total) / 2;
	gtk_snapshot_append_color(GTK_SNAPSHOT(snapshot), &white, &GRAPHENE_RECT_INIT(x0, y0, cell * total, cell * total));
	for (y = 0; y < self->width; y++)
		for (x = 0; x < self->width; x++)
			if (self->modules[y * self->width + x])
				gtk_snapshot_append_color(GTK_SNAPSHOT(snapshot), &black,
				                          &GRAPHENE_RECT_INIT(x0 + (x + 4) * cell, y0 + (y + 4) * cell,
				                                              cell + 0.5, cell + 0.5));
}

static gint
qr_intrinsic(
	GdkPaintable *paintable
){
	return 260;
}

static void
lattice_gtk_qr_paintable_init(
	GdkPaintableInterface *iface
){
	iface->snapshot = qr_snapshot;
	iface->get_intrinsic_width = qr_intrinsic;
	iface->get_intrinsic_height = qr_intrinsic;
}

static GdkPaintable *
qr_new(
	GBytes *modules,
	guint   width
){
	LatticeGtkQr *self;

	self = g_object_new(LATTICE_TYPE_GTK_QR, NULL);
	self->width = width;
	self->modules = g_memdup2(g_bytes_get_data(modules, NULL), (gsize)width * width);
	return GDK_PAINTABLE(self);
}

/**
 * lattice_gtk_qr_paintable_new:
 * @modules: lattice_qr_encode() modules (a one-time secret)
 * @width: their side
 *
 * A paintable drawing a QR code (the copy is wiped when it is freed);
 * shared by verification and sign in with QR.
 *
 * Returns: (transfer full): the paintable
 */
GdkPaintable *
lattice_gtk_qr_paintable_new(
	GBytes *modules,
	guint   width
){
	return qr_new(modules, width);
}

/* ── shields ─────────────────────────────────────────────────────────── */

/**
 * lattice_gtk_shield_update:
 * @image: a GtkImage
 * @level: the trust level from liblattice
 *
 * Draws a room or member shield: green for all verified, amber for some
 * unverified, red for an identity reset; hidden when not encrypted.
 */
void
lattice_gtk_shield_update(
	GtkWidget         *image,
	LatticeTrustLevel  level
){
	gtk_widget_remove_css_class(image, "lattice-shield-verified");
	gtk_widget_remove_css_class(image, "lattice-shield-unverified");
	gtk_widget_remove_css_class(image, "lattice-shield-changed");
	gtk_widget_remove_css_class(image, "lattice-encrypted-badge");
	switch (level)
	{
	case LATTICE_TRUST_LEVEL_VERIFIED:
		gtk_image_set_from_icon_name(GTK_IMAGE(image), "channel-secure-symbolic");
		gtk_widget_add_css_class(image, "lattice-shield-verified");
		break;
	case LATTICE_TRUST_LEVEL_UNVERIFIED:
		gtk_image_set_from_icon_name(GTK_IMAGE(image), "channel-secure-symbolic");
		gtk_widget_add_css_class(image, "lattice-shield-unverified");
		break;
	case LATTICE_TRUST_LEVEL_IDENTITY_CHANGED:
		gtk_image_set_from_icon_name(GTK_IMAGE(image), "dialog-warning-symbolic");
		gtk_widget_add_css_class(image, "lattice-shield-changed");
		break;
	case LATTICE_TRUST_LEVEL_NONE:
	default:
		gtk_widget_set_visible(image, FALSE);
		return;
	}
	gtk_widget_set_tooltip_text(image, lattice_trust_level_describe(level));
	gtk_widget_set_visible(image, TRUE);
}

/* ── the verification dialog ─────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend          *backend;
	LatticeVerificationSession *session;
	AdwDialog                  *dialog;
	GtkWidget                  *box;      /* rebuilt on every state */
	GtkWidget                  *actions;  /* the bar that holds the buttons */
	gboolean                    decimals;
	gulong                      state_id;
} VerifyView;

static void verify_rebuild(VerifyView *view);

static void
verify_view_free(
	gpointer data
){
	VerifyView *view = data;

	if (view->state_id != 0)
		g_signal_handler_disconnect(view->session, view->state_id);
	/* closing the dialog abandons an unfinished flow */
	lattice_verification_session_cancel(view->session);
	g_object_unref(view->session);
	g_free(view);
}

static void
on_verify_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	verify_rebuild(user_data);
}

static GtkWidget *
pill_button(
	const gchar *label,
	const gchar *css
){
	GtkWidget *button = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(button, "pill");
	if (css != NULL)
		gtk_widget_add_css_class(button, css);
	return button;
}

static void
verify_error(
	VerifyView *view,
	GError     *error
){
	if (error != NULL)
		lattice_gtk_toast(view->backend, error->message);
}

static void
on_verify_accept(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_verification_session_accept(view->session, &error))
		verify_error(view, error);
}

static void
on_verify_start(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_verification_session_start_sas(view->session, &error))
		verify_error(view, error);
}

static void
on_verify_match(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_verification_session_confirm(view->session, &error))
		verify_error(view, error);
}

static void
on_verify_mismatch(
	GtkButton *button,
	gpointer   user_data
){
	lattice_verification_session_mismatch(((VerifyView *)user_data)->session);
}

static void
on_verify_reciprocate(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_verification_session_confirm_reciprocation(view->session, &error))
		verify_error(view, error);
}

static void
on_verify_scan_camera(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;

	lattice_gtk_scan_camera(view->backend, G_OBJECT(view->session));
}

static void
on_verify_scan_file(
	GtkButton *button,
	gpointer   user_data
){
	VerifyView *view = user_data;

	lattice_gtk_scan_file(view->backend, G_OBJECT(view->session));
}

static void
on_verify_cancel(
	GtkButton *button,
	gpointer   user_data
){
	lattice_verification_session_cancel(((VerifyView *)user_data)->session);
}

static void
on_verify_close(
	GtkButton *button,
	gpointer   user_data
){
	adw_dialog_close(((VerifyView *)user_data)->dialog);
}

static void
on_decimals_toggled(
	GtkToggleButton *toggle,
	gpointer         user_data
){
	VerifyView *view = user_data;

	view->decimals = gtk_toggle_button_get_active(toggle);
	verify_rebuild(view);
}

/* Seven tiles: the emoji, its name below; as many to a line as fit. */
static GtkWidget *
emoji_grid(
	LatticeVerificationSession *session
){
	g_auto(GStrv) emoji = NULL;
	g_auto(GStrv) names = NULL;
	GtkWidget *grid;
	guint i;

	/* a row of seven is 600 px, and a phone is 344 */
	emoji = lattice_verification_session_get_emoji(session);
	names = lattice_verification_session_get_emoji_names(session);
	grid = lattice_gtk_wrap_row_new(8);
	for (i = 0; emoji != NULL && emoji[i] != NULL && names != NULL && names[i] != NULL; i++)
	{
		GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		GtkWidget *symbol = gtk_label_new(emoji[i]);
		GtkWidget *name = gtk_label_new(names[i]);

		gtk_widget_add_css_class(tile, "lattice-sas-tile");
		gtk_widget_add_css_class(symbol, "lattice-sas-emoji");
		gtk_widget_add_css_class(name, "lattice-sas-name");
		gtk_label_set_wrap(GTK_LABEL(name), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(name), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_justify(GTK_LABEL(name), GTK_JUSTIFY_CENTER);
		gtk_label_set_max_width_chars(GTK_LABEL(name), 9);
		gtk_box_append(GTK_BOX(tile), symbol);
		gtk_box_append(GTK_BOX(tile), name);
		adw_wrap_box_append(ADW_WRAP_BOX(grid), tile);
	}
	return grid;
}

static GtkWidget *
decimals_line(
	LatticeVerificationSession *session
){
	guint a;
	guint b;
	guint c;
	g_autofree gchar *text = NULL;
	GtkWidget *label;

	if (!lattice_verification_session_get_decimals(session, &a, &b, &c))
		return gtk_label_new("");
	text = g_strdup_printf("%u  \xc2\xb7  %u  \xc2\xb7  %u", a, b, c);
	label = gtk_label_new(text);
	gtk_widget_add_css_class(label, "lattice-sas-decimals");
	return label;
}

static GtkWidget *
spinner_row(void)
{
	GtkWidget *spinner = adw_spinner_new();

	gtk_widget_set_size_request(spinner, 32, 32);
	gtk_widget_set_halign(spinner, GTK_ALIGN_CENTER);
	return spinner;
}

static GtkWidget *
big_icon(
	const gchar *name,
	const gchar *css
){
	GtkWidget *icon = gtk_image_new_from_icon_name(name);

	gtk_image_set_pixel_size(GTK_IMAGE(icon), 64);
	if (css != NULL)
		gtk_widget_add_css_class(icon, css);
	return icon;
}

/*
 * verify_rebuild:
 *
 * The dialog's body for the session's state, with the library's status
 * line on top, and its buttons in the bar below, which never scrolls.
 */
static void
verify_rebuild(
	VerifyView *view
){
	GtkWidget *child;
	GtkWidget *status;
	GtkWidget *row;
	GtkWidget *button;
	g_autofree gchar *text = NULL;
	LatticeVerificationSession *s;

	s = view->session;
	while ((child = gtk_widget_get_first_child(view->box)) != NULL)
		gtk_box_remove(GTK_BOX(view->box), child);
	adw_dialog_set_title(view->dialog, lattice_verification_session_get_title(s));
	text = lattice_verification_session_dup_status_text(s);
	status = gtk_label_new(text);
	gtk_label_set_wrap(GTK_LABEL(status), TRUE);
	gtk_label_set_justify(GTK_LABEL(status), GTK_JUSTIFY_CENTER);
	gtk_label_set_max_width_chars(GTK_LABEL(status), 52);
	row = lattice_gtk_wrap_row_new(12);
	gtk_widget_set_margin_start(row, 12);
	gtk_widget_set_margin_end(row, 12);
	gtk_widget_set_margin_top(row, 12);
	gtk_widget_set_margin_bottom(row, 18);

	switch (lattice_verification_session_get_state(s))
	{
	case LATTICE_VERIFICATION_STATE_REQUESTED:
		gtk_box_append(GTK_BOX(view->box), big_icon("system-users-symbolic", NULL));
		gtk_box_append(GTK_BOX(view->box), status);
		if (lattice_verification_session_get_incoming(s))
		{
			button = pill_button("Decline", NULL);
			g_signal_connect(button, "clicked", G_CALLBACK(on_verify_cancel), view);
			adw_wrap_box_append(ADW_WRAP_BOX(row), button);
			button = pill_button("Accept", "suggested-action");
			g_signal_connect(button, "clicked", G_CALLBACK(on_verify_accept), view);
			adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		}
		else
		{
			gtk_box_append(GTK_BOX(view->box), spinner_row());
			button = pill_button("Cancel", NULL);
			g_signal_connect(button, "clicked", G_CALLBACK(on_verify_cancel), view);
			adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		}
		break;
	case LATTICE_VERIFICATION_STATE_READY:
		gtk_box_append(GTK_BOX(view->box), status);
		if (lattice_verification_session_can_show_qr(s))
		{
			g_autoptr(GBytes) modules = NULL;
			g_autoptr(GError) error = NULL;
			guint width;

			modules = lattice_verification_session_get_qr_modules(s, &width, &error);
			if (modules != NULL)
			{
				g_autoptr(GdkPaintable) qr = qr_new(modules, width);
				GtkWidget *picture = gtk_picture_new_for_paintable(qr);
				GtkWidget *hint = gtk_label_new("Scan this code with your other session, or compare emoji.");

				gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
				gtk_label_set_justify(GTK_LABEL(hint), GTK_JUSTIFY_CENTER);

				gtk_widget_set_size_request(picture, 260, 260);
				gtk_widget_set_halign(picture, GTK_ALIGN_CENTER);
				gtk_widget_add_css_class(picture, "lattice-qr");
				gtk_box_append(GTK_BOX(view->box), picture);
				gtk_widget_add_css_class(hint, "dim-label");
				gtk_box_append(GTK_BOX(view->box), hint);
			}
		}
		/* their code, read here: the camera or a picture of it */
		if (lattice_verification_session_can_scan_qr(s) && lattice_qr_can_decode())
		{
			GtkWidget *scan_row = lattice_gtk_wrap_row_new(12);

			if (lattice_gtk_scan_camera_available())
			{
				button = pill_button("Scan with camera", NULL);
				g_signal_connect(button, "clicked", G_CALLBACK(on_verify_scan_camera), view);
				adw_wrap_box_append(ADW_WRAP_BOX(scan_row), button);
			}
			button = pill_button("Scan from image file\xe2\x80\xa6", NULL);
			g_signal_connect(button, "clicked", G_CALLBACK(on_verify_scan_file), view);
			adw_wrap_box_append(ADW_WRAP_BOX(scan_row), button);
			gtk_box_append(GTK_BOX(view->box), scan_row);
		}
		button = pill_button("Cancel", NULL);
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_cancel), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		button = pill_button("Compare emoji", "suggested-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_start), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	case LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED:
	{
		GtkWidget *toggle;

		gtk_box_append(GTK_BOX(view->box), status);
		gtk_box_append(GTK_BOX(view->box), view->decimals ? decimals_line(s) : emoji_grid(s));
		toggle = gtk_toggle_button_new_with_label(view->decimals ? "Compare emoji instead"
		                                                         : "Compare numbers instead");
		gtk_widget_add_css_class(toggle, "flat");
		gtk_widget_set_halign(toggle, GTK_ALIGN_CENTER);
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(toggle), view->decimals);
		g_signal_connect(toggle, "toggled", G_CALLBACK(on_decimals_toggled), view);
		gtk_box_append(GTK_BOX(view->box), toggle);
		button = pill_button("They don\xe2\x80\x99t match", "destructive-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_mismatch), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		button = pill_button("They match", "suggested-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_match), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	}
	case LATTICE_VERIFICATION_STATE_RECIPROCATED:
		gtk_box_append(GTK_BOX(view->box), big_icon("camera-photo-symbolic", NULL));
		gtk_box_append(GTK_BOX(view->box), status);
		button = pill_button("No", "destructive-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_cancel), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		button = pill_button("Yes, it scanned", "suggested-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_reciprocate), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	case LATTICE_VERIFICATION_STATE_DONE:
		gtk_box_append(GTK_BOX(view->box), big_icon("object-select-symbolic", "lattice-shield-verified"));
		gtk_box_append(GTK_BOX(view->box), status);
		button = pill_button("Done", "suggested-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_close), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	case LATTICE_VERIFICATION_STATE_CANCELLED:
		gtk_box_append(GTK_BOX(view->box), big_icon("dialog-error-symbolic", "lattice-shield-changed"));
		gtk_box_append(GTK_BOX(view->box), status);
		button = pill_button("Close", NULL);
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_close), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	case LATTICE_VERIFICATION_STATE_STARTED:
	case LATTICE_VERIFICATION_STATE_CONFIRMED:
	default:
		gtk_box_append(GTK_BOX(view->box), spinner_row());
		gtk_box_append(GTK_BOX(view->box), status);
		button = pill_button("Cancel", NULL);
		g_signal_connect(button, "clicked", G_CALLBACK(on_verify_cancel), view);
		adw_wrap_box_append(ADW_WRAP_BOX(row), button);
		break;
	}
	adw_bin_set_child(ADW_BIN(view->actions), row);
}

/**
 * lattice_gtk_verification_show:
 * @self: the backend
 * @session: a verification session (incoming or outgoing)
 *
 * Opens the verification dialog; it follows the session to the end.
 */
void
lattice_gtk_verification_show(
	LatticeGtkBackend          *self,
	LatticeVerificationSession *session
){
	VerifyView *view;
	GtkWidget *toolbar;
	GtkWidget *clamp;

	view = g_new0(VerifyView, 1);
	view->backend = self;
	view->session = g_object_ref(session);
	view->dialog = adw_dialog_new();
	adw_dialog_set_content_width(view->dialog, 620);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	view->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
	gtk_widget_set_margin_start(view->box, 24);
	gtk_widget_set_margin_end(view->box, 24);
	gtk_widget_set_margin_top(view->box, 12);
	gtk_widget_set_margin_bottom(view->box, 12);
	clamp = adw_clamp_new();
	adw_clamp_set_child(ADW_CLAMP(clamp), view->box);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), lattice_gtk_dialog_scroller_new(clamp));
	view->actions = adw_bin_new();
	adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(toolbar), view->actions);
	adw_dialog_set_child(view->dialog, toolbar);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-verify-view", view, verify_view_free);
	view->state_id = g_signal_connect(session, "notify::state", G_CALLBACK(on_verify_state), view);
	verify_rebuild(view);
	adw_dialog_present(view->dialog, self->window);
}

/* Starts verifying @device_id of @user_id and shows the dialog. */
static void
verify_device(
	LatticeGtkBackend *self,
	const gchar       *user_id,
	const gchar       *device_id
){
	LatticeSecurityCenter *security;
	g_autoptr(LatticeVerificationSession) session = NULL;
	g_autoptr(GError) error = NULL;

	security = lattice_app_get_security(self->app);
	if (security == NULL)
		return;
	session = lattice_security_center_verify_device(security, user_id, device_id, &error);
	if (session == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	lattice_gtk_verification_show(self, session);
}

/**
 * lattice_gtk_verify_member:
 * @self: the backend
 * @room_id: a room shared with @user_id
 * @user_id: the member
 *
 * Asks @user_id to verify (in the room) and shows the dialog.
 */
void
lattice_gtk_verify_member(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
){
	LatticeSecurityCenter *security;
	g_autoptr(LatticeVerificationSession) session = NULL;
	g_autoptr(GError) error = NULL;

	security = lattice_app_get_security(self->app);
	if (security == NULL)
		return;
	session = lattice_security_center_verify_user(security, room_id, user_id, &error);
	if (session == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	lattice_gtk_verification_show(self, session);
}

/* ── the recovery key, shown once ────────────────────────────────────── */

typedef struct
{
	gchar     *key;      /* wiped on close */
	gchar     *warning;  /* what the setup could not do (nullable) */
	GtkWidget *label;    /* a reference: it is wiped after the dialog let go of it */
} KeyView;

static void
key_view_free(
	gpointer data
){
	KeyView *view = data;

	gtk_label_set_text(GTK_LABEL(view->label), "");
	g_object_unref(view->label);
	lattice_secret_free(view->key);
	g_free(view->warning);
	g_free(view);
}

static void
on_key_copy(
	GtkButton *button,
	gpointer   user_data
){
	KeyView *view = user_data;

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), view->key);
	gtk_button_set_label(button, "Copied");
}

static void
on_key_saved(
	GtkCheckButton *check,
	gpointer        user_data
){
	gboolean saved = gtk_check_button_get_active(check);

	adw_alert_dialog_set_response_enabled(ADW_ALERT_DIALOG(user_data), "done", saved);
	adw_dialog_set_can_close(ADW_DIALOG(user_data), saved);
}

/**
 * lattice_gtk_recovery_key_show:
 * @self: the backend
 * @key: (transfer full): the recovery key from liblattice; this dialog
 *   owns and wipes it
 * @warning: (nullable): what the setup could not do after it made the key
 *   (lattice_security_center_get_recovery_warning())
 *
 * Shows the recovery key exactly once: selectable, with Copy, and the
 * dialog closes only after "I saved my recovery key".  While the app
 * lock is closed nothing may appear over the lock page: the key waits
 * (lattice_gtk_lock_defer_recovery_key()) and is shown once unlocked.
 */
void
lattice_gtk_recovery_key_show(
	LatticeGtkBackend *self,
	gchar             *key,
	const gchar       *warning
){
	AdwDialog *dialog;
	KeyView *view;
	GtkWidget *box;
	GtkWidget *copy;
	GtkWidget *check;
	GtkWidget *text;

	if (lattice_gtk_lock_defer_recovery_key(self, key, warning))
		return;
	view = g_new0(KeyView, 1);
	view->key = key;
	view->warning = g_strdup(warning);
	dialog = adw_alert_dialog_new("Save your recovery key",
	                              "This is the only time it is shown. With it you can read your encrypted messages "
	                              "on a new session and recover your identity. Keep it somewhere safe: anyone with "
	                              "it can read your messages.");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	view->label = g_object_ref_sink(gtk_label_new(key));
	gtk_label_set_selectable(GTK_LABEL(view->label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(view->label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(view->label), PANGO_WRAP_WORD_CHAR);
	gtk_widget_add_css_class(view->label, "lattice-recovery-key");
	gtk_box_append(GTK_BOX(box), view->label);
	copy = gtk_button_new_with_label("Copy");
	gtk_widget_set_halign(copy, GTK_ALIGN_CENTER);
	g_signal_connect(copy, "clicked", G_CALLBACK(on_key_copy), view);
	gtk_box_append(GTK_BOX(box), copy);
	check = gtk_check_button_new_with_label("I saved my recovery key");
	gtk_box_append(GTK_BOX(box), check);
	text = gtk_label_new("lattice does not keep a copy.");
	gtk_widget_add_css_class(text, "dim-label");
	gtk_box_append(GTK_BOX(box), text);
	if (warning != NULL)
	{
		/* the key is good and must be saved, but not all of it worked */
		text = gtk_label_new(warning);
		gtk_label_set_wrap(GTK_LABEL(text), TRUE);
		gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
		gtk_widget_add_css_class(text, "warning");
		gtk_box_append(GTK_BOX(box), text);
	}
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "done", "Done");
	adw_alert_dialog_set_response_enabled(ADW_ALERT_DIALOG(dialog), "done", FALSE);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "done", ADW_RESPONSE_SUGGESTED);
	adw_dialog_set_can_close(dialog, FALSE);
	g_signal_connect(check, "toggled", G_CALLBACK(on_key_saved), dialog);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-key-view", view, key_view_free);
	adw_dialog_present(dialog, self->window);
}

/**
 * lattice_gtk_recovery_key_take:
 * @dialog: a dialog about to be closed by the app lock
 * @warning: (out) (transfer full) (nullable): what the dialog said with it
 *
 * The app lock closes every dialog; a recovery key not yet confirmed as
 * saved must not go with it (it is shown only once).  Takes the key out
 * of @dialog (which then wipes nothing) so it can be shown again after
 * unlocking.
 *
 * Returns: (transfer full) (nullable): the key, to free with
 *   lattice_secret_free(), or %NULL when @dialog shows no key or the user
 *   already confirmed saving it
 */
gchar *
lattice_gtk_recovery_key_take(
	AdwDialog  *dialog,
	gchar     **warning
){
	KeyView *view = g_object_get_data(G_OBJECT(dialog), "lattice-key-view");

	if (view == NULL || adw_dialog_get_can_close(dialog))
		return NULL;
	*warning = g_steal_pointer(&view->warning);
	return g_steal_pointer(&view->key);
}

/* ── the Security & Privacy dialog ───────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend     *backend;
	LatticeSecurityCenter *security;
	AdwDialog             *dialog;
	GtkWidget             *page;      /* AdwPreferencesPage */
	GPtrArray             *groups;
	gulong                 notify_id;
	gulong                 devices_id;
	GListModel            *devices;
	gulong                 items_id;
	guint                  rebuild_id;
	/* the key backup restore row, updated in place while a restore runs
	 * (rebuilding the page per batch would reset focus and scrolling) */
	GtkWidget             *restore_row;
	GtkWidget             *restore_bar;
	GtkWidget             *restore_spinner;
} SecurityView;

static void security_rebuild(SecurityView *view);

static void
security_view_free(
	gpointer data
){
	SecurityView *view = data;

	if (view->rebuild_id != 0)
		g_source_remove(view->rebuild_id);
	g_signal_handler_disconnect(view->security, view->notify_id);
	g_signal_handler_disconnect(view->security, view->devices_id);
	if (view->devices != NULL && view->items_id != 0)
		g_signal_handler_disconnect(view->devices, view->items_id);
	g_object_unref(view->security);
	g_ptr_array_unref(view->groups);
	g_free(view);
}

static gboolean
rebuild_idle(
	gpointer user_data
){
	SecurityView *view = user_data;

	view->rebuild_id = 0;
	security_rebuild(view);
	return G_SOURCE_REMOVE;
}

static void
queue_rebuild(
	SecurityView *view
){
	if (view->rebuild_id == 0)
		view->rebuild_id = g_idle_add(rebuild_idle, view);
}

/*
 * restore_update:
 *
 * Draws the library's restore progress into the existing row: the
 * status line as subtitle, a spinner while the total is unknown,
 * otherwise the bar with "imported + failed of total".
 */
static void
restore_update(
	SecurityView *view
){
	gdouble fraction;
	guint total;
	guint imported;
	guint failed;
	g_autofree gchar *text = NULL;

	fraction = lattice_security_center_get_restore_progress(view->security, &total, &imported, &failed);
	if (lattice_security_center_get_status_text(view->security) != NULL)
		adw_action_row_set_subtitle(ADW_ACTION_ROW(view->restore_row),
		                            lattice_security_center_get_status_text(view->security));
	gtk_widget_set_visible(view->restore_spinner, fraction < 0.0);
	gtk_widget_set_visible(view->restore_bar, fraction >= 0.0);
	if (fraction >= 0.0)
	{
		gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(view->restore_bar), fraction);
		text = g_strdup_printf("%u / %u", imported + failed, total);
		gtk_progress_bar_set_text(GTK_PROGRESS_BAR(view->restore_bar), text);
	}
}

static void
on_security_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	SecurityView *view = user_data;
	const gchar *name = g_param_spec_get_name(pspec);

	/* progress ticks update the restore row in place; anything else
	 * (including restoring turning on or off) rebuilds the page */
	if (view->restore_row != NULL && lattice_security_center_is_restoring(view->security) &&
	    (g_str_has_prefix(name, "restore-") || g_strcmp0(name, "status-text") == 0))
	{
		restore_update(view);
		return;
	}
	queue_rebuild(view);
}

static void
on_restore_cancel(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	(void)lattice_security_center_cancel_restore(view->security);
}

static void
on_security_devices(
	LatticeSecurityCenter *security,
	const gchar           *user_id,
	gpointer               user_data
){
	queue_rebuild(user_data);
}

static void
on_devices_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	queue_rebuild(user_data);
}

static void
on_op_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_security_center_finish(LATTICE_SECURITY_CENTER(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_gtk_toast(self, error->message);
	else if (lattice_security_center_get_status_text(LATTICE_SECURITY_CENTER(source)) != NULL && error == NULL)
		lattice_gtk_toast(self, lattice_security_center_get_status_text(LATTICE_SECURITY_CENTER(source)));
}

static void
on_setup_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gchar *key;

	key = lattice_security_center_setup_recovery_finish(LATTICE_SECURITY_CENTER(source), result, &error);
	if (key == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_gtk_toast(self, error->message);
		return;
	}
	lattice_gtk_recovery_key_show(self, key,
	                              lattice_security_center_get_recovery_warning(LATTICE_SECURITY_CENTER(source)));
}

/* "Set up recovery": an optional passphrase, then the key. */
static void
on_setup_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;
	GtkWidget *entry;
	gboolean reset;

	entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	reset = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(dialog), "lattice-reset"));
	if (g_strcmp0(response, "go") == 0)
		lattice_security_center_setup_recovery_async(view->security, gtk_editable_get_text(GTK_EDITABLE(entry)), reset,
		                                             NULL, on_setup_done, view->backend);
	gtk_editable_set_text(GTK_EDITABLE(entry), "");
}

static void
setup_dialog(
	SecurityView *view,
	gboolean      reset
){
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *entry;

	dialog = adw_alert_dialog_new(reset ? "Reset your encryption identity?" : "Set up recovery",
	                              reset ? "Everyone who verified you will see that your identity changed and must "
	                                      "verify you again. Messages only your old sessions can read stay "
	                                      "unreadable here. You will get a new recovery key."
	                                    : "lattice makes a recovery key you can use to read your encrypted messages "
	                                      "on new sessions. You may also add a passphrase to remember.");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_box_append(GTK_BOX(box), gtk_label_new("Passphrase (optional)"));
	entry = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(entry), TRUE);
	gtk_box_append(GTK_BOX(box), entry);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "go",
	                               reset ? "Reset" : "Continue", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "go",
	                                         reset ? ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	/* Enter goes on, but never resets */
	if (!reset)
	{
		g_object_set(entry, "activates-default", TRUE, NULL);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "go");
	}
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	g_object_set_data(G_OBJECT(dialog), "lattice-reset", GINT_TO_POINTER(reset));
	g_signal_connect(dialog, "response", G_CALLBACK(on_setup_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_setup_clicked(
	GtkButton *button,
	gpointer   user_data
){
	setup_dialog(user_data, FALSE);
}

static void
on_reset_clicked(
	GtkButton *button,
	gpointer   user_data
){
	setup_dialog(user_data, TRUE);
}

/* "Enter recovery key": the key or the passphrase, wiped from the entry. */
static void
on_unlock_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;
	GtkWidget *entry;
	GtkWidget *check;

	entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	check = g_object_get_data(G_OBJECT(dialog), "lattice-check");
	if (g_strcmp0(response, "unlock") == 0 && *gtk_editable_get_text(GTK_EDITABLE(entry)) != '\0')
		lattice_security_center_unlock_async(view->security, gtk_editable_get_text(GTK_EDITABLE(entry)),
		                                     gtk_check_button_get_active(GTK_CHECK_BUTTON(check)), NULL, on_op_done,
		                                     view->backend);
	gtk_editable_set_text(GTK_EDITABLE(entry), "");
}

static void
unlock_view_free(
	gpointer data
){
	SecurityView *view = data;

	g_object_unref(view->security);
	g_free(view);
}

/**
 * lattice_gtk_unlock_show:
 * @self: the backend
 *
 * Asks for the recovery key (or the passphrase) to unlock this session.
 */
void
lattice_gtk_unlock_show(
	LatticeGtkBackend *self
){
	LatticeSecurityCenter *security;
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *entry;
	GtkWidget *check;
	SecurityView *view;

	security = lattice_app_get_security(self->app);
	if (security == NULL)
		return;
	/* a throw-away view: the response only needs the backend and the center */
	view = g_new0(SecurityView, 1);
	view->backend = self;
	view->security = g_object_ref(security);
	dialog = adw_alert_dialog_new("Enter your recovery key",
	                              "Your recovery key (or recovery passphrase) unlocks your identity and your key "
	                              "backup on this session.");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	entry = gtk_password_entry_new();
	gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(entry), TRUE);
	gtk_box_append(GTK_BOX(box), entry);
	check = gtk_check_button_new_with_label("This is my passphrase, not the key");
	gtk_box_append(GTK_BOX(box), check);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "unlock", "Unlock", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "unlock", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "unlock");
	g_object_set(entry, "activates-default", TRUE, NULL);
	adw_dialog_set_focus(dialog, entry);
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	g_object_set_data(G_OBJECT(dialog), "lattice-check", check);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-view", view, unlock_view_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_unlock_response), view);
	adw_dialog_present(dialog, self->window);
}

static void
on_unlock_clicked(
	GtkButton *button,
	gpointer   user_data
){
	lattice_gtk_unlock_show(((SecurityView *)user_data)->backend);
}

static void
on_restore_clicked(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	if (lattice_security_center_get_key_backup(view->security) == LATTICE_KEY_BACKUP_TRUSTED_NO_KEY)
		lattice_gtk_unlock_show(view->backend);
	else
		lattice_security_center_restore_backup_async(view->security, NULL, NULL, on_op_done, view->backend);
}

/* "Store key": the backup's key goes into the secret storage; the library
 * asks for the recovery key when that is locked. */
static void
on_store_key_clicked(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	(void)button;
	lattice_security_center_store_backup_key_async(view->security, NULL, on_op_done, view->backend);
}

static void
on_backup_on_clicked(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	lattice_security_center_enable_backup_async(view->security, NULL, on_op_done, view->backend);
}

static void
on_device_verify(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	verify_device(view->backend, lattice_security_center_get_user_id(view->security),
	              g_object_get_data(G_OBJECT(button), "lattice-device"));
}

/* ── manual trust: compare fingerprints, or block ───────────────────── */

static void
on_fingerprint_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;
	GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(response, "verify") != 0)
		return;
	if (!lattice_security_center_verify_device_manually(view->security,
	                                                    lattice_security_center_get_user_id(view->security),
	                                                    g_object_get_data(G_OBJECT(dialog), "lattice-device"),
	                                                    gtk_editable_get_text(GTK_EDITABLE(entry)), &error))
		lattice_gtk_toast(view->backend, error->message);
	else
		lattice_gtk_toast(view->backend, "Verified on this device");
	queue_rebuild(view);
}

/* "Verify by fingerprint…": the user types what the other session shows. */
static void
on_device_fingerprint(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;
	AdwDialog *dialog;
	GtkWidget *entry;

	dialog = adw_alert_dialog_new("Verify by fingerprint",
	                              "On the other session, open its security settings and read its fingerprint "
	                              "(its key). Type or paste it here: only an exact match verifies it, on this "
	                              "device only.");
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "abcd efgh ijkl …");
	gtk_entry_set_input_hints(GTK_ENTRY(entry), GTK_INPUT_HINT_NO_SPELLCHECK);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "verify", "Verify", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "verify", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-device",
	                       g_strdup(g_object_get_data(G_OBJECT(button), "lattice-device")), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_fingerprint_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_device_block(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;
	g_autoptr(GError) error = NULL;
	gboolean blocked = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "lattice-blocked"));

	if (!lattice_security_center_block_device(view->security, lattice_security_center_get_user_id(view->security),
	                                          g_object_get_data(G_OBJECT(button), "lattice-device"), !blocked,
	                                          &error))
		lattice_gtk_toast(view->backend, error->message);
	queue_rebuild(view);
}

static void
on_rename_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;
	GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");

	if (g_strcmp0(response, "rename") == 0)
		lattice_security_center_rename_device_async(view->security, g_object_get_data(G_OBJECT(dialog), "lattice-device"),
		                                            gtk_editable_get_text(GTK_EDITABLE(entry)), NULL, on_op_done,
		                                            view->backend);
}

static void
on_device_rename(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;
	AdwDialog *dialog;
	GtkWidget *entry;

	dialog = adw_alert_dialog_new("Rename session", "Other people in your encrypted rooms can see session names.");
	entry = gtk_entry_new();
	gtk_editable_set_text(GTK_EDITABLE(entry), g_object_get_data(G_OBJECT(button), "lattice-name"));
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "rename", "Rename", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "rename", ADW_RESPONSE_SUGGESTED);
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-device",
	                       g_strdup(g_object_get_data(G_OBJECT(button), "lattice-device")), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_rename_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_signout_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;

	if (g_strcmp0(response, "signout") == 0)
		lattice_security_center_delete_device_async(view->security,
		                                            g_object_get_data(G_OBJECT(dialog), "lattice-device"), NULL,
		                                            on_op_done, view->backend);
}

static void
on_device_signout(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;
	AdwDialog *dialog;

	dialog = adw_alert_dialog_new("Sign out this session?",
	                              "It loses access to your account and your encrypted messages. Your homeserver "
	                              "may ask for your password.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "signout", "Sign out", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "signout", ADW_RESPONSE_DESTRUCTIVE);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-device",
	                       g_strdup(g_object_get_data(G_OBJECT(button), "lattice-device")), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_signout_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_link_device(
	GtkButton *button,
	gpointer   user_data
){
	SecurityView *view = user_data;

	lattice_gtk_link_device_show(view->backend);
}

/* The options are Preferences' alone; this dialog makes way for them. */
static void
on_privacy_settings(
	AdwActionRow *row,
	gpointer      user_data
){
	SecurityView *view = user_data;
	LatticeGtkBackend *self = view->backend;

	(void)row;
	/* closing frees @view */
	adw_dialog_force_close(view->dialog);
	if (!lattice_gtk_is_locked(self))
		adw_dialog_present(lattice_gtk_prefs_new(self, "security"), self->window);
}

static void
on_dehydrated_confirmed(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	SecurityView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(response, "on") == 0 &&
	    !lattice_config_set_boolean(lattice_app_get_config(view->backend->app), "security.dehydrated_device", TRUE,
	                                &error))
		lattice_gtk_toast(view->backend, error->message);
	/* off: the library deletes the server's device and keeps the key */
	if (g_strcmp0(response, "off") == 0 &&
	    !lattice_config_set_boolean(lattice_app_get_config(view->backend->app), "security.dehydrated_device", FALSE,
	                                &error))
		lattice_gtk_toast(view->backend, error->message);
	/* off and forget the key: one library call */
	if (g_strcmp0(response, "forget") == 0)
		lattice_security_center_delete_dehydrated_async(view->security, TRUE, NULL, on_op_done, view->backend);
	queue_rebuild(view);
}

/* The switch writes the option; turning it on is a security change: ask. */
static gboolean
on_dehydrated_switch(
	GtkSwitch *widget,
	gboolean   state,
	gpointer   user_data
){
	SecurityView *view = user_data;
	LatticeConfig *config = lattice_app_get_config(view->backend->app);
	g_autoptr(GError) error = NULL;
	AdwDialog *dialog;

	if (lattice_app_get_demo(view->backend->app))
		return TRUE;
	if (state && lattice_config_needs_confirmation(config, "security.dehydrated_device", "true"))
	{
		dialog = adw_alert_dialog_new("Keep receiving keys while offline?",
		                              "An extra device, encrypted with a key from your secret storage, is kept on "
		                              "your homeserver and rotated weekly, so messages sent while none of your "
		                              "sessions is online can be read later. Anyone with your recovery key could "
		                              "also read them.");
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "on", "Turn on", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "on", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		g_signal_connect(dialog, "response", G_CALLBACK(on_dehydrated_confirmed), view);
		adw_dialog_present(dialog, view->backend->window);
		return TRUE;   /* the switch stays as it is until the answer */
	}
	if (!state && lattice_config_get_boolean(config, "security.dehydrated_device"))
	{
		dialog = adw_alert_dialog_new("Stop receiving keys while offline?",
		                              "The extra device is deleted from your homeserver. Its key can stay in your "
		                              "secret storage, so turning this on again later reuses it, or be forgotten "
		                              "too.");
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "forget",
		                               "Turn off and forget the key", "off", "Turn off", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "forget", ADW_RESPONSE_DESTRUCTIVE);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "off", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		g_signal_connect(dialog, "response", G_CALLBACK(on_dehydrated_confirmed), view);
		adw_dialog_present(dialog, view->backend->window);
		return TRUE;
	}
	if (!lattice_config_set_boolean(config, "security.dehydrated_device", state, &error))
		lattice_gtk_toast(view->backend, error->message);
	return FALSE;
}

static GtkWidget *
add_group(
	SecurityView *view,
	const gchar  *title,
	const gchar  *description
){
	GtkWidget *group = adw_preferences_group_new();

	/* plain text both (the summary names sessions and people) */
	lattice_gtk_group_set_title_plain(group, title);
	if (description != NULL)
		lattice_gtk_group_set_description_plain(group, description);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(view->page), ADW_PREFERENCES_GROUP(group));
	g_ptr_array_add(view->groups, group);
	return group;
}

static GtkWidget *
add_row(
	GtkWidget   *group,
	const gchar *title,
	const gchar *subtitle,
	const gchar *icon
){
	GtkWidget *row = adw_action_row_new();

	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	if (subtitle != NULL)
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	if (icon != NULL)
		adw_action_row_add_prefix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name(icon));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	return row;
}

static GtkWidget *
row_button(
	GtkWidget   *row,
	const gchar *label,
	const gchar *css,
	GCallback    callback,
	gpointer     data
){
	GtkWidget *button = gtk_button_new_with_label(label);

	/* beside three icons, on the narrowest phones */
	gtk_button_set_can_shrink(GTK_BUTTON(button), TRUE);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	if (css != NULL)
		gtk_widget_add_css_class(button, css);
	g_signal_connect(button, "clicked", callback, data);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	return button;
}

static GtkWidget *
icon_button(
	GtkWidget   *row,
	const gchar *icon,
	const gchar *tooltip,
	GCallback    callback,
	gpointer     data
){
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, tooltip);
	g_signal_connect(button, "clicked", callback, data);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	return button;
}

static const gchar *
backup_text(
	LatticeSecurityCenter *s
){
	/* on, but only this session can open it: not what "on" promises */
	if (lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED)
		return "On, but its key is only on this session: your recovery key does not open it";
	switch (lattice_security_center_get_key_backup(s))
	{
	case LATTICE_KEY_BACKUP_NONE:
		return "Off: keys exist only on your sessions";
	case LATTICE_KEY_BACKUP_UNTRUSTED:
		return "A backup exists but is not trusted; nothing is uploaded to it";
	case LATTICE_KEY_BACKUP_TRUSTED_NO_KEY:
		return "On; restoring on this session needs your recovery key";
	case LATTICE_KEY_BACKUP_ENABLED:
		return "On: new keys are backed up, encrypted";
	case LATTICE_KEY_BACKUP_UNKNOWN:
	default:
		return "Checking\xe2\x80\xa6";
	}
}

/* "ID · Verified · active 3 hours ago" */
static gchar *
device_subtitle(
	LatticeDevice *device
){
	g_autoptr(GString) text = g_string_new(lattice_device_get_device_id(device));

	if (lattice_device_get_is_current(device))
		g_string_append(text, " \xc2\xb7 this session");
	if (!lattice_device_get_has_keys(device))
		g_string_append(text, " \xc2\xb7 no encryption keys");
	else if (lattice_device_get_blocked(device))
		g_string_append(text, " \xc2\xb7 blocked");
	else
		g_string_append(text, lattice_device_get_verified(device) ? " \xc2\xb7 verified" : " \xc2\xb7 not verified");
	if (lattice_device_get_last_seen(device) > 0)
	{
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(lattice_device_get_last_seen(device) / 1000);
		g_autofree gchar *day = (when != NULL) ? g_date_time_format(when, "%Y-%m-%d") : NULL;

		if (day != NULL)
			g_string_append_printf(text, " \xc2\xb7 last active %s", day);
	}
	return g_string_free(g_steal_pointer(&text), FALSE);
}

/*
 * security_rebuild:
 *
 * The whole page from the center's state: this session, recovery, key
 * backup, sessions.
 */
static void
security_rebuild(
	SecurityView *view
){
	LatticeSecurityCenter *s;
	GtkWidget *group;
	GtkWidget *row;
	g_autofree gchar *summary = NULL;
	guint i;

	s = view->security;
	view->restore_row = NULL;
	view->restore_bar = NULL;
	view->restore_spinner = NULL;
	for (i = 0; i < view->groups->len; i++)
		adw_preferences_page_remove(ADW_PREFERENCES_PAGE(view->page), view->groups->pdata[i]);
	g_ptr_array_set_size(view->groups, 0);

	/* this session */
	summary = lattice_security_center_dup_summary(s);
	group = add_group(view, "This session", summary);
	{
		const gchar *icon;
		const gchar *title;

		switch (lattice_security_center_get_cross_signing(s))
		{
		case LATTICE_CROSS_SIGNING_TRUSTED:
			icon = "channel-secure-symbolic";
			title = "Verified";
			break;
		case LATTICE_CROSS_SIGNING_UNTRUSTED:
			icon = "dialog-warning-symbolic";
			title = "Not verified yet";
			break;
		case LATTICE_CROSS_SIGNING_NOT_SET_UP:
			icon = "dialog-information-symbolic";
			title = "No cross-signing identity yet";
			break;
		case LATTICE_CROSS_SIGNING_UNKNOWN:
		default:
			icon = "content-loading-symbolic";
			title = "Checking";
			break;
		}
		row = add_row(group, title, lattice_security_center_get_has_cross_signing_keys(s)
		                            ? "This session holds your cross-signing keys"
		                            : "Your other sessions or your recovery key can verify it", icon);
		if (lattice_security_center_get_cross_signing(s) == LATTICE_CROSS_SIGNING_UNTRUSTED)
			row_button(row, "Enter recovery key", "suggested-action", G_CALLBACK(on_unlock_clicked), view);
	}
	{
		g_autofree gchar *sub = g_strdup_printf("Fingerprint %s",
		                                        lattice_security_center_get_fingerprint(s) != NULL
		                                        ? lattice_security_center_get_fingerprint(s) : "unknown");

		row = add_row(group, lattice_security_center_get_device_id(s) != NULL
		                     ? lattice_security_center_get_device_id(s) : "Session", sub, "computer-symbolic");
		adw_action_row_set_subtitle_selectable(ADW_ACTION_ROW(row), TRUE);
	}

	/* recovery */
	group = add_group(view, "Recovery", "Your recovery key restores your identity and your messages if you lose "
	                                    "all your sessions.");
	if (lattice_security_center_get_has_secret_storage(s))
	{
		/* "set up" is said when the recovery key opens the messages too */
		if (lattice_security_center_get_recovery_warning(s) != NULL)
			row = add_row(group, "Recovery is not complete", lattice_security_center_get_recovery_warning(s),
			              "dialog-warning-symbolic");
		else if (lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED)
			row = add_row(group, "Recovery is not complete", "Your recovery key does not open your key backup yet",
			              "dialog-warning-symbolic");
		else if (lattice_security_center_get_key_backup(s) == LATTICE_KEY_BACKUP_NONE)
			row = add_row(group, "Recovery is not complete",
			              "Your recovery key restores your identity, but key backup is off: not your messages",
			              "dialog-warning-symbolic");
		else
			row = add_row(group, "Recovery is set up", "Keep your recovery key somewhere safe",
			              "object-select-symbolic");
		row_button(row, "Reset\xe2\x80\xa6", "destructive-action", G_CALLBACK(on_reset_clicked), view);
	}
	else
	{
		row = add_row(group, "Recovery is not set up", "Without it, losing your sessions loses your history",
		              "dialog-warning-symbolic");
		row_button(row, "Set up\xe2\x80\xa6", "suggested-action", G_CALLBACK(on_setup_clicked), view);
	}

	/* key backup */
	group = add_group(view, "Key backup", NULL);
	row = add_row(group, "Message keys", backup_text(s),
	              lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED
	              ? "dialog-warning-symbolic" : "drive-harddisk-symbolic");
	/* without a secret storage there is nowhere to put it: Set up, above */
	if (lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED &&
	    lattice_security_center_get_has_secret_storage(s))
		row_button(row, "Store Key\xe2\x80\xa6", "suggested-action", G_CALLBACK(on_store_key_clicked), view);
	switch (lattice_security_center_get_key_backup(s))
	{
	case LATTICE_KEY_BACKUP_ENABLED:
	case LATTICE_KEY_BACKUP_TRUSTED_NO_KEY:
		row_button(row, "Restore", NULL, G_CALLBACK(on_restore_clicked), view);
		break;
	case LATTICE_KEY_BACKUP_NONE:
	case LATTICE_KEY_BACKUP_UNTRUSTED:
		row_button(row, "Turn on", NULL, G_CALLBACK(on_backup_on_clicked), view);
		break;
	case LATTICE_KEY_BACKUP_UNKNOWN:
	default:
		break;
	}
	if (lattice_security_center_is_restoring(s))
	{
		GtkWidget *cancel;

		/* a restore runs: progress, and a way to stop it */
		row = add_row(group, "Restoring keys from backup", NULL, "folder-download-symbolic");
		view->restore_row = row;
		view->restore_spinner = adw_spinner_new();
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), view->restore_spinner);
		view->restore_bar = gtk_progress_bar_new();
		gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(view->restore_bar), TRUE);
		gtk_widget_set_valign(view->restore_bar, GTK_ALIGN_CENTER);
		gtk_widget_set_size_request(view->restore_bar, 160, -1);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), view->restore_bar);
		cancel = row_button(row, "Cancel", NULL, G_CALLBACK(on_restore_cancel), view);
		gtk_widget_set_tooltip_text(cancel, "Stop restoring; keys restored so far are kept");
		restore_update(view);
	}
	else if (lattice_security_center_get_busy(s) || lattice_security_center_get_status_text(s) != NULL)
	{
		row = add_row(group, lattice_security_center_get_status_text(s) != NULL
		                     ? lattice_security_center_get_status_text(s) : "Working\xe2\x80\xa6", NULL, NULL);
		if (lattice_security_center_get_busy(s))
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), adw_spinner_new());
	}

	/* offline messages: dehydrated devices (MSC3814) */
	group = add_group(view, "Offline messages", NULL);
	{
		g_autofree gchar *line = lattice_security_center_dup_dehydrated_summary(s);
		GtkWidget *toggle = gtk_switch_new();
		LatticeDehydratedState state = lattice_security_center_get_dehydrated_state(s);

		row = add_row(group, "Keep receiving keys while offline", line, "mail-send-receive-symbolic");
		gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);
		gtk_switch_set_active(GTK_SWITCH(toggle),
		                      lattice_app_get_demo(view->backend->app) ||
		                      lattice_config_get_boolean(lattice_app_get_config(view->backend->app),
		                                                 "security.dehydrated_device"));
		gtk_widget_set_sensitive(toggle, state != LATTICE_DEHYDRATED_UNAVAILABLE);
		g_signal_connect(toggle, "state-set", G_CALLBACK(on_dehydrated_switch), view);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), toggle);
		if (state == LATTICE_DEHYDRATED_NEEDS_KEY)
			row_button(row, "Enter recovery key", "suggested-action", G_CALLBACK(on_unlock_clicked), view);
	}

	/* the options live in Preferences: people look for them here too */
	group = add_group(view, "Privacy", NULL);
	row = add_row(group, "More privacy settings", "Online status, link previews, who receives keys: in Preferences",
	              "security-high-symbolic");
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name("go-next-symbolic"));
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
	g_signal_connect(row, "activated", G_CALLBACK(on_privacy_settings), view);

	/* sessions */
	group = add_group(view, "Sessions", "Verify your sessions so they can read your encrypted messages; sign out "
	                                    "the ones you do not recognise.");
	row = add_row(group, "Link a new device", lattice_security_center_get_has_cross_signing_keys(s)
	                                          ? "Sign in on another device with a QR code; it is verified at once"
	                                          : "Needs this session to hold your cross-signing keys",
	              "phone-symbolic");
	{
		GtkWidget *link = row_button(row, "Link\xe2\x80\xa6", NULL, G_CALLBACK(on_link_device), view);

		gtk_widget_set_sensitive(link, lattice_security_center_get_has_cross_signing_keys(s));
	}
	for (i = 0; view->devices != NULL && i < g_list_model_get_n_items(view->devices); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(view->devices, i);
		g_autofree gchar *label = lattice_device_dup_label(device);
		g_autofree gchar *sub = device_subtitle(device);
		GtkWidget *button;

		row = add_row(group, label, sub, lattice_device_get_verified(device) ? "channel-secure-symbolic"
		                                                                     : "dialog-warning-symbolic");
		if (!lattice_device_get_is_current(device) && !lattice_device_get_verified(device) &&
		    lattice_device_get_has_keys(device))
		{
			button = row_button(row, "Verify", "suggested-action", G_CALLBACK(on_device_verify), view);
			g_object_set_data_full(G_OBJECT(button), "lattice-device", g_strdup(lattice_device_get_device_id(device)),
			                       g_free);
			button = icon_button(row, "fingerprint-symbolic", "Verify by fingerprint\xe2\x80\xa6",
			                     G_CALLBACK(on_device_fingerprint), view);
			g_object_set_data_full(G_OBJECT(button), "lattice-device", g_strdup(lattice_device_get_device_id(device)),
			                       g_free);
		}
		if (!lattice_device_get_is_current(device) && lattice_device_get_has_keys(device))
		{
			button = icon_button(row, lattice_device_get_blocked(device) ? "action-unavailable-symbolic"
			                                                             : "dialog-error-symbolic",
			                     lattice_device_get_blocked(device) ? "Unblock" : "Block (never share keys with it)",
			                     G_CALLBACK(on_device_block), view);
			g_object_set_data_full(G_OBJECT(button), "lattice-device", g_strdup(lattice_device_get_device_id(device)),
			                       g_free);
			g_object_set_data(G_OBJECT(button), "lattice-blocked", GINT_TO_POINTER(lattice_device_get_blocked(device)));
		}
		button = icon_button(row, "document-edit-symbolic", "Rename", G_CALLBACK(on_device_rename), view);
		g_object_set_data_full(G_OBJECT(button), "lattice-device", g_strdup(lattice_device_get_device_id(device)),
		                       g_free);
		g_object_set_data_full(G_OBJECT(button), "lattice-name", g_strdup(label), g_free);
		if (!lattice_device_get_is_current(device))
		{
			button = icon_button(row, "system-log-out-symbolic", "Sign out", G_CALLBACK(on_device_signout), view);
			g_object_set_data_full(G_OBJECT(button), "lattice-device",
			                       g_strdup(lattice_device_get_device_id(device)), g_free);
		}
	}
}

static void
on_refreshed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)lattice_security_center_finish(LATTICE_SECURITY_CENTER(source), result, &error);
}

/**
 * lattice_gtk_security_show:
 * @self: the backend
 *
 * Opens Security & Privacy for the active account (or the demo's).
 */
void
lattice_gtk_security_show(
	LatticeGtkBackend *self
){
	LatticeSecurityCenter *security;
	SecurityView *view;
	GtkWidget *toolbar;
	GtkWidget *header;

	security = lattice_app_get_security(self->app);
	if (security == NULL)
	{
		lattice_gtk_toast(self, "Sign in to manage encryption");
		return;
	}
	view = g_new0(SecurityView, 1);
	view->backend = self;
	view->security = g_object_ref(security);
	view->groups = g_ptr_array_new();
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Security & Privacy");
	adw_dialog_set_content_width(view->dialog, 720);
	adw_dialog_set_content_height(view->dialog, 760);
	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	view->page = adw_preferences_page_new();
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), view->page);
	adw_dialog_set_child(view->dialog, toolbar);
	view->devices = lattice_security_center_get_devices(security, NULL);
	view->items_id = g_signal_connect(view->devices, "items-changed", G_CALLBACK(on_devices_items), view);
	view->notify_id = g_signal_connect(security, "notify", G_CALLBACK(on_security_notify), view);
	view->devices_id = g_signal_connect(security, "devices-changed", G_CALLBACK(on_security_devices), view);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-security-view", view, security_view_free);
	security_rebuild(view);
	adw_dialog_present(view->dialog, self->window);
	if (!lattice_app_get_demo(self->app))
		lattice_security_center_refresh_async(security, NULL, on_refreshed, NULL);
}

/* ── following the active account: banner and incoming requests ──────── */

static void
on_toast_verify(
	AdwToast *toast,
	gpointer  user_data
){
	LatticeGtkBackend *self = g_object_get_data(G_OBJECT(toast), "lattice-backend");

	if (self != NULL)
		lattice_gtk_verification_show(self, LATTICE_VERIFICATION_SESSION(user_data));
}

static void
unref_data(
	gpointer  data,
	GClosure *closure
){
	g_object_unref(data);
}

#ifdef LATTICE_GTK_IOS
/* The request was answered or withdrawn: nothing to open lattice for. */
static void
on_request_state(
	LatticeVerificationSession *session,
	GParamSpec                 *pspec,
	gpointer                    user_data
){
	(void)pspec;
	(void)user_data;
	if (lattice_verification_session_get_state(session) != LATTICE_VERIFICATION_STATE_REQUESTED)
		lattice_ios_notify_remove("verification");
}
#endif

static void
on_verification_requested(
	LatticeSecurityCenter      *security,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	LatticeGtkBackend *self = user_data;
	AdwToast *toast;
	g_autofree gchar *title = NULL;

	if (self->toasts == NULL)
		return;
	title = lattice_verification_session_get_is_self(session)
	        ? g_strdup("Another of your sessions asks to verify this one")
	        : g_strdup_printf("%s wants to verify you", lattice_verification_session_get_other_user_id(session));
	toast = adw_toast_new(title);
	adw_toast_set_use_markup(toast, FALSE);
	adw_toast_set_timeout(toast, 0);
	adw_toast_set_button_label(toast, "Verify");
	g_object_set_data(G_OBJECT(toast), "lattice-backend", self);
	g_signal_connect_data(toast, "button-clicked", G_CALLBACK(on_toast_verify), g_object_ref(session), unref_data, 0);
	adw_toast_overlay_add_toast(self->toasts, toast);
#ifdef LATTICE_GTK_IOS
	/* only while the app is not on the screen; no name, for the lock screen */
	lattice_ios_notify_show("verification", "Verification request", "Open lattice to answer it.");
	g_signal_connect(session, "notify::state", G_CALLBACK(on_request_state), NULL);
#endif
}

/**
 * lattice_gtk_security_banner_update:
 * @self: the backend
 *
 * Shows the "verify this session" banner when liblattice says so.
 */
void
lattice_gtk_security_banner_update(
	LatticeGtkBackend *self
){
	gboolean verify;
	gboolean setup;

	if (self->banner == NULL)
		return;
	verify = self->security != NULL && lattice_security_center_needs_verification(self->security);
	setup = self->security != NULL && lattice_security_center_needs_setup(self->security);
	/* a new account: no identity yet, so nobody can verify it */
	if (setup)
	{
		adw_banner_set_title(ADW_BANNER(self->banner),
		                     "Set up recovery so you never lose access to encrypted messages and others can "
		                     "verify you");
		adw_banner_set_button_label(ADW_BANNER(self->banner), "Set up\xe2\x80\xa6");
	}
	else if (verify && lattice_security_center_is_unsigned(self->security))
	{
		adw_banner_set_title(ADW_BANNER(self->banner),
		                     "Others still see this session as unverified: enter your recovery key to finish");
		adw_banner_set_button_label(ADW_BANNER(self->banner), "Finish\xe2\x80\xa6");
	}
	else
	{
		adw_banner_set_title(ADW_BANNER(self->banner),
		                     "Verify this session to read your encrypted history and be trusted by others");
		adw_banner_set_button_label(ADW_BANNER(self->banner), "Verify\xe2\x80\xa6");
	}
	adw_banner_set_revealed(ADW_BANNER(self->banner), verify || setup);
}

static void
on_center_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	lattice_gtk_security_banner_update(user_data);
}

/**
 * lattice_gtk_security_follow:
 * @self: the backend
 *
 * Moves the banner and the request toasts to the active account's
 * security center (called whenever the active account changes).
 */
void
lattice_gtk_security_follow(
	LatticeGtkBackend *self
){
	LatticeSecurityCenter *security;

	security = (self->app != NULL) ? lattice_app_get_security(self->app) : NULL;
	if (security == self->security)
	{
		lattice_gtk_security_banner_update(self);
		return;
	}
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	if (security != NULL)
	{
		self->security = g_object_ref(security);
		g_signal_connect(security, "verification-requested", G_CALLBACK(on_verification_requested), self);
		g_signal_connect(security, "notify::cross-signing", G_CALLBACK(on_center_notify), self);
		g_signal_connect(security, "notify::crypto-state", G_CALLBACK(on_center_notify), self);
	}
#ifdef LATTICE_GTK_IOS
	/* what waited was for the other account; iOS asks for the permission
	 * once, when somebody is signed in and a request can come */
	lattice_ios_notify_remove("verification");
	if (security != NULL && !lattice_app_get_demo(self->app))
		lattice_ios_notify_prepare();
#endif
	lattice_gtk_security_banner_update(self);
}

static void
on_banner_clicked(
	AdwBanner *banner,
	gpointer   user_data
){
	lattice_gtk_security_show(user_data);
}

/**
 * lattice_gtk_security_banner_new:
 * @self: the backend
 *
 * Returns: the "verify this session" / "set up recovery" banner (hidden
 *     until needed)
 */
GtkWidget *
lattice_gtk_security_banner_new(
	LatticeGtkBackend *self
){
	self->banner = adw_banner_new("Verify this session to read your encrypted history and be trusted by others");
	adw_banner_set_button_label(ADW_BANNER(self->banner), "Verify\xe2\x80\xa6");
	g_signal_connect(self->banner, "button-clicked", G_CALLBACK(on_banner_clicked), self);
	return self->banner;
}

/* ── sending into a room with unverified sessions ────────────────────── */

typedef void (*ConfirmedFunc)(LatticeGtkChat *chat);

static void
on_unverified_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkTarget *target = g_object_get_data(G_OBJECT(dialog), "lattice-target");
	ConfirmedFunc resend = (ConfirmedFunc)g_object_get_data(G_OBJECT(dialog), "lattice-resend");
	gboolean send = g_strcmp0(response, "send") == 0;
	LatticeGtkChat *chat;

	(void)user_data;
	if ((!send && g_strcmp0(response, "verify") != 0) || !lattice_gtk_target_check(target))
		return;
	/* the answer is about the room that was asked about: nothing is accepted
	 * or sent for one that a notification opened meanwhile */
	chat = lattice_gtk_target_get_pane(target);
	if (chat == NULL)
	{
		lattice_gtk_target_toast(target, "Not sent: another room is open now. What you wrote waits in its room");
		return;
	}
	if (send)
	{
		/* somebody else came in meanwhile: @resend is refused and asks anew */
		(void)lattice_chat_controller_accept_unverified_seen(target->controller,
		                                                     g_object_get_data(G_OBJECT(dialog), "lattice-sessions"));
		if (resend != NULL)
			resend(chat);
	}
	else
		lattice_gtk_room_settings_show(chat->backend, chat->room_id);
}

/* The sessions a question about @controller's room names, to be kept with it
 * (a held message is refused without its controller being asked). */
static gchar *
unverified_named(
	LatticeChatController *controller
){
	if (lattice_chat_controller_get_unverified_key(controller) == NULL)
		g_signal_emit_by_name(controller, "check-trust");
	return g_strdup(lattice_chat_controller_get_unverified_key(controller));
}

/* The question itself. */
static AdwDialog *
unverified_dialog(
	const gchar *message
){
	AdwDialog *dialog = adw_alert_dialog_new("Unverified sessions in this room", NULL);

	adw_alert_dialog_set_body(ADW_ALERT_DIALOG(dialog), message);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "verify", "Verify\xe2\x80\xa6",
	                               "send", "Send anyway", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "send", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	return dialog;
}

/**
 * lattice_gtk_unverified_confirm:
 * @chat: the conversation
 * @message: the library's explanation (from the
 *   %LATTICE_ERROR_NEEDS_CONFIRMATION error)
 * @resend: (scope forever): what "Send anyway" runs again
 *
 * Asks: send anyway, verify (the room's members), or cancel.
 */
void
lattice_gtk_unverified_confirm(
	LatticeGtkChat *chat,
	const gchar    *message,
	void          (*resend)(LatticeGtkChat *chat)
){
	AdwDialog *dialog = unverified_dialog(message);

	g_object_set_data(G_OBJECT(dialog), "lattice-resend", (gpointer)resend);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-target", lattice_gtk_target_new(chat),
	                       (GDestroyNotify)lattice_gtk_target_free);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-sessions",
	                       unverified_named(chat->controller), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_unverified_response), NULL);
	adw_dialog_present(dialog, chat->backend->window);
}

/* What lattice_gtk_unverified_ask() was asked about. */
typedef struct
{
	LatticeGtkTarget *target;
	gchar            *sessions;    /* the ones the question named */
	void            (*again)(gpointer data);
	gpointer          data;
	GDestroyNotify    destroy;
} UnverifiedAsk;

static void
unverified_ask_free(
	gpointer data
){
	UnverifiedAsk *ask = data;

	lattice_gtk_target_free(ask->target);
	g_free(ask->sessions);
	if (ask->destroy != NULL)
		ask->destroy(ask->data);
	g_free(ask);
}

static void
on_unverified_ask_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	UnverifiedAsk *ask = user_data;
	LatticeGtkBackend *self = ask->target->backend;
	LatticeChatController *controller = ask->target->controller;

	(void)dialog;
	if (lattice_gtk_is_locked(self) || !lattice_gtk_target_check(ask->target))
		return;
	if (g_strcmp0(response, "verify") == 0)
	{
		const gchar *room_id = lattice_chat_controller_get_room_id(controller);

		/* the room of that name of the account shown now may be another one */
		if (lattice_app_get_chat_controller(self->app, room_id) == controller ||
		    lattice_gtk_target_get_pane(ask->target) != NULL)
			lattice_gtk_room_settings_show(self, room_id);
		return;
	}
	if (g_strcmp0(response, "send") != 0)
		return;
	/* somebody else came in meanwhile: @again is refused and asks anew */
	(void)lattice_chat_controller_accept_unverified_seen(controller, ask->sessions);
	ask->again(ask->data);
}

/**
 * lattice_gtk_unverified_ask:
 * @target: the conversation that refused (copied)
 * @message: the library's explanation (from the
 *   %LATTICE_ERROR_NEEDS_CONFIRMATION error)
 * @again: sends what was refused, once more
 * @data: (transfer full): what @again gets
 * @destroy: (nullable): frees @data
 *
 * lattice_gtk_unverified_confirm() for what does not lie in the composer: a
 * poll, a place, a forward, a message that failed.  Those know their
 * conversation themselves, so the pane may show another one by then.
 */
void
lattice_gtk_unverified_ask(
	LatticeGtkTarget *target,
	const gchar      *message,
	void            (*again)(gpointer data),
	gpointer          data,
	GDestroyNotify    destroy
){
	UnverifiedAsk *ask = g_new0(UnverifiedAsk, 1);
	AdwDialog *dialog = unverified_dialog(message);

	ask->target = lattice_gtk_target_copy(target);
	ask->sessions = unverified_named(target->controller);
	ask->again = again;
	ask->data = data;
	ask->destroy = destroy;
	g_object_set_data_full(G_OBJECT(dialog), "lattice-ask", ask, unverified_ask_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_unverified_ask_response), ask);
	adw_dialog_present(dialog, target->backend->window);
}
