# lattice_push.py - what lattice asks of a push gateway besides passing on
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# For Sygnal (docs/development/ios.org, "Notifications"): in its
# configuration the type of the app is lattice_push.LatticeApnsPushkin, with
# this file's directory in PYTHONPATH.  Two things come with a pusher:
#
# org.lattice.muted_rooms: rooms muted on that device alone, whose messages
# are dropped here.  A homeserver knows mutes of a whole account only.
#
# org.lattice.muted_bridges: bridges muted there, as the beginning ("prefix")
# and the server of the user ids they speak for.  A bridge makes a room when
# somebody writes for the first time, and that room is in no list yet.  The
# bridge's rooms in "except" are not muted.
#
# org.lattice.preview_key: a Curve25519 key of that device.  Who wrote and
# what is encrypted to it, and Apple gets that instead of the text: in the
# scheme of the Matrix key backup, m.megolm_backup.v1.curve25519-aes-sha2.
# These pushers have an app id of their own, ending in ".preview": the
# homeserver sends them whole events, and a gateway without this file, which
# would pass on the text as it is, does not know the app and refuses them.

import base64
import copy
import json

from cryptography.hazmat.primitives import hashes, hmac, padding, serialization
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from sygnal.apnspushkin import ApnsPushkin

MUTED = "org.lattice.muted_rooms"
BRIDGES = "org.lattice.muted_bridges"
PREVIEW_KEY = "org.lattice.preview_key"
SEALED = "org.lattice.sealed"
# Apple takes 4096 bytes in all, and base64 makes a third more of these
MAX_PLAIN = 2300
MAX_NAME = 80
MAX_BODY = 300


def is_muted(n, device):
    muted = (device.data or {}).get(MUTED)
    return isinstance(muted, list) and n.room_id is not None and n.room_id in muted


def is_muted_bridge(n, device):
    bridges = (device.data or {}).get(BRIDGES)
    if not isinstance(bridges, list) or not isinstance(n.sender, str) or n.room_id is None:
        return False
    for bridge in bridges:
        if not isinstance(bridge, dict):
            continue
        prefix, server, heard = (bridge.get(k) for k in ("prefix", "server", "except"))
        # "@x_" at the least: nothing shorter may silence everybody
        if not isinstance(prefix, str) or len(prefix) < 3 or prefix[0] != "@" or not isinstance(server, str):
            continue
        name, _, at = n.sender.partition(":")
        if name.startswith(prefix) and at == server and not (isinstance(heard, list) and n.room_id in heard):
            return True
    return False


def b64(data):
    return base64.b64encode(data).decode().rstrip("=")


def seal(public_key, plain):
    raw = serialization.Encoding.Raw, serialization.PublicFormat.Raw
    their = X25519PublicKey.from_public_bytes(base64.b64decode(public_key + "=" * (-len(public_key) % 4)))
    mine = X25519PrivateKey.generate()
    keys = HKDF(algorithm=hashes.SHA256(), length=80, salt=b"\0" * 32, info=b"").derive(mine.exchange(their))
    pad = padding.PKCS7(128).padder()
    aes = Cipher(algorithms.AES(keys[:32]), modes.CBC(keys[64:])).encryptor()
    ciphertext = aes.update(pad.update(plain) + pad.finalize()) + aes.finalize()
    # over nothing: so is the scheme, as libolm had it
    mac = hmac.HMAC(keys[32:64], hashes.SHA256())
    return {"ciphertext": b64(ciphertext), "mac": b64(mac.finalize()[:8]),
            "ephemeral": b64(mine.public_key().public_bytes(*raw))}


def short(text, length):
    return text[:length] if isinstance(text, str) else None


def what_to_seal(n):
    content = n.content if isinstance(n.content, dict) else {}
    if n.type == "m.room.encrypted":
        content = {k: content.get(k) for k in ("algorithm", "session_id", "ciphertext")}
    else:
        new = content.get("m.new_content")
        content = new if isinstance(new, dict) else content
        kept = {"msgtype": content.get("msgtype"), "body": short(content.get("body"), MAX_BODY)}
        if "org.matrix.msc3245.voice" in content:
            kept["org.matrix.msc3245.voice"] = {}
        content = kept
    event = {"type": n.type, "sender": n.sender, "sender_display_name": short(n.sender_display_name, MAX_NAME),
             "room_name": short(n.room_name or n.room_alias, MAX_NAME), "content": content}
    plain = json.dumps(event, ensure_ascii=False).encode()
    if len(plain) > MAX_PLAIN:
        # too long for Apple: then only who wrote
        del event["content"]
        plain = json.dumps(event, ensure_ascii=False).encode()
    return plain


def with_preview(n, device):
    """What Sygnal is to pass on instead: ids, and the rest encrypted."""
    n, device = copy.copy(n), copy.copy(device)
    key = (device.data or {}).get(PREVIEW_KEY)
    device.data = copy.deepcopy(device.data or {})
    payload = device.data.setdefault("default_payload", {})
    if n.event_id and isinstance(key, str) and isinstance(payload, dict):
        try:
            payload[SEALED] = seal(key, what_to_seal(n))
            payload.setdefault("aps", {})["mutable-content"] = 1
        except ValueError:
            # not a key: "New message" is all it says
            pass
    # only ids go on in the clear, whatever the homeserver sent
    n.room_name = n.room_alias = n.sender_display_name = n.sender = None
    n.content = n.type = n.membership = None
    return n, device


class LatticeApnsPushkin(ApnsPushkin):
    async def dispatch_notification(self, n, device, context):
        # without an event it is only a new unread count
        if n.event_id and (is_muted(n, device) or is_muted_bridge(n, device)):
            return []
        n, device = with_preview(n, device)
        return await super().dispatch_notification(n, device, context)
