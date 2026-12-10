/* lattice-message-format.h - a message's text as plain text, Markdown or org; permalinks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MESSAGE_FORMAT_H
#define LATTICE_MESSAGE_FORMAT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeCopyFormat:
 * @LATTICE_COPY_FORMAT_PLAIN: plain text (the message's body, without a
 *   reply's quoted fallback)
 * @LATTICE_COPY_FORMAT_MARKDOWN: Markdown (CommonMark, with GitHub's
 *   tables and strikethrough)
 * @LATTICE_COPY_FORMAT_ORG: org-mode markup
 *
 * What "Copy text as" puts on the clipboard.  Append-only.
 */
typedef enum
{
	LATTICE_COPY_FORMAT_PLAIN,
	LATTICE_COPY_FORMAT_MARKDOWN,
	LATTICE_COPY_FORMAT_ORG
} LatticeCopyFormat;

GType
lattice_copy_format_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_COPY_FORMAT (lattice_copy_format_get_type ())

gchar *
lattice_html_to_markdown(
	const gchar *html
);

gchar *
lattice_html_to_org(
	const gchar *html
);

gchar *
lattice_message_copy_text(
	const gchar       *body,
	const gchar       *formatted_body,
	LatticeCopyFormat  format
);

gchar *
lattice_permalink_for_event(
	const gchar         *room_id,
	const gchar         *event_id,
	const gchar * const *user_ids
);

gchar *
lattice_permalink_for_room(
	const gchar         *room_id,
	const gchar         *alias,
	const gchar * const *user_ids
);

G_END_DECLS

#endif /* LATTICE_MESSAGE_FORMAT_H */
