/* lattice-media-scrub.c - films and pictures without where they were taken
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a camera writes beside the picture and the sound (the place, the
 * time, its own name and number) is taken out of a file before it is sent
 * (`media.strip_metadata`).  JPEG, PNG and WebP are written anew without it
 * (lattice-media.c).  The files here say in many places at which byte their
 * pictures are, so nothing may move: metadata is overwritten where it is,
 * with the format's own kind of empty space, and the length stays.
 *
 *   MP4, MOV, 3GP, M4A    every box that playing does not need becomes a
 *   AVIF, HEIC, JXL, JP2  "free" box; times become 0; tracks that are
 *                         neither picture nor sound (the GPS log of an
 *                         action camera, a phone's timed metadata) go with
 *                         their samples; in a picture, its Exif and XMP
 *   Matroska, WebM        tags, attachments, title and date become Void
 *   AVI                   INFO and the camera's own chunks become JUNK
 *   TIFF                  the metadata entries leave the directories, and
 *                         what they pointed to is overwritten
 *
 * What is kept is listed, not what is removed: a box nobody here has heard
 * of goes.  A file of these kinds that cannot be read is refused, as are
 * the kinds that hide the place where it cannot be found (AVCHD, in the
 * video itself; camera raw files, in the maker's own tables).  The caller
 * must not send the original instead.
 */

#include "lattice.h"
#include "media/lattice-media-private.h"

#include <string.h>

/* boxes in boxes, directories in directories */
#define MAX_DEPTH (8)

typedef struct
{
	guint8   *d;
	gsize     len;
	gboolean  changed;
	/* ISO media */
	gboolean  fragments;      /* it has "moof" boxes */
	gboolean  dropped_track;
	gsize     moov;           /* the movie box being read: its samples lie */
	gsize     moov_end;       /* outside of it */
	/* TIFF */
	gboolean  big_endian;
	GHashTable *seen;         /* directories read, by offset */
} Scrub;

/* ── bytes ───────────────────────────────────────────────────────────── */

/* @n bytes (at most 8), the most significant first */
static guint64
be(
	const guint8 *p,
	guint         n
){
	guint64 v = 0;

	while (n-- > 0)
		v = (v << 8) | *p++;
	return v;
}

static gboolean
fits(
	Scrub   *s,
	guint64  pos,
	guint64  n
){
	return pos <= s->len && n <= s->len - pos;
}

/* Overwrites @n bytes with zeros; the caller has checked that they exist. */
static void
wipe(
	Scrub *s,
	gsize  pos,
	gsize  n
){
	gsize i;

	for (i = 0; i < n; i++)
		if (s->d[pos + i] != 0)
		{
			s->changed = TRUE;
			memset(s->d + pos + i, 0, n - i);
			return;
		}
}

static gboolean
type_in(
	const guint8 *type,
	const gchar  *types    /* four characters each, a space between */
){
	const gchar *p;

	for (p = types; *p != '\0'; p += 5)
	{
		if (memcmp(type, p, 4) == 0)
			return TRUE;
		if (p[4] == '\0')
			break;
	}
	return FALSE;
}

/* ── ISO media files (MP4, QuickTime, HEIF, AVIF, JPEG XL, JPEG 2000) ── */

typedef struct
{
	gsize         start;
	gsize         body;    /* after the header */
	gsize         end;
	const guint8 *type;
} Box;

/* The box at @pos, which must end by @end.  One of size 0 reaches to there. */
static gboolean
box_read(
	Scrub *s,
	gsize  pos,
	gsize  end,
	Box   *box
){
	guint64 size;
	gsize header = 8;

	if (end - pos < 8)
		return FALSE;
	size = be(s->d + pos, 4);
	if (size == 1)
	{
		if (end - pos < 16)
			return FALSE;
		header = 16;
		size = be(s->d + pos + 8, 8);
	}
	else if (size == 0)
		size = end - pos;
	if (size < header || size > end - pos)
		return FALSE;
	box->start = pos;
	box->body = pos + header;
	box->end = pos + (gsize)size;
	box->type = s->d + pos + 4;
	return TRUE;
}

/* The next box of @pos..@end into @box, TRUE while there is one.  A few
 * bytes after the last are no box: QuickTime ends some lists with zeros. */
static gboolean
box_next(
	Scrub    *s,
	gsize    *pos,
	gsize     end,
	Box      *box,
	gboolean *ok
){
	if (*pos >= end)
		return FALSE;
	if (end - *pos < 8)
	{
		wipe(s, *pos, end - *pos);
		*pos = end;
		return FALSE;
	}
	if (!box_read(s, *pos, end, box))
	{
		*ok = FALSE;
		return FALSE;
	}
	*pos = box->end;
	return TRUE;
}

static gboolean
box_find(
	Scrub       *s,
	gsize        pos,
	gsize        end,
	const gchar *type,
	Box         *box
){
	while (pos < end && end - pos >= 8 && box_read(s, pos, end, box))
	{
		if (memcmp(box->type, type, 4) == 0)
			return TRUE;
		pos = box->end;
	}
	return FALSE;
}

