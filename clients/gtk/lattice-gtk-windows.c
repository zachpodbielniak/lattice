/* lattice-gtk-windows.c - notifications on Windows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GLib sends no GNotification on Windows, and a toast needs an installed
 * application id and COM.  An icon in the notification area needs neither
 * and Windows 10 and 11 show its balloons as ordinary notifications, with
 * Do Not Disturb respected.  The icon appears with the first notification
 * and stays until lattice ends; a click on it shows the window.
 *
 * What the text may say was decided before it comes here (the library's
 * notifier, notifications.show_content).
 */

#include "lattice-gtk-private.h"

#ifdef G_OS_WIN32

#include <gdk/win32/gdkwin32.h>
#include <windows.h>
#include <shellapi.h>

#define WM_LATTICE_ICON (WM_APP + 1)
#define ICON_ID         (1)

static struct
{
	LatticeGtkBackend *backend;   /* not owned: gone after stop */
	HWND               window;    /* hidden: the icon's messages arrive here */
	UINT               restarted; /* Explorer came back: icons are gone */
	gboolean           shown;
	gchar             *id;        /* the notification on show */
	gchar             *action;
	GVariant          *target;
} area;

static void
fill(
	NOTIFYICONDATAW *data
){
	memset(data, 0, sizeof *data);
	data->cbSize = sizeof *data;
	data->hWnd = area.window;
	data->uID = ICON_ID;
}

/* @text in one of the structure's fixed fields, cut between characters. */
static void
copy_text(
	wchar_t     *field,
	gsize        size,
	const gchar *text
){
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	g_autofree wchar_t *wide = g_utf8_to_utf16(valid, -1, NULL, NULL, NULL);
	gsize length = wide != NULL ? wcslen(wide) : 0;

	if (length >= size)
	{
		length = size - 1;
		/* not half of a surrogate pair */
		if (wide[length - 1] >= 0xd800 && wide[length - 1] <= 0xdbff)
			length--;
	}
	if (length > 0)
		memcpy(field, wide, length * sizeof *field);
	field[length] = L'\0';
}

static void
forget(void)
{
	g_clear_pointer(&area.id, g_free);
	g_clear_pointer(&area.action, g_free);
	g_clear_pointer(&area.target, g_variant_unref);
}

static void
add_icon(void)
{
	NOTIFYICONDATAW data;

	fill(&data);
	data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
	data.uCallbackMessage = WM_LATTICE_ICON;
	data.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
	copy_text(data.szTip, G_N_ELEMENTS(data.szTip), "Lattice");
	area.shown = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
}

/* From the main loop: the message arrives inside GDK's own dispatch. */
static gboolean
activate(
	gpointer user_data
){
	g_autofree gchar *action = g_steal_pointer(&area.action);
	g_autoptr(GVariant) target = g_steal_pointer(&area.target);

	(void)user_data;
	forget();
	if (area.backend != NULL && area.backend->adw_app != NULL)
		g_action_group_activate_action(G_ACTION_GROUP(area.backend->adw_app),
		                               action != NULL ? action : "show-window", target);
	return G_SOURCE_REMOVE;
}

static gboolean
show_window(
	gpointer user_data
){
	(void)user_data;
	if (area.backend != NULL && area.backend->adw_app != NULL)
		g_action_group_activate_action(G_ACTION_GROUP(area.backend->adw_app), "show-window", NULL);
	return G_SOURCE_REMOVE;
}

static LRESULT CALLBACK
on_message(
	HWND   window,
	UINT   message,
	WPARAM wparam,
	LPARAM lparam
){
	if (message == WM_LATTICE_ICON)
	{
		if (lparam == NIN_BALLOONUSERCLICK)
			g_idle_add(activate, NULL);
		else if (lparam == WM_LBUTTONUP)
			g_idle_add(show_window, NULL);
		return 0;
	}
	if (message == area.restarted && area.restarted != 0 && area.shown)
	{
		add_icon();
		return 0;
	}
	return DefWindowProcW(window, message, wparam, lparam);
}

