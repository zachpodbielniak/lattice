/* lattice-ios-key.m - the iOS Keychain and Face ID
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * iOS has no keyring lattice's libsecret could use, so the tokens and keys
 * are in the passphrase store, and this LatticeSystemKey keeps that
 * passphrase in the Keychain: nobody types it.  The item never leaves the
 * device (no backup, no iCloud) and is readable only while it is unlocked.
 *
 * What liblattice writes to its file is the item's name, not a secret.  With
 * "ask for the user" on, the item itself is under an access control, so iOS
 * gives it out only after Face ID, Touch ID or the passcode.
 *
 * Every Keychain call may block, so they run on a dispatch queue; a GTask
 * brings the answer back to the main loop of lattice's thread.
 */

#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>
#import <UIKit/UIKit.h>

#include "lattice-ios.h"

#include <string.h>

/* the items' service: never changes, or stored passphrases are lost */
#define KEY_SERVICE @"lattice.passphrase"
/* the item's label says how it is protected; reading it needs no user */
#define LABEL_ASKS @"asks"
#define LABEL_OPEN @"open"
/* what the file holds: this, then the item's name */
#define SEALED_PREFIX "keychain:"
/* how long lattice goes on after it left the screen, to lock the page and to
 * hear a verification request; iOS stops an app after about 30 */
#define LEAVE_SECONDS (25)

struct _LatticeIosKey
{
	GObject       parent_instance;
	GMainContext *context;     /* lattice's, where the signals go out */
	gchar        *name;        /* the item in use, once opened or sealed */
	gboolean      asks;
	const gchar  *method;      /* a static string, set from a queue: atomic */
	void         *observers;   /* a retained NSArray */
	gboolean      ask_user;  /* an opening that starts now is for the app lock */
};

enum
{
	SIGNAL_LEFT,
	SIGNAL_RETURNED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void lattice_ios_key_iface_init(LatticeSystemKeyInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeIosKey, lattice_ios_key, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SYSTEM_KEY, lattice_ios_key_iface_init))

/* ── the Keychain ────────────────────────────────────────────────────── */

/* One question; the worker fills in the answer. */
typedef struct
{
	gchar    *name;
	gchar    *secret;  /* wiped */
	gboolean  asks;    /* the item's own protection */
	gboolean  user;    /* the app lock: ask, whatever that is */
} Job;

static void
job_free(
	gpointer data
){
	Job *job = data;

	lattice_secret_free(job->secret);
	g_free(job->name);
	g_free(job);
}

static NSMutableDictionary *
item_query(
	const gchar *name
){
	NSMutableDictionary *query = [@{
		(__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
		(__bridge id)kSecAttrService: KEY_SERVICE,
	} mutableCopy];

	if (name != NULL)
		query[(__bridge id)kSecAttrAccount] = @(name);
	return query;
}

/* The passphrase and its protection, as attributes to add or to change. */
static NSDictionary *
item_values(
	const gchar *secret,
	gboolean     asks
){
	id access = CFBridgingRelease(SecAccessControlCreateWithFlags(NULL,
		kSecAttrAccessibleWhenUnlockedThisDeviceOnly, asks ? kSecAccessControlUserPresence : 0, NULL));

	if (access == nil)
		return nil;
	return @{
		(__bridge id)kSecValueData: [NSData dataWithBytes:secret length:strlen(secret)],
		(__bridge id)kSecAttrAccessControl: access,
		(__bridge id)kSecAttrLabel: asks ? LABEL_ASKS : LABEL_OPEN,
	};
}

/* A lost item is told apart from one that may open the next time. */
static GError *
keychain_error(
	OSStatus status
){
	NSString *text;

	if (status == errSecItemNotFound)
		return g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND,
		                           "the key to lattice's data is not on this device any more");
	if (status == errSecUserCanceled)
		return g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "not unlocked");
	text = CFBridgingRelease(SecCopyErrorMessageString(status, NULL));
	return g_error_new(LATTICE_ERROR, LATTICE_ERROR_FAILED, "the Keychain said: %s (%d)",
	                   text != nil ? text.UTF8String : "an error", (int)status);
}

/* Waits until the app is in front: iOS shows Face ID only there. */
static void
wait_until_active(void)
{
	dispatch_semaphore_t active = dispatch_semaphore_create(0);

	dispatch_async(dispatch_get_main_queue(), ^{
		__block id observer = nil;

		if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
		{
			dispatch_semaphore_signal(active);
			return;
		}
		observer = [NSNotificationCenter.defaultCenter
			addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
			usingBlock:^(NSNotification *note) {
				(void)note;
				[NSNotificationCenter.defaultCenter removeObserver:observer];
				observer = nil;
				dispatch_semaphore_signal(active);
			}];
	});
	dispatch_semaphore_wait(active, DISPATCH_TIME_FOREVER);
}

