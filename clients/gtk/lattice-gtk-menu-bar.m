/* lattice-gtk-menu-bar.m - lattice's icon in the menu bar of macOS
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only.  LatticeTray (liblattice) decides whether the icon is
 * there and what its count says; lattice-gtk-tray.c shows, hides and quits.
 * macOS has no StatusNotifierItem, so the icon and its menu are AppKit's.
 *
 * The picture is a template: one colour, which macOS picks to suit the menu
 * bar.  That leaves no badge to put the count in, so it stands beside the
 * icon as text, like the battery's percentage.
 */

#import <Cocoa/Cocoa.h>

#include "lattice-gtk-private.h"

#include <gdk/macos/gdkmacos.h>

#if LATTICE_GTK_MENU_BAR

#include <math.h>

/* points: what the menu bar leaves for a picture */
#define ICON_SIZE (18.0)

enum
{
	ITEM_TOGGLE,
	ITEM_QUIT
};

@interface LatticeMenuBar : NSObject <NSMenuDelegate>
@property (nonatomic) NSStatusItem *item;
@property (nonatomic) NSMenuItem *toggle;
@property (nonatomic, assign) LatticeGtkBackend *backend;
@property (nonatomic, assign) guint due;      /* the source that does what was chosen */
@property (nonatomic, assign) NSInteger chosen;
@property (nonatomic) id leaving;             /* waits for the end of full screen */
@end

/* one icon per program */
static LatticeMenuBar *bar;

/* The tray icon's mark (lattice-gtk-tray-icon.c) without its tile: one
 * hexagon of the logo, flat top, with its corners. */
static NSImage *
icon_new(void)
{
	NSImage *image = [NSImage imageWithSize:NSMakeSize(ICON_SIZE, ICON_SIZE) flipped:NO
	                         drawingHandler:^BOOL(NSRect rect) {
		const CGFloat radius = rect.size.width * 0.37;
		const CGFloat dot = rect.size.width * 0.095;
		NSBezierPath *line = [NSBezierPath bezierPath];
		NSBezierPath *dots = [NSBezierPath bezierPath];
		gint i;

		for (i = 0; i < 6; i++)
		{
			NSPoint at = NSMakePoint(NSMidX(rect) + radius * cos(i * G_PI / 3), NSMidY(rect) + radius * sin(i * G_PI / 3));

			if (i == 0)
				[line moveToPoint:at];
			else
				[line lineToPoint:at];
			[dots appendBezierPathWithOvalInRect:NSMakeRect(at.x - dot, at.y - dot, 2 * dot, 2 * dot)];
		}
		[line closePath];
		[line setLineWidth:rect.size.width * 0.08];
		[[NSColor blackColor] set];
		[line stroke];
		[dots fill];
		return YES;
	}];

	[image setTemplate:YES];
	return image;
}

/* Out of AppKit's hands, where a window may come and go. */
static gboolean
on_chosen(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	bar.due = 0;
	if (bar.chosen == ITEM_QUIT)
		lattice_gtk_quit(self);
	else if (lattice_gtk_window_is_shown(self))
		lattice_gtk_window_hide(self);
	else
	{
		lattice_gtk_window_show(self, NULL);
		/* a menu in the menu bar leaves the program in front as it was */
		[NSApp activateIgnoringOtherApps:YES];
	}
	return G_SOURCE_REMOVE;
}

@implementation LatticeMenuBar

- (void)choose:(NSMenuItem *)sender
{
	self.chosen = [sender tag];
	if (self.due == 0)
		self.due = g_idle_add(on_chosen, self.backend);
}

/* As the menu opens. */
- (void)menuNeedsUpdate:(NSMenu *)menu
{
	(void)menu;
	[self.toggle setTitle:lattice_gtk_window_is_shown(self.backend) ? @"Hide lattice" : @"Show lattice"];
}

