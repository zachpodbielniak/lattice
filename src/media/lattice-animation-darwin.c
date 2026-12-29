/* lattice-animation-darwin.c - animated images on macOS: ImageIO in a sandboxed process
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * macOS has no glycin.  Its own ImageIO reads GIF, animated WebP and APNG,
 * but a stranger's image is not parsed in lattice's process: the program
 * is started again as a loader (lattice_media_run_loader()), one process
 * per image, which
 *
 *   1. has ImageIO decode a tiny image of its own of every type, since it
 *      loads its readers on first use and could not do so later;
 *   2. gives up everything with a sandbox profile that denies all, and
 *      checks that it did: no files, no other process, no network;
 *   3. only then reads the image, from its standard input, and answers
 *      with plain pixels on its standard output.
 *
 * It has no environment, no terminal and a limit on processor time.  The
 * process that asked trusts nothing it says: the size and the number of
 * frames are checked before any frame is decoded, every frame is a length
 * known beforehand, and one that takes too long is killed.  Without the
 * sandbox there is no decoding (the still picture is shown).
 */

#include "lattice.h"
#include "media/lattice-media-private.h"

#ifdef LATTICE_HAVE_IMAGEIO

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib-unix.h>

/* the word that makes the program a loader; nobody types it */
#define LOADER_WORD "image-loader"
#define LOADER_MAGIC (0x4c494d31)   /* "LIM1" */

/* how long one image may take in all, and the processor time it may use */
#define LOADER_TIMEOUT_US (30 * G_USEC_PER_SEC)
#define LOADER_CPU_SECONDS (20)
/* how often a waiting decode looks whether it was cancelled */
#define LOADER_POLL_MS (100)

/* the widest a frame is drawn: what lattice_media_decode_animation() takes */
#define LOADER_MAX_SIDE (4096)

typedef struct
{
	guint32 magic;
	guint32 length;     /* of the image, which follows */
} LoaderRequest;

typedef struct
{
	guint32 magic;
	guint32 width;
	guint32 height;
	guint32 n_frames;
} LoaderHeader;

/* the answer to a header: the size to draw each frame at */
typedef struct
{
	guint32 width;
	guint32 height;
} LoaderSize;

/* before each frame's pixels */
typedef struct
{
	guint32 magic;
	guint32 delay_ms;
} LoaderFrame;

/* ── the loader process ──────────────────────────────────────────────── */

/* 1x1 images of ours, for ImageIO to load its readers with */
static const guint8 WARM_GIF[] = {
	0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00, 0xff, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x21, 0xf9, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00,
	0x01, 0x00, 0x01, 0x00, 0x00, 0x02, 0x02, 0x44, 0x01, 0x00, 0x3b
};

static const guint8 WARM_PNG[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52,
	0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4,
	0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xd0,
	0x00, 0x00, 0x04, 0x81, 0x01, 0x80, 0x2c, 0x55, 0xce, 0xb0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
	0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
};

static const guint8 WARM_WEBP[] = {
	0x52, 0x49, 0x46, 0x46, 0x1c, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x4c,
	0x0f, 0x00, 0x00, 0x00, 0x2f, 0x00, 0x00, 0x00, 0x10, 0x07, 0x10, 0xfd, 0x8f, 0x02, 0x06, 0x22,
	0xa2, 0xff, 0x01, 0x00
};

static const guint8 WARM_WEBP_LOSSY[] = {
	0x52, 0x49, 0x46, 0x46, 0x38, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x20,
	0x2c, 0x00, 0x00, 0x00, 0x90, 0x01, 0x00, 0x9d, 0x01, 0x2a, 0x01, 0x00, 0x01, 0x00, 0x02, 0xc0,
	0x4c, 0x25, 0xa0, 0x02, 0x74, 0xba, 0x00, 0x03, 0x98, 0x00, 0xfe, 0xee, 0x43, 0x1f, 0xee, 0x6c,
	0x73, 0x8b, 0x70, 0x57, 0xff, 0x6d, 0x0f, 0xff, 0x5a, 0x1f, 0xfe, 0xb4, 0x3f, 0xe9, 0x40, 0x00
};