/* Face ID, Touch ID or the passcode; the context then opens the item. */
static LAContext *
ask_user(
	NSString  *reason,
	GError   **error
){
	LAContext *context = [[LAContext alloc] init];
	dispatch_semaphore_t answered = dispatch_semaphore_create(0);
	__block BOOL allowed = NO;
	__block NSError *refused = nil;

	wait_until_active();
	[context evaluatePolicy:LAPolicyDeviceOwnerAuthentication localizedReason:reason
	                  reply:^(BOOL success, NSError *why) {
		allowed = success;
		refused = why;
		dispatch_semaphore_signal(answered);
	}];
	dispatch_semaphore_wait(answered, DISPATCH_TIME_FOREVER);
	if (allowed)
		return context;
	if (refused.code == LAErrorPasscodeNotSet)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "Set a passcode in the Settings app first.");
	else if (refused.code == LAErrorUserCancel || refused.code == LAErrorAppCancel ||
	         refused.code == LAErrorSystemCancel || refused.code == LAErrorAuthenticationFailed)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "not unlocked");
	else
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", refused.localizedDescription.UTF8String);
	return nil;
}

/* The item's passphrase into @job; with @context when the user was asked. */
static gboolean
read_secret(
	Job        *job,
	LAContext  *context,
	GError    **error
){
	NSMutableDictionary *query = item_query(job->name);
	CFTypeRef found = NULL;
	NSData *data;
	OSStatus status;

	query[(__bridge id)kSecReturnData] = @YES;
	if (context != nil)
		query[(__bridge id)kSecUseAuthenticationContext] = context;
	status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &found);
	if (status != errSecSuccess)
	{
		g_propagate_error(error, keychain_error(status));
		return FALSE;
	}
	data = CFBridgingRelease(found);
	job->secret = g_strndup(data.bytes, data.length);
	return TRUE;
}

static void
open_item(
	GTask *task
){
	Job *job = g_task_get_task_data(task);
	NSMutableDictionary *query = item_query(job->name);
	CFTypeRef found = NULL;
	NSDictionary *about;
	LAContext *context = nil;
	GError *error = NULL;
	OSStatus status;

	query[(__bridge id)kSecReturnAttributes] = @YES;
	status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &found);
	if (status != errSecSuccess)
	{
		g_task_return_error(task, keychain_error(status));
		return;
	}
	about = CFBridgingRelease(found);
	job->asks = [about[(__bridge id)kSecAttrLabel] isEqual:LABEL_ASKS];
	if (job->asks || job->user)
		context = ask_user(@"Unlock lattice", &error);
	/* a phone without a passcode has nobody to ask for, and an item that is
	 * not protected opens there: refusing would only lock the user out.  Any
	 * other answer but yes keeps it closed */
	if (!job->asks && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED))
		g_clear_error(&error);
	if (error != NULL || !read_secret(job, context, &error))
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/* Drops every item but @name: iOS keeps those of a deleted app, too. */
static void
delete_others(
	const gchar *name
){
	NSMutableDictionary *query = item_query(NULL);
	CFTypeRef found = NULL;

	query[(__bridge id)kSecReturnAttributes] = @YES;
	query[(__bridge id)kSecMatchLimit] = (__bridge id)kSecMatchLimitAll;
	if (SecItemCopyMatching((__bridge CFDictionaryRef)query, &found) != errSecSuccess)
		return;
	for (NSDictionary *item in (NSArray *)CFBridgingRelease(found))
	{
		NSString *other = item[(__bridge id)kSecAttrAccount];

		if (other != nil && ![other isEqual:@(name)])
			(void)SecItemDelete((__bridge CFDictionaryRef)item_query(other.UTF8String));
	}
}

static void
seal_item(
	GTask *task
){
	Job *job = g_task_get_task_data(task);
	NSMutableDictionary *item = item_query(job->name);
	NSDictionary *values = item_values(job->secret, job->asks);
	OSStatus status;

	if (values == nil)
	{
		g_task_return_error(task, keychain_error(errSecParam));
		return;
	}
	[item addEntriesFromDictionary:values];
	status = SecItemAdd((__bridge CFDictionaryRef)item, NULL);
	if (status != errSecSuccess)
	{
		g_task_return_error(task, keychain_error(status));
		return;
	}
	/* only now: when adding fails, the old one still opens the store */
	delete_others(job->name);
	g_task_return_boolean(task, TRUE);
}

