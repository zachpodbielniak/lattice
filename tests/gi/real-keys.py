# real-keys.py - type real keys into the GTK frontend (make gui-smoke)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/gi/real-keys.py KEYS -- COMMAND [ARGS...]
#
# Run inside tools/lattice-headless.sh (never the real display): starts
# COMMAND, waits for its window, then types KEYS (space-separated: a
# character, or Escape, Return, space, Down, Up, Tab,
# Shift: the display makes its keyboard at the first key, which can be lost,
# and Shift alone does nothing) through the headless mutter's
# org.gnome.Mutter.RemoteDesktop API, a press and a release each, a
# quarter second apart, the way a keyboard does.  These keys go through
# GTK's own event controllers (capture, the focused widget, bubble), which
# the smoke test's LATTICE_GUI_SMOKE_KEYS (fed straight to the keymap)
# does not: Escape leaving a thread's composer was broken there and only
# real keys showed it.  The session is tied to this process's bus
# connection, so one connection is kept for all of them.  With
# REAL_KEYS_AFTER=TEXT they are typed once COMMAND printed a line with TEXT,
# else after four seconds.  Exits with COMMAND's status.

import os
import subprocess
import sys
import threading
import time

import gi

gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib  # noqa: E402

NAMED: dict[str, int] = {'Escape': 0xff1b, 'Return': 0xff0d, 'space': 0x20,
                         'Down': 0xff54, 'Up': 0xff52, 'Tab': 0xff09, 'Shift': 0xffe1}
DEST: str = 'org.gnome.Mutter.RemoteDesktop'


def keysym(name: str) -> int:
    if name in NAMED:
        return NAMED[name]
    if len(name) != 1:
        raise ValueError(f'real-keys: no keysym for {name!r}')
    return ord(name)


def pass_on(proc: subprocess.Popen, after: str, ready: threading.Event) -> None:
    """Hands the program's output on, and looks for the line to wait for."""
    for line in proc.stdout:
        print(line, end='', flush=True)
        if after in line:
            ready.set()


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
    # the window: up and focused (a key before that is lost).  COMMAND may
    # say so itself: a loaded machine takes longer than any fixed time
    after: str = os.environ.get('REAL_KEYS_AFTER', '')
    proc: subprocess.Popen = subprocess.Popen(sys.argv[3:], stdout=subprocess.PIPE if after else None, text=True,
                                              bufsize=1)
    if after:
        ready: threading.Event = threading.Event()
        reader: threading.Thread = threading.Thread(target=pass_on, args=(proc, after, ready), daemon=True)
        reader.start()
        ready.wait(40.0)
        time.sleep(0.5)
    else:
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
    status: int = proc.wait()
    if after:
        reader.join(5.0)
    return status


if __name__ == '__main__':
    sys.exit(main())