static const guint8 WARM_JPEG[] = {
	0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x48,
	0x00, 0x48, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x13, 0x13, 0x13, 0x13, 0x13, 0x13, 0x20,
	0x13, 0x13, 0x20, 0x2d, 0x20, 0x20, 0x20, 0x2d, 0x3d, 0x2d, 0x2d, 0x2d, 0x2d, 0x3d, 0x4d, 0x3d,
	0x3d, 0x3d, 0x3d, 0x3d, 0x4d, 0x5d, 0x4d, 0x4d, 0x4d, 0x4d, 0x4d, 0x4d, 0x5d, 0x5d, 0x5d, 0x5d,
	0x5d, 0x5d, 0x5d, 0x5d, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x83, 0x83, 0x83, 0x83, 0x83, 0x93,
	0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0x93, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x17, 0x18,
	0x18, 0x25, 0x23, 0x25, 0x40, 0x23, 0x23, 0x40, 0x99, 0x68, 0x55, 0x68, 0x99, 0x99, 0x99, 0x99,
	0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99,
	0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99,
	0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0xff, 0xc0,
	0x00, 0x11, 0x08, 0x00, 0x01, 0x00, 0x01, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
	0x01, 0xff, 0xc4, 0x00, 0x15, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0xff, 0xc4, 0x00, 0x14, 0x10, 0x01, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xc4,
	0x00, 0x15, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x04, 0x05, 0xff, 0xc4, 0x00, 0x14, 0x11, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xda, 0x00, 0x0c, 0x03,
	0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xbc, 0x01, 0xd5, 0x9f, 0xff, 0xd9
};

/* A hostile image that crashes the decoder ends the loader without a
 * crash report (and its dialog) naming lattice. */
static void
on_crash(
	int sig
){
	(void)sig;
	_exit(EXIT_FAILURE);
}

/* Reads or writes all of @length on a blocking descriptor. */
static gboolean
loader_read(
	void  *buffer,
	gsize  length
){
	guint8 *p = buffer;

	while (length > 0)
	{
		gssize n = read(STDIN_FILENO, p, length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return FALSE;
		p += n;
		length -= (gsize)n;
	}
	return TRUE;
}

static gboolean
loader_write(
	const void *buffer,
	gsize       length
){
	const guint8 *p = buffer;

	while (length > 0)
	{
		gssize n = write(STDOUT_FILENO, p, length);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return FALSE;
		p += n;
		length -= (gsize)n;
	}
	return TRUE;
}

/* A number out of a CoreFoundation dictionary; @fallback without one. */
static gdouble
dict_number(
	CFDictionaryRef dict,
	CFStringRef     key,
	gdouble         fallback
){
	CFTypeRef value = dict != NULL ? CFDictionaryGetValue(dict, key) : NULL;
	gdouble number = 0;

	if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID() ||
	    !CFNumberGetValue(value, kCFNumberDoubleType, &number) || !isfinite(number))
		return fallback;
	return number;
}

/* How long frame @index is shown, in milliseconds. */
static guint32
frame_delay(
	CGImageSourceRef source,
	gsize            index
){
	const struct
	{
		CFStringRef dict;
		CFStringRef unclamped;
		CFStringRef clamped;
	} kinds[] = {
		{ kCGImagePropertyGIFDictionary, kCGImagePropertyGIFUnclampedDelayTime, kCGImagePropertyGIFDelayTime },
		{ kCGImagePropertyWebPDictionary, kCGImagePropertyWebPUnclampedDelayTime, kCGImagePropertyWebPDelayTime },
		{ kCGImagePropertyPNGDictionary, kCGImagePropertyAPNGUnclampedDelayTime, kCGImagePropertyAPNGDelayTime },
	};
	CFDictionaryRef properties = CGImageSourceCopyPropertiesAtIndex(source, index, NULL);
	gdouble seconds = 0;
	guint i;

	if (properties == NULL)
		return 0;
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		CFTypeRef dict = CFDictionaryGetValue(properties, kinds[i].dict);

		if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID())
			continue;
		seconds = dict_number(dict, kinds[i].unclamped, dict_number(dict, kinds[i].clamped, 0));
		break;
	}
	CFRelease(properties);
	return (guint32)(CLAMP(seconds, 0, 3600) * 1000 + 0.5);
}

/*
 * One frame drawn at width x height, not premultiplied, in sRGB.  A still
 * picture is turned the way its EXIF asks for (@oriented).
 */