/* The same item under the other protection, once the user agreed: changed in
 * place, so there is no moment without it. */
static void
protect_item(
	GTask *task
){
	Job *job = g_task_get_task_data(task);
	NSMutableDictionary *query = item_query(job->name);
	NSDictionary *values;
	LAContext *context;
	GError *error = NULL;
	OSStatus status;

	context = ask_user(job->asks ? @"Ask for you when lattice opens" : @"Stop asking when lattice opens", &error);
	if (context == nil || !read_secret(job, context, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	values = item_values(job->secret, job->asks);
	query[(__bridge id)kSecUseAuthenticationContext] = context;
	status = values == nil ? errSecParam
		: SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)values);
	if (status != errSecSuccess)
		g_task_return_error(task, keychain_error(status));
	else
		g_task_return_boolean(task, TRUE);
}

/* Runs @work on a queue; @task (transfer full) comes back to its context. */
static void
run_job(
	GTask  *task,
	Job    *job,
	void  (*work)(GTask *task)
){
	g_task_set_task_data(task, job, job_free);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			work(task);
		}
		g_object_unref(task);
	});
}

/* ── LatticeSystemKey ────────────────────────────────────────────────── */

static void
key_seal_async(
	LatticeSystemKey    *key,
	const gchar         *secret,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	Job *job = g_new0(Job, 1);

	job->name = g_uuid_string_random();
	job->secret = g_strdup(secret);
	/* sealed again after a failure: what the user chose stays */
	job->asks = LATTICE_IOS_KEY(key)->asks;
	run_job(g_task_new(key, cancellable, callback, user_data), job, seal_item);
}

static GBytes *
key_seal_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	GError           **error
){
	LatticeIosKey *self = LATTICE_IOS_KEY(key);
	Job *job = g_task_get_task_data(G_TASK(result));
	gchar *text;

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;
	g_free(self->name);
	self->name = g_strdup(job->name);
	text = g_strconcat(SEALED_PREFIX, job->name, NULL);
	return g_bytes_new_take(text, strlen(text));
}

static void
key_open_async(
	LatticeSystemKey    *key,
	GBytes              *sealed,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(key, cancellable, callback, user_data);
	g_autofree gchar *text = g_strndup(g_bytes_get_data(sealed, NULL), g_bytes_get_size(sealed));
	Job *job = g_new0(Job, 1);

	if (!g_str_has_prefix(text, SEALED_PREFIX))
	{
		job_free(job);
		g_task_return_error(task, keychain_error(errSecItemNotFound));
		g_object_unref(task);
		return;
	}
	job->name = g_strdup(text + strlen(SEALED_PREFIX));
	job->user = LATTICE_IOS_KEY(key)->ask_user;
	run_job(task, job, open_item);
}

/* The app lock: Face ID, Touch ID or the passcode, also when the switch that
 * has iOS guard the item itself is off. */
static void
key_set_ask_user(
	LatticeSystemKey *key,
	gboolean          ask
){
	LATTICE_IOS_KEY(key)->ask_user = ask;
}

static gchar *
key_open_finish(
	LatticeSystemKey  *key,
	GAsyncResult      *result,
	gboolean          *outdated,
	GError           **error
){
	LatticeIosKey *self = LATTICE_IOS_KEY(key);
	Job *job = g_task_get_task_data(G_TASK(result));

	*outdated = FALSE;
	/* known even when the user said no */
	if (job != NULL)
		self->asks = job->asks;
	if (!g_task_propagate_boolean(G_TASK(result), error))
		return NULL;
	g_free(self->name);
	self->name = g_strdup(job->name);
	return g_steal_pointer(&job->secret);
}

static void
lattice_ios_key_iface_init(
	LatticeSystemKeyInterface *iface
){
	iface->seal_async = key_seal_async;
	iface->seal_finish = key_seal_finish;
	iface->open_async = key_open_async;
	iface->open_finish = key_open_finish;
	iface->set_ask_user = key_set_ask_user;
}

/* ── asking for the user ─────────────────────────────────────────────── */

gboolean
lattice_ios_key_get_asks(
	LatticeIosKey *self
){
	return self->asks;
}

/* "Face ID", "Touch ID" or "passcode": what this device asks with. */
const gchar *
lattice_ios_key_get_method(
	LatticeIosKey *self
){
	return g_atomic_pointer_get(&self->method);
}

