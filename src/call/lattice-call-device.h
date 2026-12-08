/* lattice-call-device.h - a microphone or camera a call can use
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CALL_DEVICE_H
#define LATTICE_CALL_DEVICE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeCallDeviceKind:
 * @LATTICE_CALL_DEVICE_KIND_MICROPHONE: an audio capture device
 * @LATTICE_CALL_DEVICE_KIND_CAMERA: a video capture device
 *
 * What a #LatticeCallDevice captures.  Values are append-only.
 */
typedef enum
{
	LATTICE_CALL_DEVICE_KIND_MICROPHONE,
	LATTICE_CALL_DEVICE_KIND_CAMERA
} LatticeCallDeviceKind;

GType
lattice_call_device_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CALL_DEVICE_KIND (lattice_call_device_kind_get_type ())

#define LATTICE_TYPE_CALL_DEVICE (lattice_call_device_get_type ())

G_DECLARE_FINAL_TYPE(LatticeCallDevice, lattice_call_device, LATTICE, CALL_DEVICE, GObject)

LatticeCallDevice *
lattice_call_device_new(
	const gchar           *name,
	LatticeCallDeviceKind  kind
);

const gchar *
lattice_call_device_get_name(
	LatticeCallDevice *self
);

LatticeCallDeviceKind
lattice_call_device_get_kind(
	LatticeCallDevice *self
);

gboolean
lattice_call_device_get_selected(
	LatticeCallDevice *self
);

G_END_DECLS

#endif /* LATTICE_CALL_DEVICE_H */