/* Nothing but its place is left of @box. */
static void
box_blank(
	Scrub     *s,
	const Box *box
){
	if (memcmp(box->type, "free", 4) != 0)
	{
		memcpy(s->d + box->start + 4, "free", 4);
		s->changed = TRUE;
	}
	wipe(s, box->body, box->end - box->body);
}

/* When it was made and last changed, in "mvhd", "tkhd" and "mdhd". */
static gboolean
wipe_times(
	Scrub     *s,
	const Box *box
){
	gsize n;

	if (box->end - box->body < 4)
		return FALSE;
	n = s->d[box->body] == 1 ? 16 : 8;
	if (box->end - box->body < 4 + n)
		return FALSE;
	wipe(s, box->body + 4, n);
	return TRUE;
}

/* A list of @width-byte numbers behind a full box's version, flags and
 * @skip more bytes: its count, checked against the box. */
static gboolean
table_read(
	Scrub     *s,
	const Box *box,
	gsize      skip,
	gsize      width,
	guint32   *count
){
	gsize room = box->end - box->body;

	if (room < 8 + skip)
		return FALSE;
	*count = (guint32)be(s->d + box->body + 4 + skip, 4);
	return (guint64)*count * width <= room - 8 - skip;
}

/* Overwrites every sample of the track whose sample table is @stbl. */
static gboolean
wipe_samples(
	Scrub     *s,
	const Box *stbl
){
	Box sizes;
	Box chunks;
	Box runs;
	gboolean wide;
	gboolean compact = FALSE;
	guint32 n_chunks;
	guint32 n_runs;
	guint32 n_samples = 0;
	guint32 fixed = 0;
	guint field = 32;
	guint32 run = 0;
	guint32 i;
	guint64 sample = 0;

	/* without places there is nothing to find: no samples, or fragments */
	wide = box_find(s, stbl->body, stbl->end, "co64", &chunks);
	if (!wide && !box_find(s, stbl->body, stbl->end, "stco", &chunks))
		return FALSE;
	if (!table_read(s, &chunks, 0, wide ? 8 : 4, &n_chunks))
		return FALSE;
	if (n_chunks == 0)
		return TRUE;
	if (!box_find(s, stbl->body, stbl->end, "stsc", &runs) || !table_read(s, &runs, 0, 12, &n_runs) || n_runs == 0)
		return FALSE;
	if (box_find(s, stbl->body, stbl->end, "stsz", &sizes))
	{
		if (!table_read(s, &sizes, 4, 0, &n_samples))
			return FALSE;
		fixed = (guint32)be(s->d + sizes.body + 4, 4);
	}
	else if (box_find(s, stbl->body, stbl->end, "stz2", &sizes))
	{
		compact = TRUE;
		if (!table_read(s, &sizes, 4, 0, &n_samples))
			return FALSE;
		field = s->d[sizes.body + 7];
		if (field != 4 && field != 8 && field != 16)
			return FALSE;
	}
	else
		return FALSE;
	if ((compact || fixed == 0) && ((guint64)n_samples * field + 7) / 8 > sizes.end - sizes.body - 12)
		return FALSE;

	for (i = 0; i < n_chunks; i++)
	{
		const guint8 *entry = s->d + chunks.body + 8 + (gsize)i * (wide ? 8 : 4);
		guint64 place = be(entry, wide ? 8 : 4);
		guint64 bytes = 0;
		guint32 per_chunk;
		guint32 k;

		/* "from this chunk on, so many samples each" */
		while (run + 1 < n_runs && be(s->d + runs.body + 8 + (gsize)(run + 1) * 12, 4) <= (guint64)i + 1)
			run++;
		per_chunk = (guint32)be(s->d + runs.body + 8 + (gsize)run * 12 + 4, 4);
		if (per_chunk > n_samples - sample)
			per_chunk = (guint32)(n_samples - sample);
		if (fixed != 0)
			bytes = (guint64)fixed * per_chunk;
		else
			for (k = 0; k < per_chunk; k++)
			{
				const guint8 *table = s->d + sizes.body + 12;
				gsize at = (gsize)(sample + k);

				if (field == 4)
					bytes += (at % 2 == 0) ? table[at / 2] >> 4 : table[at / 2] & 0x0F;
				else
					bytes += be(table + at * (field / 8), field / 8);
			}
		sample += per_chunk;
		/* never the tables that are still being read */
		if (!fits(s, place, bytes) || (place < s->moov_end && place + bytes > s->moov))
			return FALSE;
		wipe(s, (gsize)place, (gsize)bytes);
	}
	return TRUE;
}

