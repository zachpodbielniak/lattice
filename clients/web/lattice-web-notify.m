/* lattice-web-notify.m - iOS notifications for what waits for the user
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Local notifications, made by the running app: iOS stops it soon after it
 * leaves the screen, and what happens later is not seen until it is back.
 * Nothing of a message or a name goes into one: they are on the lock screen.
 */

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>

#include "lattice-web-private.h"

/* lattice_web_notify_prepare: iOS asks the user once, and remembers. */
void
lattice_web_notify_prepare(void)
{
	[UNUserNotificationCenter.currentNotificationCenter
		requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionSound
		completionHandler:^(BOOL granted, NSError *error) {
			(void)granted;
			if (error != nil)
				g_debug("web: notifications: %s", error.localizedDescription.UTF8String);
		}];
}

/* lattice_web_notify_show: only while the app is off the screen; the page
 * itself tells whoever looks at it. */
void
lattice_web_notify_show(
	const gchar *id,
	const gchar *title,
	const gchar *body
){
	UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
	NSString *name = @(id);

	content.title = @(title);
	content.body = @(body);
	content.sound = UNNotificationSound.defaultSound;
	dispatch_async(dispatch_get_main_queue(), ^{
		if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
			return;
		[UNUserNotificationCenter.currentNotificationCenter
			addNotificationRequest:[UNNotificationRequest requestWithIdentifier:name content:content trigger:nil]
			withCompletionHandler:^(NSError *error) {
				if (error != nil)
					g_debug("web: notification: %s", error.localizedDescription.UTF8String);
			}];
	});
}

void
lattice_web_notify_remove(
	const gchar *id
){
	NSString *name = @(id);

	/* after a show that is still on its way to the main queue */
	dispatch_async(dispatch_get_main_queue(), ^{
		[UNUserNotificationCenter.currentNotificationCenter removeDeliveredNotificationsWithIdentifiers:@[name]];
	});
}
