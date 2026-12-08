/* lattice-backend.h - abstract frontend backend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_BACKEND_H
#define LATTICE_BACKEND_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_BACKEND (lattice_backend_get_type ())

G_DECLARE_DERIVABLE_TYPE(LatticeBackend, lattice_backend, LATTICE, BACKEND, GObject)

/**
 * LatticeBackendClass:
 * @parent_class: the parent class
 * @get_name: returns the canonical name ("gtk4", "tui"); required
 * @get_aliases: returns extra names accepted by `--backend` ("gtk");
 *   optional
 * @get_description: one-line description for `--list-backends`; optional
 * @is_available: whether the backend can run here (a display for GTK, a
 *   terminal for the TUI); optional, defaults to %TRUE
 * @run: runs the frontend until it quits and returns the exit status;
 *   required
 * @get_explicit_only: whether the backend runs only when named
 *   (`--backend`, `$LATTICE_BACKEND`, `ui.backend`) and is never the
 *   fallback for a default that cannot run (the web frontend, which opens
 *   a listening port); optional, defaults to %FALSE
 *
 * A frontend.  Backends hold presentation only: every decision (what to
 * show, what an action does) comes from #LatticeApp and the models it
 * exposes, so a new backend is a renderer, not a second client.
 */
struct _LatticeBackendClass
{
	GObjectClass parent_class;

	const gchar *         (*get_name)(LatticeBackend *self);
	const gchar * const * (*get_aliases)(LatticeBackend *self);
	const gchar *         (*get_description)(LatticeBackend *self);
	gboolean              (*is_available)(LatticeBackend *self, GError **error);
	gint                  (*run)(LatticeBackend *self, LatticeApp *app, gint argc, gchar **argv);
	gboolean              (*get_explicit_only)(LatticeBackend *self);

	/*< private >*/
	gpointer padding[7];
};

const gchar *
lattice_backend_get_name(
	LatticeBackend *self
);

const gchar * const *
lattice_backend_get_aliases(
	LatticeBackend *self
);

const gchar *
lattice_backend_get_description(
	LatticeBackend *self
);

gboolean
lattice_backend_matches(
	LatticeBackend *self,
	const gchar    *name
);

gboolean
lattice_backend_is_available(
	LatticeBackend  *self,
	GError         **error
);

gboolean
lattice_backend_get_explicit_only(
	LatticeBackend *self
);

gint
lattice_backend_run(
	LatticeBackend *self,
	LatticeApp     *app,
	gint            argc,
	gchar         **argv
);

G_END_DECLS

#endif /* LATTICE_BACKEND_H */