static gboolean
scrub_mdia(
	Scrub     *s,
	const Box *mdia
){
	Box box;
	gsize pos = mdia->body;
	gboolean ok = TRUE;

	while (box_next(s, &pos, mdia->end, &box, &ok))
	{
		if (memcmp(box.type, "mdhd", 4) == 0)
		{
			if (!wipe_times(s, &box))
				return FALSE;
		}
		else if (!type_in(box.type, "hdlr minf elng"))
			box_blank(s, &box);
	}
	return ok;
}

static gboolean
scrub_trak(
	Scrub     *s,
	const Box *trak
){
	/* the one box of a maker's own that players need: 360 degree video */
	static const guint8 spherical[16] = { 0xFF, 0xCC, 0x82, 0x63, 0xF8, 0x55, 0x4A, 0x93,
	                                      0x88, 0x14, 0x58, 0x7A, 0x02, 0x52, 0x1F, 0xDD };
	Box mdia;
	Box hdlr;
	Box box;
	gsize pos;
	gboolean ok = TRUE;

	if (!box_find(s, trak->body, trak->end, "mdia", &mdia) ||
	    !box_find(s, mdia.body, mdia.end, "hdlr", &hdlr) || hdlr.end - hdlr.body < 12)
		return FALSE;
	/* pictures and sound stay (and what makes a picture see-through) */
	if (!type_in(s->d + hdlr.body + 8, "vide soun auxv pict"))
	{
		Box minf;
		Box stbl;

		if (!box_find(s, mdia.body, mdia.end, "minf", &minf) ||
		    !box_find(s, minf.body, minf.end, "stbl", &stbl) || !wipe_samples(s, &stbl))
			return FALSE;
		box_blank(s, trak);
		s->dropped_track = TRUE;
		return TRUE;
	}
	pos = trak->body;
	while (box_next(s, &pos, trak->end, &box, &ok))
	{
		if (memcmp(box.type, "tkhd", 4) == 0)
		{
			if (!wipe_times(s, &box))
				return FALSE;
		}
		else if (memcmp(box.type, "mdia", 4) == 0)
		{
			if (!scrub_mdia(s, &box))
				return FALSE;
		}
		else if (memcmp(box.type, "tref", 4) == 0)
		{
			Box ref;
			gsize at = box.body;

			/* names of tracks that may have gone */
			while (box_next(s, &at, box.end, &ref, &ok))
				if (!type_in(ref.type, "auxl vdep dpnd ipir sync"))
					box_blank(s, &ref);
			if (!ok)
				return FALSE;
		}
		else if (memcmp(box.type, "uuid", 4) == 0 && box.end - box.body >= 16 &&
		         memcmp(s->d + box.body, spherical, 16) == 0)
			continue;
		else if (!type_in(box.type, "edts tapt clip matt load"))
			box_blank(s, &box);
	}
	return ok;
}

static gboolean
scrub_moov(
	Scrub     *s,
	const Box *moov
){
	Box box;
	gsize pos = moov->body;
	gboolean ok = TRUE;

	s->moov = moov->start;
	s->moov_end = moov->end;
	while (box_next(s, &pos, moov->end, &box, &ok))
	{
		/* a compressed one could hold anything */
		if (memcmp(box.type, "cmov", 4) == 0)
			return FALSE;
		if (memcmp(box.type, "mvhd", 4) == 0)
		{
			if (!wipe_times(s, &box))
				return FALSE;
		}
		else if (memcmp(box.type, "trak", 4) == 0)
		{
			if (!scrub_trak(s, &box))
				return FALSE;
		}
		else if (!type_in(box.type, "mvex iods clip ctab pssh"))
			box_blank(s, &box);
	}
	return ok;
}

static gboolean
scrub_moof(
	Scrub     *s,
	const Box *moof
){
	Box box;
	gsize pos = moof->body;
	gboolean ok = TRUE;

	s->fragments = TRUE;
	while (box_next(s, &pos, moof->end, &box, &ok))
		if (!type_in(box.type, "mfhd traf pssh"))
			box_blank(s, &box);
	return ok;
}

/* An item of a picture that is metadata: overwritten, but an Exif block
 * stays one, an empty one, as some decoders refuse a picture with a broken
 * one. */
