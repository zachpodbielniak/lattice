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

#include <lattice.h>
#include <libreios-push.h>
#include <string.h>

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

/* ── previews ────────────────────────────────────────────────────────── */

/* The one file that the app and its helper (libreios_push_helper()) share. */
static NSURL *
previews_file(void)
{
	g_autofree gchar *dir = libreios_push_get_group_dir();

	return dir != NULL ? [[NSURL fileURLWithPath:@(dir)] URLByAppendingPathComponent:@"previews.json"] : nil;
}

/* lattice_ios_previews_read: what was written last, or NULL.  @supported is
 * whether this build has a helper at all.  Reads: not for the main loop. */
gchar *
lattice_ios_previews_read(
	gboolean *supported
){
	@autoreleasepool {
	NSURL *file = previews_file();
	NSData *data = file != nil ? [NSData dataWithContentsOfURL:file] : nil;

	*supported = file != nil;
	return data != nil ? g_strndup(data.bytes, data.length) : NULL;
	}
}

/* lattice_ios_previews_write: @text, or no file with NULL.  The helper reads
 * it while the phone is locked: closed only from a restart to the first
 * unlock, and in no backup.  Not for the main loop either. */
gboolean
lattice_ios_previews_write(
	const gchar *text
){
	@autoreleasepool {
	NSURL *file = previews_file();
	NSData *data;

	/* without a helper there is nothing to remove either */
	if (file == nil)
		return text == NULL;
	if (text == NULL)
		return [NSFileManager.defaultManager removeItemAtURL:file error:NULL] ||
		       ![NSFileManager.defaultManager fileExistsAtPath:file.path];
	data = [NSData dataWithBytesNoCopy:(void *)text length:strlen(text) freeWhenDone:NO];
	return [data writeToURL:file options:NSDataWritingAtomic |
	        NSDataWritingFileProtectionCompleteUntilFirstUserAuthentication error:NULL] &&
	       [file setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:NULL];
	}
}

/* libreios_push_helper: in the helper's process, which iOS starts before it
 * shows a notification; none of lattice runs there but this. */
gchar *
libreios_push_helper(
	const gchar *message,
	const gchar *group_dir
){
	g_autofree gchar *path = g_build_filename(group_dir, "previews.json", NULL);
	g_autofree gchar *keys = NULL;
	gsize length = 0;
	gchar *answer;

	if (!g_file_get_contents(path, &keys, &length, NULL))
		return NULL;
	answer = lattice_preview_open(message, keys);
	explicit_bzero(keys, length);
	return answer;
}

/* lattice_ios_push_set_badge: the number on the app's icon, none with 0.  iOS
 * refuses it when the user allowed no notifications: then there is none. */
void
lattice_ios_push_set_badge(
	guint count
){
	[UNUserNotificationCenter.currentNotificationCenter setBadgeCount:(NSInteger)count
	                                            withCompletionHandler:^(NSError *error) {
		if (error != nil)
			g_debug("push: the icon's number: %s", error.localizedDescription.UTF8String);
	}];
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
