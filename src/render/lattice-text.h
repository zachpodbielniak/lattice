/* lattice-text.h - small text helpers every frontend shares
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TEXT_H
#define LATTICE_TEXT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_TEXT_BIG_EMOJI_MAX:
 *
 * The most emoji a message may hold and still be drawn large.
 */
#define LATTICE_TEXT_BIG_EMOJI_MAX (5)

/**
 * LATTICE_TEXT_SENDER_HUES:
 *
 * How many sender name colours lattice_text_sender_hue() chooses from.
 */
#define LATTICE_TEXT_SENDER_HUES (8)

/**
 * LatticeTimeFormat:
 * @LATTICE_TIME_FORMAT_24H: "15:04"
 * @LATTICE_TIME_FORMAT_12H: "3:04 PM"
 *
 * Clock style for timestamps (`ui.time_format`).
 */
typedef enum
{
	LATTICE_TIME_FORMAT_24H,
	LATTICE_TIME_FORMAT_12H
} LatticeTimeFormat;

GType
lattice_time_format_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_TIME_FORMAT (lattice_time_format_get_type ())

LatticeTimeFormat
lattice_time_format_from_string(
	const gchar *value
);

GListModel *
lattice_text_find_links(
	const gchar *text
);

guint
lattice_text_count_emoji(
	const gchar *text
);

gboolean
lattice_text_is_big_emoji(
	const gchar *text
);

gchar *
lattice_text_time_label(
	gint64             timestamp_ms,
	LatticeTimeFormat  format
);

gchar *
lattice_text_day_label(
	gint64 timestamp_ms,
	gint64 now_ms
);

gboolean
lattice_text_same_day(
	gint64 a_ms,
	gint64 b_ms
);

gchar *
lattice_text_format_size(
	guint64 bytes
);

gchar *
lattice_text_typing_summary(
	const gchar * const *names
);

gchar *
lattice_text_activity_label(
	gint64             timestamp_ms,
	gint64             now_ms,
	LatticeTimeFormat  format
);

gchar *
lattice_text_relative_label(
	gint64 timestamp_s,
	gint64 now_s
);

guint
lattice_text_sender_hue(
	const gchar *user_id
);

G_END_DECLS

#endif /* LATTICE_TEXT_H */
