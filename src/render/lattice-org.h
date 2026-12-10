/* lattice-org.h - composer org markup to Matrix formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ORG_H
#define LATTICE_ORG_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_ORG_MAX_DEPTH:
 *
 * How deeply lists and quote blocks nest before the rest of the text
 * is read as plain paragraphs.
 */
#define LATTICE_ORG_MAX_DEPTH (32)

/**
 * LatticeComposerSyntax:
 * @LATTICE_COMPOSER_SYNTAX_MARKDOWN: CommonMark, with GitHub's tables
 *   and `~~strikethrough~~` (lattice_markdown_render())
 * @LATTICE_COMPOSER_SYNTAX_ORG: org-mode markup (lattice_org_render())
 *
 * The markup composer text is read as when formatting is on
 * (`composer.syntax`; per room with /org-on and /org-off).  Append-only.
 */
typedef enum
{
	LATTICE_COMPOSER_SYNTAX_MARKDOWN,
	LATTICE_COMPOSER_SYNTAX_ORG
} LatticeComposerSyntax;

GType
lattice_composer_syntax_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_COMPOSER_SYNTAX (lattice_composer_syntax_get_type ())

LatticeComposerSyntax
lattice_composer_syntax_from_string(
	const gchar *name
);

const gchar *
lattice_composer_syntax_to_string(
	LatticeComposerSyntax syntax
);

gboolean
lattice_org_render(
	const gchar  *org,
	gchar       **body,
	gchar       **formatted_body
);

gboolean
lattice_org_render_mentions(
	const gchar  *org,
	GHashTable   *names,
	gchar       **body,
	gchar       **formatted_body,
	gchar      ***mentions
);

gchar *
lattice_org_to_html(
	const gchar *org
);

G_END_DECLS

#endif /* LATTICE_ORG_H */
