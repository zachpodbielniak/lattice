/* lattice-tui-images.c - inline images on kitty and sixel terminals
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * ui.tui.images: "none" draws placeholders only; "kitty" or "sixel" trust
 * the user; "auto" asks the terminal, once, before curses starts:
 *
 *   ESC _Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA ESC \   kitty graphics query
 *   ESC [c                                        primary device attributes
 *
 * and reads the answers from /dev/tty in raw mode, stopping at the DA1
 * reply (every terminal answers DA1) or after DETECT_TIMEOUT_MS, so a
 * silent terminal can never hang start-up.  "_Gi=31;OK" means kitty; a 4
 * among the DA1 parameters means sixel.  Inside tmux or screen (which do
 * not pass graphics through by default) auto means none.
 *
 * What is drawn is the real image once liblattice fetched and decoded it
 * (lattice_app_download_media_async(), lattice_media_decode_image(), at
 * most THUMB_MAX pixels), and until then the message's BlurHash, decoded
 * small by liblattice:
 * remote media are only ever fetched through the authenticated mxc path
 * (M1), never from here.
 */

#include "lattice-tui-private.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define DETECT_TIMEOUT_MS (300)

/* Cell size assumed when encoding a sixel (terminals scale nothing). */
#define SIXEL_CELL_W (10)
#define SIXEL_CELL_H (20)

const gchar *
lattice_tui_gfx_name(
	TuiGfx gfx
){
	switch (gfx)
	{
	case TUI_GFX_KITTY:
		return "kitty";
	case TUI_GFX_SIXEL:
		return "sixel";
	case TUI_GFX_NONE:
	default:
		return "none";
	}
}

/*
 * query_terminal:
 *
 * Writes the queries to the controlling terminal and collects its answer
 * until the DA1 reply ends or the deadline passes.
 */
static gchar *
query_terminal(void)
{
	static const gchar query[] = "\033_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\033\\\033[c";
	struct termios saved;
	struct termios raw;
	GString *reply;
	gint64 deadline;
	gint fd;

	fd = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	if (tcgetattr(fd, &saved) != 0)
	{
		close(fd);
		return NULL;
	}
	raw = saved;
	raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
	raw.c_cc[VMIN] = 0;
	raw.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &raw);

	reply = g_string_new(NULL);
	if (write(fd, query, sizeof(query) - 1) == (ssize_t)(sizeof(query) - 1))
	{
		deadline = g_get_monotonic_time() + DETECT_TIMEOUT_MS * 1000;
		while (reply->len < 512)
		{
			struct pollfd pfd;
			gint64 left;
			gchar buf[128];
			ssize_t got;

			left = (deadline - g_get_monotonic_time()) / 1000;
			if (left <= 0)
				break;
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			if (poll(&pfd, 1, (gint)left) <= 0)
				break;
			got = read(fd, buf, sizeof(buf));
			if (got <= 0)
			{
				if (got < 0 && errno == EINTR)
					continue;
				break;
			}
			g_string_append_len(reply, buf, got);
			/* DA1 is "ESC [ ? ... c": the last answer, so we are done */
			if (strstr(reply->str, "\033[?") != NULL && reply->str[reply->len - 1] == 'c')
				break;
		}
	}
	tcsetattr(fd, TCSANOW, &saved);
	close(fd);
	return g_string_free(reply, FALSE);
}

/*
 * lattice_tui_gfx_detect:
 *
 * Resolves ui.tui.images to what will be drawn.
 */
