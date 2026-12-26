/* lattice-external-player.h - handing a video to mpv, Clapper, VLC, ...
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EXTERNAL_PLAYER_H
#define LATTICE_EXTERNAL_PLAYER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

/**
 * LatticeExternalPlayerKind:
 * @LATTICE_EXTERNAL_PLAYER_PATH: a program on $PATH
 * @LATTICE_EXTERNAL_PLAYER_FLATPAK_USER: a Flatpak app installed for the user
 * @LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM: a Flatpak app installed system-wide
 * @LATTICE_EXTERNAL_PLAYER_CUSTOM: media.video.external_command
 *
 * Where a player was found.  New values are only ever appended.
 */
typedef enum
{
	LATTICE_EXTERNAL_PLAYER_PATH,
	LATTICE_EXTERNAL_PLAYER_FLATPAK_USER,
	LATTICE_EXTERNAL_PLAYER_FLATPAK_SYSTEM,
	LATTICE_EXTERNAL_PLAYER_CUSTOM
} LatticeExternalPlayerKind;

GType
lattice_external_player_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_EXTERNAL_PLAYER_KIND (lattice_external_player_kind_get_type ())

#define LATTICE_TYPE_EXTERNAL_PLAYER (lattice_external_player_get_type())
G_DECLARE_FINAL_TYPE(LatticeExternalPlayer, lattice_external_player, LATTICE, EXTERNAL_PLAYER, GObject)

const gchar *
lattice_external_player_get_id(
	LatticeExternalPlayer *self
);

const gchar *
lattice_external_player_get_name(
	LatticeExternalPlayer *self
);

LatticeExternalPlayerKind
lattice_external_player_get_kind(
	LatticeExternalPlayer *self
);

gboolean
lattice_external_player_get_takes_pages(
	LatticeExternalPlayer *self
);

gchar *
lattice_external_player_describe(
	LatticeExternalPlayer *self
);

gchar **
lattice_external_player_build_argv(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	GError                **error
);

gchar **
lattice_external_player_build_argv_at(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
);

gboolean
lattice_external_player_launch(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	GError                **error
);

gboolean
lattice_external_player_launch_at(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
);

gboolean
lattice_external_player_launch_direct(
	LatticeExternalPlayer  *self,
	const gchar            *uri,
	guint                   start,
	GError                **error
);

void
lattice_external_player_launch_async(
	LatticeExternalPlayer *self,
	const gchar           *uri,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_external_player_launch_finish(
	LatticeExternalPlayer  *self,
	GAsyncResult           *result,
	GError                **error
);

void
lattice_external_player_play_bytes_async(
	LatticeExternalPlayer *self,
	GBytes                *bytes,
	const gchar           *filename,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_external_player_play_bytes_finish(
	LatticeExternalPlayer  *self,
	GAsyncResult           *result,
	GError                **error
);

LatticeExternalPlayer *
lattice_external_player_new_custom(
	const gchar  *command,
	GError      **error
);

void
lattice_external_players_detect_async(
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_external_players_detect_finish(
	GAsyncResult  *result,
	GError       **error
);

GListModel *
lattice_external_players_detect_in(
	const gchar *path,
	const gchar *user_exports,
	const gchar *system_exports
);

LatticeExternalPlayer *
lattice_external_players_choose(
	GListModel     *found,
	LatticeConfig  *config,
	GError        **error
);

G_END_DECLS

#endif /* LATTICE_EXTERNAL_PLAYER_H */
