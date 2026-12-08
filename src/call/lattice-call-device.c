/* lattice-call-device.c - a microphone or camera a call can use
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One entry of lattice_call_get_microphones() / _get_cameras(): the
 * device's name as the system reports it (cleaned to one bounded line),
 * what it captures, and whether the call uses it.  With CALLS=1 the
 * entry holds the GstDevice it came from (an opaque handle to
 * frontends); listing devices never opens them.
 */

#include "lattice.h"
#include "call/lattice-call-private.h"

static const GEnumValue kind_values[] = {
	{ LATTICE_CALL_DEVICE_KIND_MICROPHONE, "LATTICE_CALL_DEVICE_KIND_MICROPHONE", "microphone" },
	{ LATTICE_CALL_DEVICE_KIND_CAMERA, "LATTICE_CALL_DEVICE_KIND_CAMERA", "camera" },
	{ 0, NULL, NULL }
};

GType
lattice_call_device_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCallDeviceKind"),
		                                              kind_values));
	return id;
}

/**
 * LatticeCallDevice:
 *
 * A capture device offered for calls.
 */
struct _LatticeCallDevice
{
	GObject                parent_instance;

	gchar                 *name;
	LatticeCallDeviceKind  kind;
	gboolean               selected;
	GObject               *handle;   /* the GstDevice (CALLS=1), or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeCallDevice, lattice_call_device, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_NAME,
	PROP_KIND,
	PROP_SELECTED,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_call_device_dispose(
	GObject *object
){
	g_clear_object(&LATTICE_CALL_DEVICE(object)->handle);
	G_OBJECT_CLASS(lattice_call_device_parent_class)->dispose(object);
}

static void
lattice_call_device_finalize(
	GObject *object
){
	g_free(LATTICE_CALL_DEVICE(object)->name);
	G_OBJECT_CLASS(lattice_call_device_parent_class)->finalize(object);
}

static void
lattice_call_device_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeCallDevice *self;

	self = LATTICE_CALL_DEVICE(object);
	switch (prop_id)
	{
	case PROP_NAME:
		g_value_set_string(value, self->name);
		break;
	case PROP_KIND:
		g_value_set_enum(value, self->kind);
		break;
	case PROP_SELECTED:
		g_value_set_boolean(value, self->selected);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_call_device_class_init(
	LatticeCallDeviceClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_call_device_dispose;
	object_class->finalize = lattice_call_device_finalize;
	object_class->get_property = lattice_call_device_get_property;

	/**
	 * LatticeCallDevice:name:
	 *
	 * The device's name, one line of plain text.
	 */
	props[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeCallDevice:kind:
	 *
	 * What the device captures.
	 */
	props[PROP_KIND] = g_param_spec_enum("kind", NULL, NULL, LATTICE_TYPE_CALL_DEVICE_KIND,
	                                     LATTICE_CALL_DEVICE_KIND_MICROPHONE,
	                                     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeCallDevice:selected:
	 *
	 * Whether calls use this device.
	 */
	props[PROP_SELECTED] = g_param_spec_boolean("selected", NULL, NULL, FALSE,
	                                            G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                            G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_call_device_init(
	LatticeCallDevice *self
){
	(void)self;
}

/**
 * lattice_call_device_new:
 * @name: the device's name (untrusted: cleaned to one bounded line)
 * @kind: what it captures
 *
 * A device entry without a system device behind it (the demo's list and
 * tests use these; selecting one only records the choice).
 *
 * Returns: (transfer full): a new #LatticeCallDevice
 */
LatticeCallDevice *
lattice_call_device_new(
	const gchar           *name,
	LatticeCallDeviceKind  kind
){
	LatticeCallDevice *self;

	self = g_object_new(LATTICE_TYPE_CALL_DEVICE, NULL);
	self->name = lattice_call_clean_name_internal(name != NULL ? name : "Unnamed device");
	self->kind = kind;
	return self;
}

/**
 * lattice_call_device_get_name:
 * @self: a #LatticeCallDevice
 *
 * Returns: (transfer none): the device's name
 */
const gchar *
lattice_call_device_get_name(
	LatticeCallDevice *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_DEVICE(self), NULL);
	return self->name;
}

/**
 * lattice_call_device_get_kind:
 * @self: a #LatticeCallDevice
 *
 * Returns: what the device captures
 */
LatticeCallDeviceKind
lattice_call_device_get_kind(
	LatticeCallDevice *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_DEVICE(self), LATTICE_CALL_DEVICE_KIND_MICROPHONE);
	return self->kind;
}

/**
 * lattice_call_device_get_selected:
 * @self: a #LatticeCallDevice
 *
 * Returns: whether calls use this device
 */
gboolean
lattice_call_device_get_selected(
	LatticeCallDevice *self
){
	g_return_val_if_fail(LATTICE_IS_CALL_DEVICE(self), FALSE);
	return self->selected;
}

void
lattice_call_device_set_selected_internal(
	LatticeCallDevice *self,
	gboolean           selected
){
	selected = selected != FALSE;
	if (self->selected == selected)
		return;
	self->selected = selected;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SELECTED]);
}

GObject *
lattice_call_device_get_handle_internal(
	LatticeCallDevice *self
){
	return self->handle;
}

void
lattice_call_device_set_handle_internal(
	LatticeCallDevice *self,
	GObject           *handle
){
	g_set_object(&self->handle, handle);
}