TuiGfx
lattice_tui_gfx_detect(
	const gchar *setting
){
	g_autofree gchar *reply = NULL;
	const gchar *term;
	const gchar *da;

	if (g_strcmp0(setting, "kitty") == 0)
		return TUI_GFX_KITTY;
	if (g_strcmp0(setting, "sixel") == 0)
		return TUI_GFX_SIXEL;
	if (g_strcmp0(setting, "auto") != 0)
		return TUI_GFX_NONE;

	/* multiplexers and dumb terminals: placeholders */
	term = g_getenv("TERM");
	if (g_getenv("TMUX") != NULL || g_getenv("STY") != NULL || term == NULL ||
	    g_str_has_prefix(term, "screen") || g_str_has_prefix(term, "tmux") || g_strcmp0(term, "dumb") == 0 ||
	    g_str_has_prefix(term, "linux"))
		return TUI_GFX_NONE;
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
		return TUI_GFX_NONE;

	reply = query_terminal();
	if (reply == NULL)
		return TUI_GFX_NONE;
	if (strstr(reply, "_Gi=31;OK") != NULL)
		return TUI_GFX_KITTY;
	da = strstr(reply, "\033[?");
	if (da != NULL)
	{
		g_auto(GStrv) params = NULL;
		g_autofree gchar *list = NULL;
		const gchar *end = strchr(da, 'c');
		guint i;

		list = (end != NULL) ? g_strndup(da + 3, (gsize)(end - da - 3)) : g_strdup(da + 3);
		params = g_strsplit(list, ";", -1);
		for (i = 0; params[i] != NULL; i++)
		{
			if (strcmp(params[i], "4") == 0)
				return TUI_GFX_SIXEL;
		}
	}
	return TUI_GFX_NONE;
}

/* ── real thumbnails ─────────────────────────────────────────────────── */

/* Thumbnails are decoded at most this size (pixels), whatever the cells. */
#define THUMB_MAX (320)

/* How many are kept (at most 400 KiB each), and how long after a failed
 * download the next one is tried. */
#define THUMBS_KEEP      (64)
#define THUMB_RETRY_USEC (30 * G_TIME_SPAN_SECOND)

typedef struct
{
	LatticeTuiBackend *self;
	gchar             *mxc;
} ThumbLoad;

static void
thumb_free(
	gpointer data
){
	TuiThumb *thumb = data;

	g_clear_pointer(&thumb->rgba, g_bytes_unref);
	g_free(thumb);
}

static void
load_free(
	ThumbLoad *load
){
	g_object_unref(load->self);
	g_free(load->mxc);
	g_free(load);
}

/* It did not come, or is no picture: tried again after a while (the
 * network was away), not at every redraw. */
static void
load_failed(
	ThumbLoad *load
){
	TuiThumb *thumb = (load->self->thumbs != NULL) ? g_hash_table_lookup(load->self->thumbs, load->mxc) : NULL;

	if (thumb != NULL)
		thumb->failed_at = g_get_monotonic_time();
	load_free(load);
}

/* Makes room for one more: the one drawn longest ago goes.  What is on
 * screen was drawn just now, and is far fewer than THUMBS_KEEP. */
static void
thumbs_trim(
	GHashTable *thumbs
){
	while (g_hash_table_size(thumbs) >= THUMBS_KEEP)
	{
		GHashTableIter iter;
		gpointer key;
		gpointer value;
		const gchar *oldest = NULL;
		gint64 used = G_MAXINT64;

		g_hash_table_iter_init(&iter, thumbs);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
			if (((TuiThumb *)value)->used >= used)
				continue;
			used = ((TuiThumb *)value)->used;
			oldest = key;
		}
		g_hash_table_remove(thumbs, oldest);
	}
}

/* decoded (on a worker thread): it is drawn from now on */
static void
on_thumb_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThumbLoad *load = user_data;
	g_autoptr(GBytes) rgba = NULL;
	g_autoptr(GError) error = NULL;
	TuiThumb *thumb;
	guint w = 0;
	guint h = 0;

	(void)source;
	rgba = lattice_media_decode_image_finish(result, &w, &h, &error);
	thumb = (load->self->thumbs != NULL) ? g_hash_table_lookup(load->self->thumbs, load->mxc) : NULL;
	if (rgba != NULL && thumb != NULL)
	{
		thumb->rgba = g_steal_pointer(&rgba);
		thumb->w = w;
		thumb->h = h;
		lattice_tui_queue_redraw(load->self);
	}
	else if (rgba == NULL)
	{
		load_failed(load);
		return;
	}
	load_free(load);
}

static void
on_thumb(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ThumbLoad *load = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		load_failed(load);
		return;
	}
	/* decoded by liblattice, bounded, at display size, off the UI thread */
	lattice_media_decode_image_async(bytes, THUMB_MAX, THUMB_MAX, NULL, on_thumb_decoded, load);
}

/* The decoded thumbnail of @mxc, or NULL (asked for the first time, or
 * again some time after it failed). */