/* Looks that up on a queue: even making an LAContext waits as long as iOS
 * shows a prompt, and lattice must go on meanwhile. */
static void
look_up_method(
	LatticeIosKey *self
){
	g_object_ref(self);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			LAContext *context = [[LAContext alloc] init];
			const gchar *method = "passcode";

			if ([context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:NULL])
				method = context.biometryType == LABiometryTypeTouchID ? "Touch ID" : "Face ID";
			g_atomic_pointer_set(&self->method, method);
		}
		g_object_unref(self);
	});
}

/* Turns asking on or off; the user confirms either. */
void
lattice_ios_key_set_asks_async(
	LatticeIosKey *self,
	gboolean             asks,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(self, NULL, callback, user_data);
	Job *job;

	if (self->name == NULL)
	{
		g_task_return_error(task, keychain_error(errSecItemNotFound));
		g_object_unref(task);
		return;
	}
	job = g_new0(Job, 1);
	job->name = g_strdup(self->name);
	job->asks = asks;
	run_job(task, job, protect_item);
}

gboolean
lattice_ios_key_set_asks_finish(
	LatticeIosKey  *self,
	GAsyncResult         *result,
	GError              **error
){
	Job *job = g_task_get_task_data(G_TASK(result));

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;
	self->asks = job->asks;
	return TRUE;
}

/* ── leaving the app and coming back ─────────────────────────────────── */

static gboolean
emit_left(
	gpointer data
){
	g_signal_emit(data, signals[SIGNAL_LEFT], 0);
	return G_SOURCE_REMOVE;
}

static gboolean
emit_returned(
	gpointer data
){
	g_signal_emit(data, signals[SIGNAL_RETURNED], 0);
	return G_SOURCE_REMOVE;
}

static void
tell(
	LatticeIosKey *self,
	GSourceFunc          emit
){
	g_main_context_invoke_full(self->context, G_PRIORITY_HIGH, emit, g_object_ref(self), g_object_unref);
}

/* Lets lattice run a little longer, so that the page is locked before iOS
 * stops the app, and a request that comes meanwhile is told. */
static void
stay_a_moment(void)
{
	UIApplication *app = UIApplication.sharedApplication;
	__block UIBackgroundTaskIdentifier stay = UIBackgroundTaskInvalid;
	void (^end)(void) = ^{
		if (stay != UIBackgroundTaskInvalid)
			[app endBackgroundTask:stay];
		stay = UIBackgroundTaskInvalid;
	};

	stay = [app beginBackgroundTaskWithExpirationHandler:end];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(LEAVE_SECONDS * NSEC_PER_SEC)),
	               dispatch_get_main_queue(), end);
}

static void
lattice_ios_key_dispose(
	GObject *object
){
	LatticeIosKey *self = LATTICE_IOS_KEY(object);

	if (self->observers != NULL)
	{
		NSArray *observers = CFBridgingRelease(self->observers);

		self->observers = NULL;
		for (id observer in observers)
			[NSNotificationCenter.defaultCenter removeObserver:observer];
	}
	g_clear_pointer(&self->context, g_main_context_unref);
	g_clear_pointer(&self->name, g_free);
	G_OBJECT_CLASS(lattice_ios_key_parent_class)->dispose(object);
}

static void
lattice_ios_key_class_init(
	LatticeIosKeyClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_ios_key_dispose;
	/* the app went to the background; it is about to be in front again */
	signals[SIGNAL_LEFT] = g_signal_new("left", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                    G_TYPE_NONE, 0);
	signals[SIGNAL_RETURNED] = g_signal_new("returned", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                        NULL, G_TYPE_NONE, 0);
}

static void
lattice_ios_key_init(
	LatticeIosKey *self
){
	NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
	id left;
	id returned;

	self->context = g_main_context_ref_thread_default();
	self->method = "Face ID";
	look_up_method(self);
	left = [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil
		usingBlock:^(NSNotification *note) {
			(void)note;
			stay_a_moment();
			tell(self, emit_left);
		}];
	returned = [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil
		usingBlock:^(NSNotification *note) {
			(void)note;
			/* Settings may have changed it */
			look_up_method(self);
			tell(self, emit_returned);
		}];
	self->observers = (void *)CFBridgingRetain(@[left, returned]);
}

LatticeIosKey *
lattice_ios_key_new(void)
{
	return g_object_new(LATTICE_TYPE_IOS_KEY, NULL);
}
