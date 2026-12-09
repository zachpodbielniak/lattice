/* lattice.h - umbrella header for liblattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * liblattice is the whole Matrix client minus pixels: accounts, sync,
 * view-models, commands, configuration, themes, plugins and stickers.
 * Frontends (the GTK and terminal backends in clients/, or any downstream
 * tool) include only this header.
 */

#ifndef LATTICE_H
#define LATTICE_H

#define LATTICE_INSIDE

#include "core/lattice-types.h"
#include "core/lattice-version.h"
#include "core/lattice-error.h"
#include "util/lattice-file.h"
#include "util/lattice-io.h"
#include "config/lattice-config-schema.h"
#include "config/lattice-config.h"
#include "core/lattice-log.h"
#include "util/lattice-editor.h"
#include "util/lattice-net.h"
#include "util/lattice-desktop.h"
#include "keys/lattice-key.h"
#include "keys/lattice-keymap.h"
#include "keys/lattice-minibuffer.h"
#include "keys/lattice-commands.h"
#include "theme/lattice-theme.h"
#include "backend/lattice-backend.h"
#include "backend/lattice-backend-registry.h"
#include "plugin/lattice-plugin.h"
#include "plugin/lattice-plugin-runtime.h"
#include "plugin/lattice-lua-runtime.h"
#include "plugin/lattice-suet-runtime.h"
#include "plugin/lattice-plugin-manager.h"
#include "sticker/lattice-sticker.h"
#include "sticker/lattice-sticker-pack.h"
#include "sticker/lattice-sticker-store.h"
#include "core/lattice-app.h"
#include "render/lattice-rich-text.h"
#include "render/lattice-render-style.h"
#include "render/lattice-html-sanitizer.h"
#include "render/lattice-markdown.h"
#include "render/lattice-text.h"
#include "render/lattice-blurhash.h"
#include "render/lattice-emoji.h"
#include "render/lattice-location.h"
#include "render/lattice-spell.h"
#include "model/lattice-chat-run.h"
#include "model/lattice-follow.h"
#include "model/lattice-event-data.h"
#include "model/lattice-poll.h"
#include "model/lattice-thread.h"
#include "model/lattice-url-preview.h"
#include "model/lattice-timeline-item.h"
#include "model/lattice-timeline-model.h"
#include "model/lattice-composer-completion.h"
#include "model/lattice-draft-store.h"
#include "model/lattice-room-group.h"
#include "model/lattice-room-list-item.h"
#include "model/lattice-room-list-model.h"
#include "model/lattice-member.h"
#include "model/lattice-chat-controller.h"
#include "model/lattice-demo-source.h"
#include "media/lattice-media.h"
#include "media/lattice-voice.h"
#include "media/lattice-video.h"
#include "media/lattice-external-player.h"
#include "security/lattice-qr.h"
#include "security/lattice-device.h"
#include "security/lattice-verification-session.h"
#include "security/lattice-security-center.h"
#include "security/lattice-app-lock.h"
#include "account/lattice-secret-prompt.h"
#include "account/lattice-notifier.h"
#include "account/lattice-notification-settings.h"
#include "account/lattice-homeserver.h"
#include "account/lattice-room.h"
#include "account/lattice-account.h"
#include "account/lattice-account-manager.h"
#include "account/lattice-account-admin.h"
#include "account/lattice-pushers.h"
#include "account/lattice-account-threads.h"
#include "account/lattice-qr-login.h"
#include "account/lattice-account-emotes.h"
#include "account/lattice-space.h"
#include "account/lattice-room-preview.h"
#include "account/lattice-moderation.h"
#include "export/lattice-export.h"
#include "query/lattice-query-result.h"
#include "query/lattice-query-engine.h"
#include "query/lattice-query-pane.h"
#include "call/lattice-call-device.h"
#include "call/lattice-call-participant.h"
#include "call/lattice-call.h"
#include "call/lattice-screen-cast.h"

#undef LATTICE_INSIDE

#endif /* LATTICE_H */
