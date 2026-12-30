/* lattice-ios-push.m - what iOS knows about notifications through Apple
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The GTK frontend's (lattice-gtk-push.c): libreios-push, which gives the
 * token and the messages, is for GTK apps.
 */

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>

#include <libreios-push.h>

#include "lattice-ios.h"

/* the specification's limit for an id */
#define MAX_ROOM_ID (255)

static LatticeIosPushFunc push_func;
static gpointer push_data;

/* The room of a message, or nil.  It comes from a server: not trusted. */
static NSString *
room_of(
	NSDictionary *message
){
	NSString *room = [message isKindOfClass:NSDictionary.class] ? message[@"room_id"] : nil;

	if (![room isKindOfClass:NSString.class] || ![room hasPrefix:@"!"] ||
	    [room lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > MAX_ROOM_ID)
		return nil;
	return room;
}

static void
on_message(
	const gchar *message,
	gboolean     touched,
	gpointer     user_data
){
	NSData *json = [NSData dataWithBytes:message length:strlen(message)];
	NSString *room = room_of([NSJSONSerialization JSONObjectWithData:json options:0 error:NULL]);

	(void)user_data;
	/* in front, lattice hears of a message from its own connection */
	if (touched && push_func != NULL)
		push_func(room.UTF8String, push_data);
}

/* lattice_ios_push_set_handler: @func gets the room (or NULL) of each
 * notification the user touches, one that started the app included. */
void
lattice_ios_push_set_handler(
	LatticeIosPushFunc func,
	gpointer           user_data
){
	push_func = func;
	push_data = user_data;
	libreios_push_set_handler(func != NULL ? on_message : NULL, NULL);
}

/* lattice_ios_push_dup_app_id: this app's name at the gateway.  Apple has two
 * servers, and a token is good for one: ".dev" says it is the one for apps
 * from Xcode, whose profile (the App Store leaves none) says so.  Reads the
 * profile: not for the main loop. */
gchar *
lattice_ios_push_dup_app_id(void)
{
	@autoreleasepool {
	NSString *id = NSBundle.mainBundle.bundleIdentifier;
	NSString *path = [NSBundle.mainBundle pathForResource:@"embedded" ofType:@"mobileprovision"];
	NSData *file = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
	NSString *text = file != nil ? [[NSString alloc] initWithData:file encoding:NSISOLatin1StringEncoding] : nil;
	NSRange found = { NSNotFound, 0 };

	if (text != nil)
		found = [text rangeOfString:@"<key>aps-environment</key>\\s*<string>development</string>"
		                    options:NSRegularExpressionSearch];
	return g_strconcat(id != nil ? id.UTF8String : "", found.location != NSNotFound ? ".dev" : "", NULL);
	}
}

/* lattice_ios_push_dup_device_name: "iPhone"; iOS does not give the name the
 * user chose. */
gchar *
lattice_ios_push_dup_device_name(void)
{
	return g_strdup(UIDevice.currentDevice.name.UTF8String);
}

/* lattice_ios_push_withdraw: @room_id was read */
void
lattice_ios_push_withdraw(
	const gchar *room_id
){
	NSString *room = @(room_id);
	UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;

	[center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *notifications) {
		NSMutableArray<NSString *> *read = [NSMutableArray new];

		for (UNNotification *each in notifications)
			if ([each.request.trigger isKindOfClass:UNPushNotificationTrigger.class] &&
			    [room_of(each.request.content.userInfo) isEqualToString:room])
				[read addObject:each.request.identifier];
		if (read.count > 0)
			[center removeDeliveredNotificationsWithIdentifiers:read];
	}];
}