static guint8 *
draw_frame(
	CGImageSourceRef source,
	gsize            index,
	guint            width,
	guint            height,
	gboolean         oriented
){
	CGColorSpaceRef space;
	CGContextRef context;
	CGImageRef image;
	guint8 *pixels;
	guint8 *p;
	gsize size = (gsize)width * height * 4;

	if (oriented)
	{
		const void *keys[] = { kCGImageSourceCreateThumbnailFromImageAlways,
		                       kCGImageSourceCreateThumbnailWithTransform };
		const void *values[] = { kCFBooleanTrue, kCFBooleanTrue };
		CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
		                                             &kCFTypeDictionaryValueCallBacks);

		image = CGImageSourceCreateThumbnailAtIndex(source, index, options);
		CFRelease(options);
	}
	else
		image = CGImageSourceCreateImageAtIndex(source, index, NULL);
	if (image == NULL)
		return NULL;

	pixels = g_malloc0(size);
	space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	context = CGBitmapContextCreate(pixels, width, height, 8, (gsize)width * 4, space,
	                                (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
	CGColorSpaceRelease(space);
	if (context == NULL)
	{
		CGImageRelease(image);
		g_free(pixels);
		return NULL;
	}
	CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
	CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
	CGContextRelease(context);
	CGImageRelease(image);

	for (p = pixels; p < pixels + size; p += 4)
	{
		guint alpha = p[3];

		if (alpha == 0xff || alpha == 0)
			continue;
		p[0] = (guint8)MIN((p[0] * 255u + alpha / 2) / alpha, 255u);
		p[1] = (guint8)MIN((p[1] * 255u + alpha / 2) / alpha, 255u);
		p[2] = (guint8)MIN((p[2] * 255u + alpha / 2) / alpha, 255u);
	}
	return pixels;
}

/* Everything done once to an image of ours (see the top of the file). */
static void
warm_up(
	const guint8 *data,
	gsize         length
){
	CFDataRef bytes = CFDataCreateWithBytesNoCopy(NULL, data, (CFIndex)length, kCFAllocatorNull);
	CGImageSourceRef source = CGImageSourceCreateWithData(bytes, NULL);

	if (source != NULL)
	{
		(void)CGImageSourceGetCount(source);
		(void)CGImageSourceGetStatusAtIndex(source, 0);
		(void)frame_delay(source, 0);
		g_free(draw_frame(source, 0, 2, 2, FALSE));
		g_free(draw_frame(source, 0, 2, 2, TRUE));
		CFRelease(source);
	}
	CFRelease(bytes);
}

/*
 * Gives up everything, for good.  sandbox_init() has been marked
 * deprecated since 10.8 and has no replacement for a program that is not
 * an app of the App Store; it is looked up at run time, so a macOS without
 * it means no decoding, not a program that does not start.
 */
static gboolean
enter_sandbox(void)
{
	typedef int (*SandboxInit)(const char *profile, guint64 flags, char **error);
	SandboxInit init = (SandboxInit)dlsym(RTLD_DEFAULT, "sandbox_init");
	char *message = NULL;
	int fd;

	if (init == NULL || init("(version 1)(deny default)", 0, &message) != 0)
		return FALSE;
	/* it says yes: does it hold? */
	fd = open("/", O_RDONLY);
	if (fd >= 0)
	{
		close(fd);
		return FALSE;
	}
	return TRUE;
}

static gint
run_loader(void)
{
	static const int crashes[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGABRT, SIGFPE, SIGSYS };
	const struct rlimit cpu = { LOADER_CPU_SECONDS, LOADER_CPU_SECONDS };
	const struct rlimit none = { 0, 0 };
	LoaderRequest request;
	LoaderHeader header = { LOADER_MAGIC, 0, 0, 0 };
	LoaderSize size;
	CGImageSourceRef source;
	CFDictionaryRef properties;
	CFDataRef bytes;
	guint8 *data;
	gsize count;
	gsize i;
	guint orientation;

	for (i = 0; i < G_N_ELEMENTS(crashes); i++)
		(void)signal(crashes[i], on_crash);
	(void)setrlimit(RLIMIT_CPU, &cpu);
	(void)setrlimit(RLIMIT_CORE, &none);

	warm_up(WARM_GIF, sizeof(WARM_GIF));
	warm_up(WARM_PNG, sizeof(WARM_PNG));
	warm_up(WARM_WEBP, sizeof(WARM_WEBP));
	warm_up(WARM_WEBP_LOSSY, sizeof(WARM_WEBP_LOSSY));
	warm_up(WARM_JPEG, sizeof(WARM_JPEG));
	if (!enter_sandbox())
		return EXIT_FAILURE;

	/* from here on: a stranger's image */
	if (!loader_read(&request, sizeof(request)) || request.magic != LOADER_MAGIC || request.length == 0 ||
	    (gint64)request.length > LATTICE_MEDIA_MAX_DECODE_BYTES)
		return EXIT_FAILURE;
	data = g_malloc(request.length);
	if (!loader_read(data, request.length))
		return EXIT_FAILURE;
	bytes = CFDataCreateWithBytesNoCopy(NULL, data, (CFIndex)request.length, kCFAllocatorNull);
	source = CGImageSourceCreateWithData(bytes, NULL);
	if (source == NULL)
		return EXIT_FAILURE;

	/* the header: nothing is decoded before the asker has seen it */
	count = CGImageSourceGetCount(source);
	properties = count > 0 ? CGImageSourceCopyPropertiesAtIndex(source, 0, NULL) : NULL;
	if (properties == NULL)
		return EXIT_FAILURE;
	header.width = (guint32)CLAMP(dict_number(properties, kCGImagePropertyPixelWidth, 0), 0, G_MAXINT32);
	header.height = (guint32)CLAMP(dict_number(properties, kCGImagePropertyPixelHeight, 0), 0, G_MAXINT32);
	header.n_frames = (guint32)MIN(count, (gsize)G_MAXINT32);
	orientation = (guint)CLAMP(dict_number(properties, kCGImagePropertyOrientation, 1), 1, 8);
	CFRelease(properties);
	/* 5 to 8 lie on their side; only a still picture has one */
	if (count == 1 && orientation >= 5)
	{
		guint32 side = header.width;

		header.width = header.height;
		header.height = side;
	}
	if (!loader_write(&header, sizeof(header)) || !loader_read(&size, sizeof(size)) ||
	    size.width == 0 || size.height == 0 || size.width > LOADER_MAX_SIDE || size.height > LOADER_MAX_SIDE)
		return EXIT_FAILURE;

	for (i = 0; i < count; i++)
	{
		LoaderFrame frame = { LOADER_MAGIC, 0 };
		guint8 *pixels;

		/* a frame whose data is cut short is no frame */
		if (CGImageSourceGetStatusAtIndex(source, i) != kCGImageStatusComplete)
			return EXIT_FAILURE;
		frame.delay_ms = frame_delay(source, i);
		pixels = draw_frame(source, i, size.width, size.height, count == 1 && orientation != 1);
		if (pixels == NULL || !loader_write(&frame, sizeof(frame)) ||
		    !loader_write(pixels, (gsize)size.width * size.height * 4))
			return EXIT_FAILURE;
		g_free(pixels);
		CGImageSourceRemoveCacheAtIndex(source, i);
	}
	return EXIT_SUCCESS;
}

/* ── the process that asks ───────────────────────────────────────────── */

/* the program to start as a loader; set once, before any thread */
static gchar *loader_program = NULL;

struct _LatticeImageLoader
{
	GSubprocess  *process;
	GCancellable *cancellable;
	gint64        deadline;
	int           in;    /* its standard input and output; the pipes' own */
	int           out;
	gsize         frame_bytes;
};

gboolean
lattice_image_loader_available(void)
{
	return loader_program != NULL;
}

/* lattice_media_run_loader() on macOS */
gboolean
lattice_image_loader_main(
	gint    argc,
	gchar **argv,
	gint   *status
){
	char path[PATH_MAX];
	guint32 length = sizeof(path);

	if (argc == 2 && strcmp(argv[1], LOADER_WORD) == 0)
	{
		*status = run_loader();
		return TRUE;
	}
	if (loader_program == NULL && _NSGetExecutablePath(path, &length) == 0)
		loader_program = realpath(path, NULL);
	return FALSE;
}

/*
 * Moves all of @length to or from the loader, looking for a cancel and at
 * the clock while it waits.  A loader that died or fell silent is an image
 * that could not be read.
 */
static gboolean
transfer(
	LatticeImageLoader  *self,
	gboolean             sending,
	void                *buffer,
	gsize                length,
	GError             **error
){
	guint8 *p = buffer;

	while (length > 0)
	{
		struct pollfd wait = { sending ? self->in : self->out, sending ? POLLOUT : POLLIN, 0 };
		gssize n;

		if (self->cancellable != NULL && g_cancellable_set_error_if_cancelled(self->cancellable, error))
			return FALSE;
		if (g_get_monotonic_time() > self->deadline)
			break;
		if (poll(&wait, 1, LOADER_POLL_MS) <= 0)
			continue;
		n = sending ? write(wait.fd, p, length) : read(wait.fd, p, length);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0)
			break;
		p += n;
		length -= (gsize)n;
	}
	if (length == 0)
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
	return FALSE;
}

