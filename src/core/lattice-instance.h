/* lattice-instance.h - one running window per account store
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_INSTANCE_H
#define LATTICE_INSTANCE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LatticeInstanceResult:
 * @LATTICE_INSTANCE_ALONE: no window runs on this store (or there is no
 *   session bus to ask): go on
 * @LATTICE_INSTANCE_SHOWN: one runs, and its window is shown now: leave
 * @LATTICE_INSTANCE_RUNNING: one runs (lattice_instance_check() only):
 *   leave, and say so
 * @LATTICE_INSTANCE_SILENT: one runs but does not answer: leave, and say so
 *
 * What lattice_instance_claim() and lattice_instance_check() found.
 * Append-only.
 */
typedef enum
{
	LATTICE_INSTANCE_ALONE = 0,
	LATTICE_INSTANCE_SHOWN,
	LATTICE_INSTANCE_RUNNING,
	LATTICE_INSTANCE_SILENT
} LatticeInstanceResult;

/* how long a running copy is given to answer, in milliseconds */
#define LATTICE_INSTANCE_TIMEOUT_MS (15000)

#define LATTICE_TYPE_INSTANCE (lattice_instance_get_type ())

G_DECLARE_FINAL_TYPE(LatticeInstance, lattice_instance, LATTICE, INSTANCE, GObject)

LatticeInstance *
lattice_instance_new(
	const gchar *data_dir
);

const gchar *
lattice_instance_get_bus_name(
	LatticeInstance *self
);

void
lattice_instance_set_timeout(
	LatticeInstance *self,
	guint            timeout_ms
);

LatticeInstanceResult
lattice_instance_claim(
	LatticeInstance *self,
	GDBusConnection *bus,
	const gchar     *activation_token
);

LatticeInstanceResult
lattice_instance_check(
	LatticeInstance *self,
	GDBusConnection *bus
);

LatticeInstanceResult
lattice_instance_check_session(
	LatticeInstance *self
);

const gchar *
lattice_instance_result_describe(
	LatticeInstanceResult result
);

void
lattice_instance_release(
	LatticeInstance *self
);

gboolean
lattice_instance_lock(
	LatticeInstance  *self,
	guint             wait_ms,
	GError          **error
);

gboolean
lattice_instance_is_locked(
	LatticeInstance *self
);

gboolean
lattice_instance_is_default_store(
	LatticeInstance *self
);

G_END_DECLS

#endif /* LATTICE_INSTANCE_H */