static gboolean
start(void)
{
	WNDCLASSW class_;

	if (area.window == NULL)
	{
		memset(&class_, 0, sizeof class_);
		class_.lpfnWndProc = on_message;
		class_.hInstance = GetModuleHandleW(NULL);
		class_.lpszClassName = L"LatticeNotificationArea";
		RegisterClassW(&class_);
		area.restarted = RegisterWindowMessageW(L"TaskbarCreated");
		/* a window of its own, never shown; a message-only one would not
		 * hear that Explorer started again */
		area.window = CreateWindowW(class_.lpszClassName, L"Lattice", WS_POPUP, 0, 0, 0, 0, NULL, NULL,
		                            class_.hInstance, NULL);
	}
	if (area.window != NULL && !area.shown)
		add_icon();
	return area.shown;
}

void
lattice_gtk_windows_notify(
	LatticeGtkBackend *self,
	const gchar       *id,
	const gchar       *title,
	const gchar       *body,
	const gchar       *action,
	GVariant          *target
){
	g_autoptr(GVariant) kept = target != NULL ? g_variant_ref_sink(target) : NULL;
	NOTIFYICONDATAW data;

	area.backend = self;
	if (!start())
		return;
	forget();
	area.id = g_strdup(id);
	area.action = g_strdup(action);
	area.target = g_steal_pointer(&kept);
	fill(&data);
	data.uFlags = NIF_INFO;
	data.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_RESPECT_QUIET_TIME;
	copy_text(data.szInfoTitle, G_N_ELEMENTS(data.szInfoTitle), title);
	copy_text(data.szInfo, G_N_ELEMENTS(data.szInfo), body);
	/* an empty text would take the notification away instead */
	if (data.szInfo[0] == L'\0')
		copy_text(data.szInfo, G_N_ELEMENTS(data.szInfo), "New message");
	Shell_NotifyIconW(NIM_MODIFY, &data);
}

/**
 * lattice_gtk_windows_raise:
 * @window: a window that was just presented
 *
 * In front of other programs' windows.  GTK's gtk_window_present() gives a
 * window that is already visible the keyboard with SetFocus(), which counts
 * within one program only.  Only for what the user asked for (a click on our
 * notification or icon, lattice started again): Windows can refuse the
 * change all the same, because the click was on Explorer's window and not
 * on ours.  Then the front window's thread joins our input queue for the
 * length of the call, and the change is within one queue.  When that is
 * refused as well (a program run as administrator is in front), the
 * taskbar button blinks.
 */
void
lattice_gtk_windows_raise(
	GtkWidget *window
){
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));
	FLASHWINFO flash;
	HWND handle;
	HWND front;
	DWORD own;
	DWORD other;

	if (surface == NULL || !GDK_IS_WIN32_SURFACE(surface))
		return;
	handle = gdk_win32_surface_get_handle(surface);
	if (handle == NULL || GetForegroundWindow() == handle)
		return;
	SetForegroundWindow(handle);
	/* its result does not tell: it can be TRUE for a button that blinks */
	front = GetForegroundWindow();
	if (front == handle)
		return;
	own = GetCurrentThreadId();
	other = front != NULL ? GetWindowThreadProcessId(front, NULL) : 0;
	/* never the queue of a program that hangs: we would wait with it */
	if (other != 0 && other != own && !IsHungAppWindow(front) && AttachThreadInput(other, own, TRUE))
	{
		/* it joins us, not we it: whoever leaves gets a new queue, and
		 * the focus stays with the one that did not */
		SetForegroundWindow(handle);
		AttachThreadInput(other, own, FALSE);
	}
	if (GetForegroundWindow() == handle)
		return;
	memset(&flash, 0, sizeof flash);
	flash.cbSize = sizeof flash;
	flash.hwnd = handle;
	flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
	FlashWindowEx(&flash);
}

void
lattice_gtk_windows_withdraw(
	const gchar *id
){
	NOTIFYICONDATAW data;

	if (!area.shown || area.id == NULL || g_strcmp0(id, area.id) != 0)
		return;
	forget();
	fill(&data);
	data.uFlags = NIF_INFO;
	Shell_NotifyIconW(NIM_MODIFY, &data);
}

void
lattice_gtk_windows_stop(void)
{
	NOTIFYICONDATAW data;

	area.backend = NULL;
	forget();
	if (area.shown)
	{
		fill(&data);
		Shell_NotifyIconW(NIM_DELETE, &data);
		area.shown = FALSE;
	}
	if (area.window != NULL)
	{
		DestroyWindow(area.window);
		area.window = NULL;
	}
}

#endif /* G_OS_WIN32 */
