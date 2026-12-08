/* lattice-types.h - forward declarations for liblattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TYPES_H
#define LATTICE_TYPES_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

typedef struct _LatticeApp              LatticeApp;
typedef struct _LatticeConfig           LatticeConfig;
typedef struct _LatticeTheme            LatticeTheme;
typedef struct _LatticeBackend          LatticeBackend;
typedef struct _LatticeBackendRegistry  LatticeBackendRegistry;
typedef struct _LatticePlugin           LatticePlugin;
typedef struct _LatticePluginManager    LatticePluginManager;
typedef struct _LatticeStickerStore     LatticeStickerStore;
typedef struct _LatticeAccount          LatticeAccount;
typedef struct _LatticeAccountManager   LatticeAccountManager;
typedef struct _LatticeNotifier         LatticeNotifier;
typedef struct _LatticeRoom             LatticeRoom;
typedef struct _LatticeSecurityCenter   LatticeSecurityCenter;
typedef struct _LatticeNotificationSettings LatticeNotificationSettings;
typedef struct _LatticeAppLock          LatticeAppLock;
typedef struct _LatticeUrlPreview       LatticeUrlPreview;

G_END_DECLS

#endif /* LATTICE_TYPES_H */
