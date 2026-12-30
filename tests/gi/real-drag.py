# real-drag.py - drag and click with a real pointer in the GTK frontend (make gui-smoke)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/gi/real-drag.py STEPS -- COMMAND [ARGS...]
#
# Run inside tools/lattice-headless.sh (never the real display), with a
# window as large as the screen, so its coordinates are the screen's:
# starts COMMAND, waits for its window, then does STEPS (space-separated)
# through the headless mutter's org.gnome.Mutter.RemoteDesktop API, as
# real-keys.py does for keys:
#
#   X,Y:X,Y   press at the first point, move to the second, release
#   X,Y*2     double click at the point
#
# With REAL_DRAG_AFTER=TEXT it begins once COMMAND printed a line with TEXT,
# else after four seconds.  Exits with COMMAND's status.

import os
import subprocess
import sys
import threading
import time

import gi

gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib  # noqa: E402

DEST: str = 'org.gnome.Mutter.RemoteDesktop'
BTN_LEFT: int = 0x110
MOVES: int = 12


class Pointer:
    """One RemoteDesktop session; it ends with this bus connection."""

    def __init__(self) -> None:
        self.bus: Gio.DBusConnection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.path: str = self.bus.call_sync(DEST, '/org/gnome/Mutter/RemoteDesktop', DEST, 'CreateSession', None,
                                            GLib.VariantType('(o)'), Gio.DBusCallFlags.NONE, -1, None).unpack()[0]
        self.call('Start', None)
        # only relative moves need no screen cast: into the corner first
        self.move(-10000.0, -10000.0)
        self.x: float = 0.0
        self.y: float = 0.0

    def call(self, method: str, args: GLib.Variant | None) -> None:
        self.bus.call_sync(DEST, self.path, DEST + '.Session', method, args, None, Gio.DBusCallFlags.NONE, -1, None)

    def move(self, dx: float, dy: float) -> None:
        self.call('NotifyPointerMotionRelative', GLib.Variant('(dd)', (dx, dy)))
        time.sleep(0.05)

    def move_to(self, x: float, y: float) -> None:
        self.move(x - self.x, y - self.y)
        self.x, self.y = x, y

    def button(self, down: bool) -> None:
        self.call('NotifyPointerButton', GLib.Variant('(ib)', (BTN_LEFT, down)))
        time.sleep(0.05)


def point(text: str) -> tuple[float, float]:
    x, y = text.split(',')
    return float(x), float(y)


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
        print('real-drag.py: only under tools/lattice-headless.sh', file=sys.stderr)
        return 2
    if len(sys.argv) < 4 or sys.argv[2] != '--':
        print('usage: real-drag.py STEPS -- COMMAND [ARGS...]', file=sys.stderr)
        return 2
    steps: list[str] = sys.argv[1].split()
    # the window: up and laid out.  COMMAND may say so itself: a loaded
    # machine takes longer than any fixed time
    after: str = os.environ.get('REAL_DRAG_AFTER', '')
    proc: subprocess.Popen = subprocess.Popen(sys.argv[3:], stdout=subprocess.PIPE if after else None, text=True,
                                              bufsize=1)
    if after:
        ready: threading.Event = threading.Event()
        reader: threading.Thread = threading.Thread(target=pass_on, args=(proc, after, ready), daemon=True)
        reader.start()
        ready.wait(60.0)
        time.sleep(0.5)
    else:
        time.sleep(4.0)
    pointer: Pointer = Pointer()
    for step in steps:
        if step.endswith('*2'):
            pointer.move_to(*point(step[:-2]))
            for down in (True, False, True, False):
                pointer.button(down)
        else:
            start, end = (point(p) for p in step.split(':'))
            pointer.move_to(*start)
            time.sleep(0.3)
            pointer.button(True)
            # in small moves, as a hand does
            for i in range(1, MOVES + 1):
                pointer.move_to(start[0] + (end[0] - start[0]) * i / MOVES, start[1] + (end[1] - start[1]) * i / MOVES)
            pointer.button(False)
        # longer than a double click, so two steps never make one
        time.sleep(1.0)
    status: int = proc.wait()
    if after:
        reader.join(5.0)
    return status


if __name__ == '__main__':
    sys.exit(main())