static TuiThumb *
thumb_for(
	LatticeTuiBackend *self,
	const gchar       *mxc
){
	TuiThumb *thumb;
	ThumbLoad *load;

	if (mxc == NULL || self->app == NULL)
		return NULL;
	if (self->thumbs == NULL)
		self->thumbs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, thumb_free);
	thumb = g_hash_table_lookup(self->thumbs, mxc);
	if (thumb != NULL)
	{
		thumb->used = g_get_monotonic_time();
		if (thumb->rgba != NULL)
			return thumb;
		if (thumb->failed_at == 0 || thumb->used - thumb->failed_at < THUMB_RETRY_USEC)
			return NULL;
		thumb->failed_at = 0;
	}
	else
	{
		thumbs_trim(self->thumbs);
		thumb = g_new0(TuiThumb, 1);
		thumb->used = g_get_monotonic_time();
		g_hash_table_insert(self->thumbs, g_strdup(mxc), thumb);
	}
	/* within media.auto_download_max_mb the library decides */
	load = g_new0(ThumbLoad, 1);
	load->self = g_object_ref(self);
	load->mxc = g_strdup(mxc);
	lattice_app_download_media_async(self->app, mxc, THUMB_MAX, THUMB_MAX, NULL, on_thumb, load);
	return NULL;
}

/* @thumb resampled (nearest) to @w x @h RGBA. */
static GBytes *
resample(
	TuiThumb *thumb,
	guint     w,
	guint     h
){
	const guint8 *src;
	guint8 *out;
	guint x;
	guint y;

	src = g_bytes_get_data(thumb->rgba, NULL);
	out = g_malloc((gsize)w * h * 4);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			memcpy(out + ((gsize)y * w + x) * 4,
			       src + ((gsize)(y * thumb->h / h) * thumb->w + (x * thumb->w / w)) * 4, 4);
	return g_bytes_new_take(out, (gsize)w * h * 4);
}

/**
 * lattice_tui_images_forget:
 * @self: the backend
 *
 * Drops the decoded thumbnails (account switch, shutdown).
 */
void
lattice_tui_images_forget(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->thumbs, g_hash_table_unref);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* The BlurHash as RGBA, @w x @h pixels (liblattice bounds both). */
static GBytes *
decode(
	const gchar *hash,
	guint        w,
	guint        h
){
	return lattice_blurhash_decode(hash, CLAMP(w, 1u, (guint)LATTICE_BLURHASH_MAX_DECODE_SIZE),
	                               CLAMP(h, 1u, (guint)LATTICE_BLURHASH_MAX_DECODE_SIZE), 1.0, NULL);
}

/*
 * kitty_draw:
 *
 * Transmits and shows the placeholder scaled to @image's cells, in
 * 4096-byte base64 chunks as the protocol asks; C=1 keeps the cursor
 * where curses left it.
 */
static void
kitty_draw(
	LatticeTuiBackend *self,
	TuiImage          *image
){
	g_autoptr(GBytes) pixels = NULL;
	g_autofree gchar *b64 = NULL;
	TuiThumb *thumb;
	guint w = 64;
	guint h;
	gsize len;
	gsize off;

	thumb = thumb_for(self, image->mxc);
	if (thumb != NULL)
	{
		/* the real image, as decoded; kitty scales it into the cells */
		pixels = g_bytes_ref(thumb->rgba);
		w = thumb->w;
		h = thumb->h;
	}
	else
	{
		h = (image->media_w > 0 && image->media_h > 0) ? MAX(1u, w * image->media_h / image->media_w) : 40;
		pixels = (image->hash != NULL && *image->hash != '\0') ? decode(image->hash, w, h) : NULL;
	}
	if (pixels == NULL)
		return;
	b64 = g_base64_encode(g_bytes_get_data(pixels, NULL), g_bytes_get_size(pixels));
	len = strlen(b64);
	printf("\0337\033[%d;%dH", image->y + 1, image->x + 1);
	for (off = 0; off < len; off += 4096)
	{
		gsize chunk = MIN((gsize)4096, len - off);
		gboolean more = off + chunk < len;

		if (off == 0)
			printf("\033_Ga=T,f=32,s=%u,v=%u,c=%d,r=%d,C=1,q=2,m=%d;", w, h, image->cols, image->rows, more ? 1 : 0);
		else
			printf("\033_Gm=%d;", more ? 1 : 0);
		fwrite(b64 + off, 1, chunk, stdout);
		printf("\033\\");
	}
	printf("\0338");
}

