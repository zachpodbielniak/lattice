# lattice_push.py - a mute that is for one device, at the push gateway
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# For Sygnal (docs/development/ios.org, "Notifications").  A homeserver knows
# mutes of a whole account only, so lattice sends the rooms muted on a device
# with its pusher, and this drops their messages for that device.  In Sygnal's
# configuration the app's type is then lattice_push.LatticeApnsPushkin, with
# this file's directory in PYTHONPATH.

from sygnal.apnspushkin import ApnsPushkin

MUTED = "org.lattice.muted_rooms"


def is_muted(n, device):
    muted = (device.data or {}).get(MUTED)
    return isinstance(muted, list) and n.room_id is not None and n.room_id in muted


class LatticeApnsPushkin(ApnsPushkin):
    async def dispatch_notification(self, n, device, context):
        # without an event it is only a new unread count
        if n.event_id and is_muted(n, device):
            return []
        return await super().dispatch_notification(n, device, context)
