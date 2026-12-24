/* lattice-scene.h - how the libregnum frontend looks and moves
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCENE_H
#define LATTICE_SCENE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_SCENE (lattice_scene_get_type ())

G_DECLARE_FINAL_TYPE(LatticeScene, lattice_scene, LATTICE, SCENE, GObject)

/**
 * LATTICE_SCENE_DEFAULT:
 *
 * The scene used when none is named, and the one a scene without `extends`
 * builds on.
 */
#define LATTICE_SCENE_DEFAULT "deep-space"

/* The largest scene file and the largest shader read, in bytes. */
#define LATTICE_SCENE_MAX_SIZE        (64 * 1024)
#define LATTICE_SCENE_MAX_SHADER_SIZE (64 * 1024)

/**
 * LatticeSceneKeyType:
 * @LATTICE_SCENE_KEY_NUMBER: a number between two limits
 * @LATTICE_SCENE_KEY_CHOICE: one word of a list
 * @LATTICE_SCENE_KEY_COLOR: a theme colour's name, or `#rrggbb`
 * @LATTICE_SCENE_KEY_EFFECT: an effect's name, or a `.glsl` file beside
 *   the scene
 *
 * What a scene key holds.
 */
typedef enum
{
	LATTICE_SCENE_KEY_NUMBER,
	LATTICE_SCENE_KEY_CHOICE,
	LATTICE_SCENE_KEY_COLOR,
	LATTICE_SCENE_KEY_EFFECT
} LatticeSceneKeyType;

GType
lattice_scene_key_type_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_SCENE_KEY_TYPE (lattice_scene_key_type_get_type ())

guint
lattice_scene_get_n_keys(void);

const gchar *
lattice_scene_get_key(
	guint                 index,
	LatticeSceneKeyType  *type,
	gdouble              *min,
	gdouble              *max,
	const gchar         **choices,
	const gchar         **description
);

LatticeScene *
lattice_scene_new_from_yaml(
	const gchar   *nick,
	const gchar   *yaml,
	gssize         length,
	LatticeScene  *parent,
	const gchar   *directory,
	GError       **error
);

GListModel *
lattice_scene_list(
	const gchar *user_dir
);

void
lattice_scene_list_async(
	const gchar         *user_dir,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_scene_list_finish(
	GAsyncResult  *result,
	GError       **error
);

LatticeScene *
lattice_scene_find(
	GListModel  *scenes,
	const gchar *nick
);

gchar *
lattice_scene_get_user_dir(void);

const gchar *
lattice_scene_get_builtin_yaml(
	const gchar *nick
);

const gchar *
lattice_scene_get_nick(
	LatticeScene *self
);

const gchar *
lattice_scene_get_label(
	LatticeScene *self
);

gboolean
lattice_scene_is_user_scene(
	LatticeScene *self
);

GStrv
lattice_scene_get_warnings(
	LatticeScene *self
);

gboolean
lattice_scene_is_set(
	LatticeScene *self,
	const gchar  *key
);

gdouble
lattice_scene_get_number(
	LatticeScene *self,
	const gchar  *key
);

const gchar *
lattice_scene_get_text(
	LatticeScene *self,
	const gchar  *key
);

const gchar *
lattice_scene_get_shader(
	LatticeScene *self,
	const gchar  *key
);

gboolean
lattice_scene_get_rgb(
	LatticeScene *self,
	const gchar  *key,
	LatticeTheme *theme,
	guint8       *red,
	guint8       *green,
	guint8       *blue
);

G_END_DECLS

#endif /* LATTICE_SCENE_H */