/*
 * sixel_draw:
 *
 * The placeholder as a sixel image the size of @image's cells (assumed
 * SIXEL_CELL_W x SIXEL_CELL_H pixels), in a 6x6x6 colour cube.
 */
static void
sixel_draw(
	LatticeTuiBackend *self,
	TuiImage          *image
){
	g_autoptr(GBytes) pixels = NULL;
	TuiThumb *thumb;
	const guint8 *px;
	guint w;
	guint h;
	guint band;
	guint c;
	gboolean used[216];

	w = (guint)image->cols * SIXEL_CELL_W;
	h = (guint)image->rows * SIXEL_CELL_H;
	w = MIN(w, (guint)LATTICE_BLURHASH_MAX_DECODE_SIZE);
	h = MIN(h, (guint)LATTICE_BLURHASH_MAX_DECODE_SIZE);
	thumb = thumb_for(self, image->mxc);
	if (thumb != NULL)
		pixels = resample(thumb, w, h);
	else if (image->hash != NULL && *image->hash != '\0')
		pixels = decode(image->hash, w, h);
	if (pixels == NULL)
		return;
	px = g_bytes_get_data(pixels, NULL);

	memset(used, 0, sizeof(used));
	printf("\0337\033[%d;%dH\033Pq\"1;1;%u;%u", image->y + 1, image->x + 1, w, h);
	for (c = 0; c < 216; c++)
		printf("#%u;2;%u;%u;%u", c, (c / 36) * 20, ((c / 6) % 6) * 20, (c % 6) * 20);
	for (band = 0; band < h; band += 6)
	{
		/* which colours occur in this band */
		guint x;
		guint y;

		memset(used, 0, sizeof(used));
		for (y = band; y < MIN(band + 6, h); y++)
		{
			for (x = 0; x < w; x++)
			{
				const guint8 *p = px + ((gsize)y * w + x) * 4;

				used[(p[0] * 6 / 256) * 36 + (p[1] * 6 / 256) * 6 + p[2] * 6 / 256] = TRUE;
			}
		}
		for (c = 0; c < 216; c++)
		{
			if (!used[c])
				continue;
			printf("#%u", c);
			for (x = 0; x < w; x++)
			{
				guint bits = 0;

				for (y = band; y < MIN(band + 6, h); y++)
				{
					const guint8 *p = px + ((gsize)y * w + x) * 4;
					guint idx = (p[0] * 6 / 256) * 36 + (p[1] * 6 / 256) * 6 + p[2] * 6 / 256;

					if (idx == c)
						bits |= 1u << (y - band);
				}
				putchar((gint)('?' + bits));
			}
			putchar('$');
		}
		putchar('-');
	}
	printf("\033\\\0338");
}

/*
 * lattice_tui_images_clear:
 *
 * Before a frame: forget last frame's placements, delete kitty images
 * and, after sixels, make curses repaint every cell (sixel pixels are not
 * cells curses knows about).
 */
void
lattice_tui_images_clear(
	LatticeTuiBackend *self
){
	g_ptr_array_set_size(self->images, 0);
	if (!self->images_shown)
		return;
	if (self->gfx == TUI_GFX_KITTY)
	{
		printf("\033_Ga=d,d=A,q=2\033\\");
		fflush(stdout);
	}
	else if (self->gfx == TUI_GFX_SIXEL)
		clearok(curscr, TRUE);
	self->images_shown = FALSE;
}

/*
 * lattice_tui_images_flush:
 *
 * After curses has drawn the frame: the placements on screen.
 */
void
lattice_tui_images_flush(
	LatticeTuiBackend *self
){
	guint i;

	if (self->gfx == TUI_GFX_NONE || self->images->len == 0)
		return;
	for (i = 0; i < self->images->len; i++)
	{
		TuiImage *image = g_ptr_array_index(self->images, i);

		if (self->gfx == TUI_GFX_KITTY)
			kitty_draw(self, image);
		else
			sixel_draw(self, image);
	}
	fflush(stdout);
	self->images_shown = TRUE;
}