- (NSMenuItem *)addTo:(NSMenu *)menu title:(NSString *)title tag:(NSInteger)tag
{
	NSMenuItem *entry = [[NSMenuItem alloc] initWithTitle:title action:@selector(choose:) keyEquivalent:@""];

	[entry setTarget:self];
	[entry setTag:tag];
	[menu addItem:entry];
	return entry;
}

- (void)place
{
	NSMenu *menu = [[NSMenu alloc] init];

	self.toggle = [self addTo:menu title:@"Show lattice" tag:ITEM_TOGGLE];
	[menu addItem:[NSMenuItem separatorItem]];
	(void)[self addTo:menu title:@"Quit lattice" tag:ITEM_QUIT];
	[menu setDelegate:self];
	self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
	/* macOS keeps the place the user gave it under this name */
	[self.item setAutosaveName:@"lattice"];
	[self.item setMenu:menu];
	[[self.item button] setImage:icon_new()];
}

- (void)removeIcon
{
	if (self.item != nil)
		[[NSStatusBar systemStatusBar] removeStatusItem:self.item];
	self.item = nil;
	self.toggle = nil;
}

@end

/*
 * lattice_gtk_menu_bar_update:
 *
 * The icon as the tray has it now: there or not, with its count and its
 * tooltip.
 */
void
lattice_gtk_menu_bar_update(
	LatticeGtkBackend *self
){
	const gchar *count = lattice_tray_get_count_label(self->tray);
	const gchar *tooltip = lattice_tray_get_tooltip(self->tray);
	NSStatusBarButton *button;

	if (bar == nil)
	{
		bar = [[LatticeMenuBar alloc] init];
		bar.backend = self;
	}
	if (!lattice_tray_get_shown(self->tray))
	{
		[bar removeIcon];
		return;
	}
	if (bar.item == nil)
		[bar place];
	button = [bar.item button];
	[button setTitle:[NSString stringWithUTF8String:count]];
	[button setImagePosition:*count != '\0' ? NSImageLeading : NSImageOnly];
	[button setToolTip:*tooltip != '\0' ? [NSString stringWithFormat:@"lattice: %s", tooltip] : @"lattice"];
	[button setAccessibilityLabel:[button toolTip]];
}

static gboolean
on_left_full_screen(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	bar.due = 0;
	/* the icon may have been turned off meanwhile */
	if (bar.item != nil)
		lattice_gtk_window_hide(self);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_menu_bar_leave_full_screen:
 *
 * A window hidden in full screen would leave its empty screen behind.
 * Returns TRUE when it has to leave that first: it is hidden once it has.
 */
gboolean
lattice_gtk_menu_bar_leave_full_screen(
	LatticeGtkBackend *self
){
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(self->window));
	NSWindow *window;

	if (bar == nil || !GDK_IS_MACOS_SURFACE(surface))
		return FALSE;
	window = (__bridge NSWindow *)gdk_macos_surface_get_native_window(GDK_MACOS_SURFACE(surface));
	if (([window styleMask] & NSWindowStyleMaskFullScreen) == 0)
		return FALSE;
	if (bar.leaving != nil)
		return TRUE;
	bar.leaving = [[NSNotificationCenter defaultCenter]
		addObserverForName:NSWindowDidExitFullScreenNotification object:window queue:nil
		        usingBlock:^(NSNotification *note) {
			(void)note;
			[[NSNotificationCenter defaultCenter] removeObserver:bar.leaving];
			bar.leaving = nil;
			if (bar.due == 0)
				bar.due = g_idle_add(on_left_full_screen, self);
		}];
	gtk_window_unfullscreen(GTK_WINDOW(self->window));
	return TRUE;
}

/* The icon goes, and what was chosen in its menu with it. */
void
lattice_gtk_menu_bar_stop(void)
{
	if (bar == nil)
		return;
	if (bar.due != 0)
		g_source_remove(bar.due);
	if (bar.leaving != nil)
		[[NSNotificationCenter defaultCenter] removeObserver:bar.leaving];
	[bar removeIcon];
	bar = nil;
}

#endif /* LATTICE_GTK_MENU_BAR */