void
lattice_image_loader_free(
	LatticeImageLoader *self
){
	if (self->process != NULL)
		g_subprocess_force_exit(self->process);
	g_clear_object(&self->process);
	g_clear_object(&self->cancellable);
	g_free(self);
}

/*
 * lattice_image_loader_new:
 *
 * Starts a loader for @data and returns what the image's header says.
 * Nothing of it was checked: the caller does, and answers with the size it
 * wants (lattice_image_loader_set_size()) before a frame is decoded.
 */
LatticeImageLoader *
lattice_image_loader_new(
	GBytes        *data,
	GCancellable  *cancellable,
	guint         *width,
	guint         *height,
	guint         *n_frames,
	GError       **error
){
	g_autoptr(LatticeImageLoader) self = g_new0(LatticeImageLoader, 1);
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	gchar *environment[] = { NULL };
	const gchar *argv[] = { loader_program, LOADER_WORD, NULL };
	LoaderRequest request = { LOADER_MAGIC, (guint32)g_bytes_get_size(data) };
	LoaderHeader header;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
	                                     G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_subprocess_launcher_set_environ(launcher, environment);
	g_subprocess_launcher_set_cwd(launcher, "/");
	self->process = g_subprocess_launcher_spawnv(launcher, argv, NULL);
	if (self->process == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the image loader could not be started");
		return NULL;
	}
	g_set_object(&self->cancellable, cancellable);
	self->deadline = g_get_monotonic_time() + LOADER_TIMEOUT_US;
	self->in = g_unix_output_stream_get_fd(G_UNIX_OUTPUT_STREAM(g_subprocess_get_stdin_pipe(self->process)));
	self->out = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(g_subprocess_get_stdout_pipe(self->process)));
	(void)g_unix_set_fd_nonblocking(self->in, TRUE, NULL);
	(void)g_unix_set_fd_nonblocking(self->out, TRUE, NULL);
	/* writing to a loader that died is an error here, never a signal */
	(void)fcntl(self->in, F_SETNOSIGPIPE, 1);

	if (!transfer(self, TRUE, &request, sizeof(request), error) ||
	    !transfer(self, TRUE, (void *)g_bytes_get_data(data, NULL), request.length, error) ||
	    !transfer(self, FALSE, &header, sizeof(header), error))
		return NULL;
	if (header.magic != LOADER_MAGIC)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
		return NULL;
	}
	*width = header.width;
	*height = header.height;
	*n_frames = header.n_frames;
	return g_steal_pointer(&self);
}

gboolean
lattice_image_loader_set_size(
	LatticeImageLoader  *self,
	guint                width,
	guint                height,
	GError             **error
){
	LoaderSize size = { width, height };

	self->frame_bytes = (gsize)width * height * 4;
	return transfer(self, TRUE, &size, sizeof(size), error);
}

/* The next frame's pixels (RGBA rows of width x 4, not premultiplied). */
GBytes *
lattice_image_loader_next_frame(
	LatticeImageLoader  *self,
	guint               *delay_ms,
	GError             **error
){
	g_autofree guint8 *pixels = NULL;
	LoaderFrame frame;

	if (!transfer(self, FALSE, &frame, sizeof(frame), error))
		return NULL;
	if (frame.magic != LOADER_MAGIC)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
		return NULL;
	}
	pixels = g_malloc(self->frame_bytes);
	if (!transfer(self, FALSE, pixels, self->frame_bytes, error))
		return NULL;
	*delay_ms = frame.delay_ms;
	return g_bytes_new_take(g_steal_pointer(&pixels), self->frame_bytes);
}

#endif /* LATTICE_HAVE_IMAGEIO */
