/* lattice-ios-heic.m - HEIC photos on iOS: decoded in WebKit's process
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A stranger's HEVC is not decoded in lattice's process (AGENTS.md), and an
 * app on iOS can start no process of its own.  WebKit does: what a page shows
 * is read and decoded by a process that iOS keeps from the app's files, its
 * Keychain and the rest of the phone.  So each picture goes into an empty page
 * of its own, which may load nothing but that picture, and comes back as plain
 * pixels.
 *
 * Nothing the page says is trusted: its size is checked before it draws, the
 * size it draws at must fit what was asked for, and every strip of pixels has
 * a length known beforehand.  It has a limited time, one picture at a time.
 */

#import <Foundation/Foundation.h>
#import <WebKit/WebKit.h>

#include <lattice.h>

#include "lattice-ios.h"

/* how long one picture may take in all */
#define TIMEOUT_SECONDS (30)
/* rows of pixels in one answer: at most 8 MiB for the widest picture */
#define STRIP_ROWS (512)

static NSString *const PAGE =
	@"<!DOCTYPE html><meta http-equiv='Content-Security-Policy' content=\"default-src 'none'; img-src blob:\">";

/* the picture's own size, before anything is drawn */
static NSString *const LOAD =
	@"const bytes = Uint8Array.from(atob(data), c => c.charCodeAt(0));"
	 "const url = URL.createObjectURL(new Blob([bytes], {type: 'image/heic'}));"
	 "const img = new Image();"
	 "await new Promise((yes, no) => { img.onload = yes; img.onerror = () => no(new Error('no picture')); img.src = url; });"
	 "globalThis.img = img;"
	 "return [img.naturalWidth, img.naturalHeight];";

static NSString *const DRAW =
	@"const canvas = document.createElement('canvas');"
	 "canvas.width = width; canvas.height = height;"
	 "globalThis.context = canvas.getContext('2d', {willReadFrequently: true});"
	 "context.imageSmoothingQuality = 'high';"
	 "context.drawImage(img, 0, 0, width, height);"
	 "return true;";

static NSString *const READ =
	@"const pixels = context.getImageData(0, y, width, rows).data;"
	 "return await new Promise((yes, no) => { const r = new FileReader(); r.onerror = no;"
	 " r.onload = () => yes(r.result.slice(r.result.indexOf(',') + 1)); r.readAsDataURL(new Blob([pixels])); });";

/* One picture.  Its methods run on the main thread; the thread that asked
 * waits for @done and may stop waiting. */
@interface LatticeHeicJob : NSObject <WKNavigationDelegate>
@property (nonatomic) NSData *input;
@property (nonatomic) guint maxWidth;
@property (nonatomic) guint maxHeight;
@property (nonatomic) gint64 maxPixels;
@property (nonatomic) guint width;
@property (nonatomic) guint height;
@property (nonatomic) NSMutableData *pixels;   /* whole, or nil when it failed */
@property (nonatomic) NSString *problem;
@property (nonatomic) dispatch_semaphore_t done;
@end

@implementation LatticeHeicJob {
	WKWebView *_view;
	NSMutableData *_read;
}

- (void)start
{
	WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];

	/* no scripts but ours, and nothing is kept */
	configuration.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
	configuration.defaultWebpagePreferences.allowsContentJavaScript = NO;
	_view = [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 1, 1) configuration:configuration];
	_view.navigationDelegate = self;
	[_view loadHTMLString:PAGE baseURL:nil];
}

/* Once; also when the thread has given up. */
- (void)endWith:(NSString *)problem
{
	WKWebView *view = _view;

	if (view == nil)
		return;
	_view = nil;
	view.navigationDelegate = nil;
	[view stopLoading];
	self.problem = problem;
	if (problem == nil)
		self.pixels = _read;
	_read = nil;
	self.input = nil;
	dispatch_semaphore_signal(self.done);
}

- (void)call:(NSString *)script with:(NSDictionary *)arguments then:(void (^)(id answer))next
{
	[_view callAsyncJavaScript:script arguments:arguments inFrame:nil inContentWorld:WKContentWorld.defaultClientWorld
	         completionHandler:^(id answer, NSError *error) {
		if (self->_view == nil)
			return;
		if (error != nil)
			[self endWith:@"this HEIC picture is damaged, or this iOS cannot decode it"];
		else
			next(answer);
	}];
}

- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)navigation
{
	[self call:LOAD with:@{ @"data": [self.input base64EncodedStringWithOptions:0] } then:^(id answer) {
		[self drawSize:answer];
	}];
	self.input = nil;
}

- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error
{
	[self endWith:@"the decoder for HEIC pictures did not start"];
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view
{
	[self endWith:@"this HEIC picture stopped the decoder"];
}

/* The page goes nowhere else. */
- (void)webView:(WKWebView *)view decidePolicyForNavigationAction:(WKNavigationAction *)action
	decisionHandler:(void (^)(WKNavigationActionPolicy))decide
{
	decide([action.request.URL.absoluteString isEqualToString:@"about:blank"] ? WKNavigationActionPolicyAllow :
	       WKNavigationActionPolicyCancel);
}

- (void)drawSize:(id)answer
{
	double w = 0;
	double h = 0;
	double scale;

	if ([answer isKindOfClass:NSArray.class] && [answer count] == 2 && [answer[0] isKindOfClass:NSNumber.class] &&
	    [answer[1] isKindOfClass:NSNumber.class])
	{
		w = [answer[0] doubleValue];
		h = [answer[1] doubleValue];
	}
	if (!(w >= 1 && h >= 1 && w <= G_MAXINT && h <= G_MAXINT) || w * h > self.maxPixels)
	{
		[self endWith:@"this HEIC picture is empty or too large"];
		return;
	}
	scale = MIN(1.0, MIN(self.maxWidth / w, self.maxHeight / h));
	self.width = CLAMP((guint)(w * scale + 0.5), 1, self.maxWidth);
	self.height = CLAMP((guint)(h * scale + 0.5), 1, self.maxHeight);
	_read = [NSMutableData dataWithCapacity:(NSUInteger)self.width * self.height * 4];
	[self call:DRAW with:@{ @"width": @(self.width), @"height": @(self.height) } then:^(id drawn) {
		[self readFrom:0];
	}];
}

- (void)readFrom:(guint)y
{
	guint rows = MIN(STRIP_ROWS, self.height - y);

	[self call:READ with:@{ @"y": @(y), @"width": @(self.width), @"rows": @(rows) } then:^(id answer) {
		NSData *strip = [answer isKindOfClass:NSString.class] ?
			[[NSData alloc] initWithBase64EncodedString:answer options:0] : nil;

		if (strip.length != (NSUInteger)self.width * rows * 4)
		{
			[self endWith:@"this HEIC picture could not be read"];
			return;
		}
		[self->_read appendData:strip];
		if (y + rows < self.height)
			[self readFrom:y + rows];
		else
			[self endWith:nil];
	}];
}

@end

/* lattice_ios_heic_decode: a LatticeMediaHeicFunc.  Waits for the main
 * thread, where WebKit lives, so it must not be called there. */
GBytes *
lattice_ios_heic_decode(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	gint64   max_pixels,
	guint   *width,
	guint   *height,
	GError **error
){
	static GMutex one;
	LatticeHeicJob *job;
	GBytes *rgba = NULL;
	gsize length;
	gconstpointer bytes = g_bytes_get_data(data, &length);

	if (NSThread.isMainThread)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "HEIC pictures are not decoded here");
		return NULL;
	}
	@autoreleasepool {
	job = [LatticeHeicJob new];
	job.input = [NSData dataWithBytes:bytes length:length];
	job.maxWidth = max_width;
	job.maxHeight = max_height;
	job.maxPixels = max_pixels;
	job.done = dispatch_semaphore_create(0);
	g_mutex_lock(&one);
	dispatch_async(dispatch_get_main_queue(), ^{ [job start]; });
	if (dispatch_semaphore_wait(job.done, dispatch_time(DISPATCH_TIME_NOW, TIMEOUT_SECONDS * NSEC_PER_SEC)) != 0)
	{
		dispatch_async(dispatch_get_main_queue(), ^{ [job endWith:@"too late"]; });
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this HEIC picture took too long");
	}
	else if (job.pixels == nil)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, job.problem.UTF8String);
	else
	{
		*width = job.width;
		*height = job.height;
		rgba = g_bytes_new(job.pixels.bytes, job.pixels.length);
	}
	g_mutex_unlock(&one);
	}
	return rgba;
}