static gboolean
wipe_item(
	Scrub    *s,
	guint64   place,
	guint64   n,
	gboolean  exif
){
	static const guint8 nothing[18] = { 0, 0, 0, 0, 'I', 'I', '*', 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	if (!fits(s, place, n))
		return FALSE;
	if (exif && n >= sizeof(nothing))
	{
		if (memcmp(s->d + place, nothing, sizeof(nothing)) != 0)
		{
			memcpy(s->d + place, nothing, sizeof(nothing));
			s->changed = TRUE;
		}
		place += sizeof(nothing);
		n -= sizeof(nothing);
	}
	wipe(s, (gsize)place, (gsize)n);
	return TRUE;
}

/* The items of a HEIF or AVIF picture: @items are those that go, id to
 * whether it is Exif; "iloc" says where they are. */
static gboolean
wipe_items(
	Scrub      *s,
	const Box  *meta,
	GHashTable *items
){
	Box iloc;
	Box idat;
	gboolean has_idat;
	gsize p;
	guint version;
	guint w_offset;
	guint w_length;
	guint w_base;
	guint w_index;
	guint w_id;
	guint64 n_items;
	guint64 i;

#define NEED(n) G_STMT_START { if (iloc.end - p < (gsize)(n)) return FALSE; } G_STMT_END
	if (!box_find(s, meta->body + 4, meta->end, "iloc", &iloc))
		return FALSE;
	has_idat = box_find(s, meta->body + 4, meta->end, "idat", &idat);
	p = iloc.body;
	NEED(6);
	version = s->d[p];
	if (version > 2)
		return FALSE;
	w_offset = s->d[p + 4] >> 4;
	w_length = s->d[p + 4] & 0x0F;
	w_base = s->d[p + 5] >> 4;
	w_index = version > 0 ? s->d[p + 5] & 0x0F : 0;
	if (w_offset > 8 || w_length > 8 || w_base > 8 || w_index > 8)
		return FALSE;
	p += 6;
	w_id = version == 2 ? 4 : 2;
	NEED(w_id);
	n_items = be(s->d + p, w_id);
	p += w_id;
	for (i = 0; i < n_items; i++)
	{
		gpointer exif = NULL;
		gboolean goes;
		guint method = 0;
		guint64 base;
		guint n_extents;
		guint k;

		NEED(w_id + (version > 0 ? 2 : 0) + 2 + w_base + 2);
		goes = g_hash_table_lookup_extended(items, GUINT_TO_POINTER((guint)be(s->d + p, w_id)), NULL, &exif);
		p += w_id;
		if (version > 0)
		{
			method = s->d[p + 1] & 0x0F;
			p += 2;
		}
		p += 2;
		base = be(s->d + p, w_base);
		p += w_base;
		n_extents = (guint)be(s->d + p, 2);
		p += 2;
		for (k = 0; k < n_extents; k++)
		{
			guint64 place;
			guint64 n;

			NEED(w_index + w_offset + w_length);
			p += w_index;
			place = be(s->d + p, w_offset);
			p += w_offset;
			n = be(s->d + p, w_length);
			p += w_length;
			if (!goes)
				continue;
			if (place > G_MAXUINT64 - base)
				return FALSE;
			place += base;
			/* in the file, or in the box beside this one; an unknown
			 * length means "all of it" */
			if (n == 0 || method > 1)
				return FALSE;
			if (method == 1)
			{
				if (!has_idat || place > idat.end - idat.body || n > idat.end - idat.body - place)
					return FALSE;
				place += idat.body;
			}
			else if (place < meta->end && fits(s, place, n) && place + n > meta->start)
				return FALSE;
			if (!wipe_item(s, place, n, k == 0 && n_extents == 1 && GPOINTER_TO_UINT(exif) != 0))
				return FALSE;
		}
	}
	return TRUE;
#undef NEED
}

/* The "meta" box beside a movie holds tags; that of a picture is what the
 * picture is made of, and names its metadata as items. */
static gboolean
scrub_meta(
	Scrub     *s,
	const Box *meta
){
	g_autoptr(GHashTable) items = g_hash_table_new(NULL, NULL);
	Box hdlr;
	Box iinf;
	Box infe;
	gsize pos;
	gboolean ok = TRUE;

	if (meta->end - meta->body < 4)
		return FALSE;
	if (!box_find(s, meta->body + 4, meta->end, "hdlr", &hdlr) || hdlr.end - hdlr.body < 12 ||
	    memcmp(s->d + hdlr.body + 8, "pict", 4) != 0)
	{
		box_blank(s, meta);
		return TRUE;
	}
	/* whole boxes only, or the search below could miss one */
	pos = meta->body + 4;
	while (box_next(s, &pos, meta->end, &infe, &ok))
		if (type_in(infe.type, "udta uuid xml  bxml"))
			box_blank(s, &infe);
	if (!ok)
		return FALSE;
	if (!box_find(s, meta->body + 4, meta->end, "iinf", &iinf))
		return TRUE;
	if (iinf.end - iinf.body < 8)
		return FALSE;
	pos = iinf.body + (s->d[iinf.body] == 0 ? 6 : 8);
	while (box_next(s, &pos, iinf.end, &infe, &ok))
	{
		const guint8 *p = s->d + infe.body;
		gsize room = infe.end - infe.body;
		guint w_id;

		if (memcmp(infe.type, "infe", 4) != 0)
			continue;
		/* older ones do not say what an item is */
		if (room < 4 || (p[0] != 2 && p[0] != 3))
			return FALSE;
		w_id = p[0] == 3 ? 4 : 2;
		if (room < 4 + w_id + 2 + 4)
			return FALSE;
		if (type_in(p + 4 + w_id + 2, "Exif mime uri "))
			g_hash_table_insert(items, GUINT_TO_POINTER((guint)be(p + 4, w_id)),
			                    GUINT_TO_POINTER(memcmp(p + 4 + w_id + 2, "Exif", 4) == 0 ? 1 : 0));
	}
	if (!ok)
		return FALSE;
	return g_hash_table_size(items) == 0 || wipe_items(s, meta, items);
}

static gboolean
scrub_iso(
	Scrub *s
){
	Box box;
	gsize pos = 0;
	gboolean ok = TRUE;

	while (box_next(s, &pos, s->len, &box, &ok))
	{
		if (memcmp(box.type, "moov", 4) == 0)
		{
			if (!scrub_moov(s, &box))
				return FALSE;
		}
		else if (memcmp(box.type, "moof", 4) == 0)
		{
			if (!scrub_moof(s, &box))
				return FALSE;
		}
		else if (memcmp(box.type, "meta", 4) == 0)
		{
			if (!scrub_meta(s, &box))
				return FALSE;
		}
		/* what is needed: of a film, of a JPEG XL and of a JPEG 2000.
		 * Not "jbrd", what is missing to make the JPEG again that a JPEG XL
		 * was made from: its comments and IPTC are in there, packed */
		else if (!type_in(box.type, "ftyp styp mdat mfra sidx ssix pdin wide") &&
		         !type_in(box.type, "JXL  jxlc jxlp jxli jxll jP   jp2h jp2c"))
			box_blank(s, &box);
	}
	/* a dropped track's samples in fragments were not looked for */
	return ok && !(s->fragments && s->dropped_track);
}

/* Whether it begins like one: with its type, or, as older QuickTime files
 * do, with another box that has a sensible size. */
static gboolean
is_iso(
	Scrub *s
){
	Box box;

	if (s->len < 12)
		return FALSE;
	if (memcmp(s->d + 4, "ftyp", 4) == 0)
		return TRUE;
	return type_in(s->d + 4, "moov mdat wide free skip pnot JXL  jP  ") && box_read(s, 0, s->len, &box);
}

/* ── Matroska and WebM ───────────────────────────────────────────────── */

typedef struct
{
	guint32  id;
	gsize    start;
	gsize    body;
	gsize    end;
	gboolean unknown;   /* the length: it reaches as far as it can */
} Element;

static gboolean
element_read(
	Scrub   *s,
	gsize    pos,
	gsize    end,
	Element *e
){
	guint64 size;
	guint n;

	e->start = pos;
	if (pos >= end)
		return FALSE;
	for (n = 1; n <= 4 && (s->d[pos] & (0x80 >> (n - 1))) == 0; n++)
		;
	if (n > 4 || end - pos < n + 1)
		return FALSE;
	e->id = (guint32)be(s->d + pos, n);
	pos += n;
	for (n = 1; n <= 8 && (s->d[pos] & (0x80 >> (n - 1))) == 0; n++)
		;
	if (n > 8 || end - pos < n)
		return FALSE;
	size = be(s->d + pos, n) & ((G_GUINT64_CONSTANT(1) << (7 * n)) - 1);
	e->unknown = size == (G_GUINT64_CONSTANT(1) << (7 * n)) - 1;
	e->body = pos + n;
	if (e->unknown)
		e->end = end;
	/* a recording that was cut off ends in the middle of a cluster */
	else if (size > end - e->body)
	{
		if (e->id != 0x1F43B675 && e->id != 0x18538067)
			return FALSE;
		e->end = end;
	}
	else
		e->end = e->body + (gsize)size;
	return TRUE;
}

/* A Void element of the same length. */
static void
element_blank(
	Scrub         *s,
	const Element *e
){
	gsize total = e->end - e->start;
	guint i;

	s->changed = TRUE;
	memset(s->d + e->start, 0, total);
	s->d[e->start] = 0xEC;
	if (total - 2 <= 126)
		s->d[e->start + 1] = (guint8)(0x80 | (total - 2));
	else
	{
		s->d[e->start + 1] = 0x01;
		for (i = 0; i < 7; i++)
			s->d[e->start + 2 + i] = (guint8)((guint64)(total - 9) >> (8 * (6 - i)));
	}
}

/* what a segment is made of */
static gboolean
is_level_one(
	guint32 id
){
	return id == 0x114D9B74 || id == 0x1549A966 || id == 0x1654AE6B || id == 0x1043A770 || id == 0x1F43B675 ||
	       id == 0x1C53BB6B || id == 0x1941A469 || id == 0x1254C367;
}

static gboolean
scrub_matroska(
	Scrub *s
){
	Element e;
	gsize pos = 0;

	while (pos < s->len)
	{
		if (!element_read(s, pos, s->len, &e))
			return FALSE;
		/* the segment is entered, the header before it passed over */
		if (e.id == 0x18538067)
		{
			pos = e.body;
			continue;
		}
		/* tags and attachments; checksums that no longer fit */
		if ((e.id == 0x1254C367 || e.id == 0x1941A469 || e.id == 0xBF) && !e.unknown)
			element_blank(s, &e);
		else if (e.id == 0x1549A966 && !e.unknown)
		{
			Element info;
			gsize at = e.body;

			while (at < e.end)
			{
				if (!element_read(s, at, e.end, &info) || info.unknown)
					return FALSE;
				/* date, title, the names of files, the checksum */
				if (info.id == 0x4461 || info.id == 0x7BA9 || info.id == 0x73A4 || info.id == 0x3C83AB ||
				    info.id == 0x3E83BB || info.id == 0xBF)
					element_blank(s, &info);
				at = info.end;
			}
		}
		else if (e.unknown)
		{
			Element child;
			gsize at = e.body;

			/* a live recording's cluster: it ends where the next
			 * part of the segment begins */
			if (e.id != 0x1F43B675)
				return FALSE;
			while (at < s->len)
			{
				if (!element_read(s, at, s->len, &child))
				{
					/* cut off */
					at = s->len;
					break;
				}
				if (is_level_one(child.id) || child.id == 0x18538067)
					break;
				at = child.end;
			}
			e.end = at;
		}
		pos = e.end;
	}
	return TRUE;
}

/* ── AVI ─────────────────────────────────────────────────────────────── */

/* The chunks of @pos..@end; of those not in @keep only the place is left. */
static gboolean
scrub_riff(
	Scrub       *s,
	gsize        pos,
	gsize        end,
	const gchar *keep,
	guint        depth
){
	while (pos < end && end - pos >= 8)
	{
		guint8 *type = s->d + pos;
		guint64 size = (guint64)type[4] | ((guint64)type[5] << 8) | ((guint64)type[6] << 16) |
		               ((guint64)type[7] << 24);
		gsize body = pos + 8;
		gboolean list = memcmp(type, "LIST", 4) == 0;

		/* the pictures of a recording that was cut off */
		if (size > end - body)
		{
			if (!list || end - body < 4 || memcmp(type + 8, "movi", 4) != 0)
				return FALSE;
			size = end - body;
		}
		if (list && size >= 4 && type_in(type + 8, "hdrl strl") && depth < MAX_DEPTH)
		{
			if (!scrub_riff(s, body + 4, body + (gsize)size, "avih strh strf strn indx vprp", depth + 1))
				return FALSE;
		}
		else if (!(list && size >= 4 && type_in(type + 8, "movi odml")) && !type_in(type, keep))
		{
			if (memcmp(type, "JUNK", 4) != 0)
			{
				memcpy(type, "JUNK", 4);
				s->changed = TRUE;
			}
			wipe(s, body, (gsize)size);
		}
		pos = body + (gsize)size;
		if (size % 2 == 1 && pos < end)
			pos++;
	}
	if (pos < end)
		wipe(s, pos, end - pos);
	return TRUE;
}

static gboolean
scrub_avi(
	Scrub *s
){
	gsize pos = 0;

	/* long ones go on in further RIFF lists */
	while (s->len - pos >= 12 && memcmp(s->d + pos, "RIFF", 4) == 0)
	{
		const guint8 *p = s->d + pos + 4;
		guint64 size = (guint64)p[0] | ((guint64)p[1] << 8) | ((guint64)p[2] << 16) | ((guint64)p[3] << 24);
		gsize end = (size < 4 || size > s->len - pos - 8) ? s->len : pos + 8 + (gsize)size;

		if (!scrub_riff(s, pos + 12, end, "idx1", 0))
			return FALSE;
		pos = end + ((end - pos) % 2 == 1 && end < s->len ? 1 : 0);
	}
	wipe(s, pos, s->len - pos);
	return TRUE;
}

/* ── TIFF ────────────────────────────────────────────────────────────── */

static guint32
tiff_get(
	Scrub *s,
	gsize  pos,
	guint  n
){
	const guint8 *p = s->d + pos;
	guint32 v = 0;
	guint i;

	for (i = 0; i < n; i++)
		v |= (guint32)p[i] << (8 * (s->big_endian ? n - 1 - i : i));
	return v;
}

static void
tiff_put(
	Scrub   *s,
	gsize    pos,
	guint    n,
	guint32  v
){
	guint i;

	for (i = 0; i < n; i++)
		s->d[pos + i] = (guint8)(v >> (8 * (s->big_endian ? n - 1 - i : i)));
}

/* Where the value of the entry at @entry is and how long; FALSE when the
 * file says something impossible. */
static gboolean
tiff_value(
	Scrub   *s,
	gsize    entry,
	guint64 *place,
	guint64 *n
){
	static const guint8 widths[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8, 4 };
	guint32 type = tiff_get(s, entry + 2, 2);

	/* 129 is Exif 3.0's UTF-8 */
	if (type == 0 || (type >= G_N_ELEMENTS(widths) && type != 129))
		return FALSE;
	*n = (guint64)tiff_get(s, entry + 4, 4) * (type == 129 ? 1 : widths[type]);
	*place = *n <= 4 ? entry + 8 : tiff_get(s, entry + 8, 4);
	return fits(s, *place, *n);
}

static gboolean
tiff_dir(
	Scrub   *s,
	guint32  offset,
	guint   *count
){
	if (offset < 8 || !fits(s, offset, 2))
		return FALSE;
	*count = tiff_get(s, offset, 2);
	return fits(s, (guint64)offset + 2, (guint64)*count * 12 + 4);
}

/* A directory that is metadata as a whole (Exif, GPS), with its values. */
static gboolean
tiff_wipe_dir(
	Scrub   *s,
	guint32  offset,
	guint    depth
){
	guint count;
	guint i;

	if (depth > MAX_DEPTH || !tiff_dir(s, offset, &count))
		return FALSE;
	for (i = 0; i < count; i++)
	{
		gsize entry = (gsize)offset + 2 + (gsize)i * 12;
		guint32 tag = tiff_get(s, entry, 2);
		guint64 place;
		guint64 n;

		if (!tiff_value(s, entry, &place, &n))
			return FALSE;
		if ((tag == 34665 || tag == 34853 || tag == 40965) &&
		    !tiff_wipe_dir(s, tiff_get(s, entry + 8, 4), depth + 1))
			return FALSE;
		if (n > 4)
			wipe(s, (gsize)place, (gsize)n);
	}
	wipe(s, offset, 2 + (gsize)count * 12 + 4);
	return TRUE;
}

/* Whether an entry tells of the camera, the person, the time or the place,
 * not of how to draw the picture. */
static gboolean
tiff_tells(
	guint32 tag
){
	static const guint16 tags[] = {
		269, 270, 271, 272, 285, 305, 306, 315, 316,  /* names, camera, program, date, person, computer */
		700, 33432, 33723, 34377, 37724,              /* XMP, copyright, IPTC, Photoshop */
		33550, 33922, 34264, 34735, 34736, 34737,     /* where on the map it is (GeoTIFF) */
		34665, 34853, 37500, 37510,                   /* Exif, GPS, maker's notes, comment */
		40091, 40092, 40093, 40094, 40095             /* Windows: title, comment, author, ... */
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(tags); i++)
		if (tags[i] == tag)
			return TRUE;
	/* Exif tags that some programs write beside the others */
	return tag >= 33434 && tag <= 42240 && tag != 34675 && tag != 34732 && tag != 37439;
}

static gboolean
scrub_dirs(
	Scrub   *s,
	guint32  offset,
	guint    depth
){
	while (offset != 0)
	{
		guint count;
		guint kept = 0;
		guint i;
		gsize table = (gsize)offset + 2;
		guint32 next;

		/* one that is reached twice: the file goes round in circles */
		if (depth > MAX_DEPTH || !tiff_dir(s, offset, &count) ||
		    !g_hash_table_add(s->seen, GUINT_TO_POINTER(offset)))
			return FALSE;
		next = tiff_get(s, table + (gsize)count * 12, 4);
		for (i = 0; i < count; i++)
		{
			gsize entry = table + (gsize)i * 12;
			guint32 tag = tiff_get(s, entry, 2);
			guint64 place;
			guint64 n;
			guint64 k;

			/* a camera's raw file under another name */
			if (tag == 50706)
				return FALSE;
			if (tiff_tells(tag))
			{
				if (!tiff_value(s, entry, &place, &n))
					return FALSE;
				if ((tag == 34665 || tag == 34853) &&
				    !tiff_wipe_dir(s, tiff_get(s, entry + 8, 4), depth + 1))
					return FALSE;
				if (n > 4)
					wipe(s, (gsize)place, (gsize)n);
				s->changed = TRUE;
				continue;
			}
			/* smaller pictures of the same */
			if (tag == 330)
			{
				if (!tiff_value(s, entry, &place, &n) || n % 4 != 0)
					return FALSE;
				for (k = 0; k + 4 <= n; k += 4)
					if (!scrub_dirs(s, tiff_get(s, (gsize)(place + k), 4), depth + 1))
						return FALSE;
			}
			if (kept != i)
				memmove(s->d + table + (gsize)kept * 12, s->d + entry, 12);
			kept++;
		}
		if (kept != count)
		{
			tiff_put(s, offset, 2, kept);
			tiff_put(s, table + (gsize)kept * 12, 4, next);
			wipe(s, table + (gsize)kept * 12 + 4, (gsize)(count - kept) * 12);
		}
		offset = next;
	}
	return TRUE;
}

static gboolean
scrub_tiff(
	Scrub *s
){
	gboolean ok;

	s->big_endian = s->d[0] == 'M';
	s->seen = g_hash_table_new(NULL, NULL);
	ok = scrub_dirs(s, tiff_get(s, 4, 4), 0);
	g_clear_pointer(&s->seen, g_hash_table_unref);
	return ok;
}

/* ── which one ───────────────────────────────────────────────────────── */

static gboolean
has_ending(
	const gchar *filename,
	const gchar *endings    /* "|mp4|mov|" */
){
	const gchar *dot = filename != NULL ? strrchr(filename, '.') : NULL;
	g_autofree gchar *lower = NULL;
	g_autofree gchar *needle = NULL;

	if (dot == NULL || dot[1] == '\0' || strchr(dot, '|') != NULL)
		return FALSE;
	lower = g_ascii_strdown(dot + 1, -1);
	needle = g_strconcat("|", lower, "|", NULL);
	return strstr(endings, needle) != NULL;
}

/* A camera's raw file: most are TIFF inside, with the maker's own tables,
 * and pictures with Exif of their own in them. */
static gboolean
is_raw(
	Scrub       *s,
	const gchar *filename
){
	const guint8 *d = s->d;

	if (s->len >= 12 && (memcmp(d, "IIRO", 4) == 0 || memcmp(d, "IIRS", 4) == 0 || memcmp(d, "MMOR", 4) == 0 ||
	                     memcmp(d, "IIU\0", 4) == 0 || memcmp(d, "\0MRM", 4) == 0 || memcmp(d, "FOVb", 4) == 0 ||
	                     memcmp(d, "FUJIFILM", 8) == 0 || memcmp(d + 4, "ftypcrx ", 8) == 0 ||
	                     (memcmp(d, "II*\0", 4) == 0 && memcmp(d + 8, "CR", 2) == 0)))
		return TRUE;
	return has_ending(filename, "|3fr|arw|cr2|cr3|crw|dcr|dng|erf|fff|gpr|iiq|kdc|mef|mos|mrw|nef|nrw|orf|pef|raf|rw2|rwl|"
	                  "sr2|srf|srw|x3f|");
}

/* AVCHD and its like: packets of 188 bytes, in cameras with 4 before each. */
static gboolean
is_transport_stream(
	Scrub *s
){
	guint lead;

	for (lead = 0; lead <= 4; lead += 4)
		if (s->len > lead + 3 * (188 + (gsize)lead) && s->d[lead] == 0x47 &&
		    s->d[lead + 188 + lead] == 0x47 && s->d[lead + 2 * (188 + lead)] == 0x47)
			return TRUE;
	return FALSE;
}

/*
 * lattice_media_scrub_internal:
 * @data: (inout): the file's contents; replaced when something was removed
 * @filename: (nullable): its name, a hint
 * @changed: (out): whether something was removed
 * @error: return location for a #GError
 *
 * Takes the place, the time and the camera out of a film, or of a picture
 * that lattice_media_strip_metadata() does not know.  The length stays, and
 * so do picture and sound, byte for byte.  Other files are left alone.
 * Works on a worker thread: @data can be 100 MiB.
 *
 * Returns: %FALSE with %LATTICE_ERROR_INVALID when it cannot be done: the
 *   file must not be sent then
 */
gboolean
lattice_media_scrub_internal(
	GBytes      **data,
	const gchar  *filename,
	gboolean     *changed,
	GError      **error
){
	Scrub s = { 0 };
	gboolean ok = TRUE;
	const gchar *why = "the file is damaged, or of a kind lattice does not know";

	*changed = FALSE;
	/* not copied when nobody else has it */
	s.d = g_bytes_unref_to_data(g_steal_pointer(data), &s.len);
	if (is_raw(&s, filename))
	{
		ok = FALSE;
		why = "lattice cannot take them out of a camera's raw files";
	}
	else if (is_transport_stream(&s))
	{
		ok = FALSE;
		why = "cameras hide them inside the video of such files (AVCHD, .mts)";
	}
	else if (is_iso(&s))
		ok = scrub_iso(&s);
	else if (s.len >= 8 && be(s.d, 4) == 0x1A45DFA3)
		ok = scrub_matroska(&s);
	else if (s.len >= 12 && memcmp(s.d, "RIFF", 4) == 0 && memcmp(s.d + 8, "AVI ", 4) == 0)
		ok = scrub_avi(&s);
	else if (s.len >= 8 && (memcmp(s.d, "II*\0", 4) == 0 || memcmp(s.d, "MM\0*", 4) == 0))
		ok = scrub_tiff(&s);
	/* called one of these, and is none; and TIFF's big brother */
	else if (has_ending(filename, "|3g2|3gp|avi|avif|avifs|heic|heics|heif|heifs|hif|m4a|m4v|mkv|mov|mp4|qt|tif|tiff|webm|") ||
	         (s.len >= 4 && (memcmp(s.d, "II+\0", 4) == 0 || memcmp(s.d, "MM\0+", 4) == 0)))
		ok = FALSE;
	*data = g_bytes_new_take(s.d, s.len);
	if (!ok)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "the file was not sent, its location and other details cannot be removed: %s", why);
		return FALSE;
	}
	*changed = s.changed;
	return TRUE;
}
