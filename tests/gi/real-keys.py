# real-keys.py - type real keys into the GTK frontend (make gui-smoke)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/gi/real-keys.py KEYS -- COMMAND [ARGS...]
#
# Run inside tools/lattice-headless.sh (never the real display): starts
# COMMAND, waits for its window, then types KEYS (space-separated: a
# character, or Escape, Return, space) through the headless mutter's
# org.gnome.Mutter.RemoteDesktop API, a press and a release each, a
# quarter second apart, the way a keyboard does.  These keys go through
# GTK's own event controllers (capture, the focused widget, bubble), which
# the smoke test's LATTICE_GUI_SMOKE_KEYS (fed straight to the keymap)
# does not: Escape leaving a thread's composer was broken there and only
# real keys showed it.  The session is tied to this process's bus
# connection, so one connection is kept for all of them.  Exits with
# COMMAND's status.

import os
import subprocess
import sys
import time

import gi

gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib  # noqa: E402

NAMED: dict[str, int] = {'Escape': 0xff1b, 'Return': 0xff0d, 'space': 0x20}
DEST: str = 'org.gnome.Mutter.RemoteDesktop'


def keysym(name: str) -> int:
    if name in NAMED:
        return NAMED[name]
    if len(name) != 1:
        raise ValueError(f'real-keys: no keysym for {name!r}')
    return ord(name)


def main() -> int:
    # real input goes to whatever session bus this is: only the private
    # headless one (tools/lattice-headless.sh), never the developer's display
    if os.environ.get('LATTICE_HEADLESS') != '1':
        print('real-keys.py: only under tools/lattice-headless.sh', file=sys.stderr)
        return 2
    if len(sys.argv) < 4 or sys.argv[2] != '--':
        print('usage: real-keys.py KEYS -- COMMAND [ARGS...]', file=sys.stderr)
        return 2
    keys: list[str] = sys.argv[1].split()
    proc: subprocess.Popen = subprocess.Popen(sys.argv[3:])
    # the window: up and focused (a key before that is lost)
    time.sleep(4.0)
    bus: Gio.DBusConnection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    path: str = bus.call_sync(DEST, '/org/gnome/Mutter/RemoteDesktop', DEST, 'CreateSession', None,
                              GLib.VariantType('(o)'), Gio.DBusCallFlags.NONE, -1, None).unpack()[0]
    bus.call_sync(DEST, path, DEST + '.Session', 'Start', None, None, Gio.DBusCallFlags.NONE, -1, None)
    for key in keys:
        code: int = keysym(key)
        for down in (True, False):
            bus.call_sync(DEST, path, DEST + '.Session', 'NotifyKeyboardKeysym',
                          GLib.Variant('(ub)', (code, down)), None, Gio.DBusCallFlags.NONE, -1, None)
        time.sleep(0.25)
    return proc.wait()


if __name__ == '__main__':
    sys.exit(main())
