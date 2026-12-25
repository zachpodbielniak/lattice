# real-input.py - a real keyboard and pointer for the libregnum frontend (make lrg-drive)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/gi/real-input.py STEPS -- COMMAND [ARGS...]
#
# Run inside tools/lattice-headless.sh (never the real display), with a
# maximized window: X and Y are the window's.  For one that is not, its place
# on the screen comes in REAL_INPUT_AT ("90,50").  Starts COMMAND, waits for its window, then does STEPS (space-separated)
# through the headless mutter's org.gnome.Mutter.RemoteDesktop API:
#
#   type:TEXT      types it, _ for a space, as fast as a quick typist's
#                  overlapping fingers (a key every 12 ms)
#   key:NAME       one key: Escape, Return, BackSpace, Down, Up, or a character
#   chord:MOD,NAME a key with Control, Shift or Alt
#   hold:NAME,MS   a key held down that long (it repeats)
#   double:X,Y     a double click
#   click:X,Y      a click as short as a touchpad's tap
#   drag:X,Y,X2,Y2 pressed, moved and let go
#   move:X,Y       the pointer goes there, in steps, with no button down
#   wheel:N        N notches where the pointer is (up is positive)
#   wait:MS
#
# The window's own script (LATTICE_GUI_SMOKE_KEYS) puts its input into the
# frame, past the window library.  What gets lost before that, only this
# shows.  Exits with COMMAND's status.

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
FRAME: tuple[float, ...] = tuple(float(n) for n in os.environ.get('REAL_INPUT_AT', '0,0').split(','))
NAMED: dict[str, int] = {
    'Escape': 0xff1b, 'Return': 0xff0d, 'BackSpace': 0xff08, 'Down': 0xff54, 'Up': 0xff52, 'space': 0x20, 'Shift': 0xffe1,
    'Control': 0xffe3, 'Alt': 0xffe9,
}


class Input:
    """One RemoteDesktop session; it ends with this bus connection."""

    def __init__(self) -> None:
        self.bus: Gio.DBusConnection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.path: str = self.bus.call_sync(DEST, '/org/gnome/Mutter/RemoteDesktop', DEST, 'CreateSession', None,
                                            GLib.VariantType('(o)'), Gio.DBusCallFlags.NONE, -1, None).unpack()[0]
        self.call('Start', None)
        # only relative moves need no screen cast: into the corner first
        self.call('NotifyPointerMotionRelative', GLib.Variant('(dd)', (-10000.0, -10000.0)))
        self.x: float = 0.0
        self.y: float = 0.0
        # the display makes its keyboard and pointer when they are first used,
        # and the window has to hear of them: what comes before that is lost
        self.key('Shift', True)
        self.key('Shift', False)
        time.sleep(0.5)
        self.call('NotifyPointerMotionRelative', GLib.Variant('(dd)', (300.0, 300.0)))
        self.x, self.y = 300.0, 300.0
        time.sleep(0.5)

    def call(self, method: str, args: GLib.Variant | None) -> None:
        self.bus.call_sync(DEST, self.path, DEST + '.Session', method, args, None, Gio.DBusCallFlags.NONE, -1, None)

    def key(self, name: str, down: bool) -> None:
        self.call('NotifyKeyboardKeysym', GLib.Variant('(ub)', (NAMED.get(name) or ord(name), down)))

    def button(self, down: bool) -> None:
        self.call('NotifyPointerButton', GLib.Variant('(ib)', (BTN_LEFT, down)))

    def move_to(self, x: float, y: float, steps: int = 1) -> None:
        x, y = x + FRAME[0], y + FRAME[1]
        from_x, from_y = self.x, self.y
        for i in range(1, steps + 1):
            to_x: float = from_x + (x - from_x) * i / steps
            to_y: float = from_y + (y - from_y) * i / steps
            self.call('NotifyPointerMotionRelative', GLib.Variant('(dd)', (to_x - self.x, to_y - self.y)))
            self.x, self.y = to_x, to_y
            time.sleep(0.011)

    def step(self, step: str) -> None:
        word, _, rest = step.partition(':')
        if word == 'wait':
            time.sleep(int(rest) / 1000.0)
        elif word == 'type':
            for char in rest.replace('_', ' '):
                self.key(char, True)
                time.sleep(0.005)
                self.key(char, False)
                time.sleep(0.007)
        elif word == 'key':
            self.key(rest, True)
            time.sleep(0.005)
            self.key(rest, False)
        elif word == 'chord':
            mod, name = rest.split(',')
            self.key(mod, True)
            time.sleep(0.02)
            self.key(name, True)
            time.sleep(0.02)
            self.key(name, False)
            self.key(mod, False)
        elif word == 'hold':
            name, ms = rest.split(',')
            self.key(name, True)
            time.sleep(int(ms) / 1000.0)
            self.key(name, False)
        elif word == 'wheel':
            self.call('NotifyPointerAxisDiscrete', GLib.Variant('(ui)', (0, -int(rest))))
        elif word == 'click':
            self.move_to(*(float(n) for n in rest.split(',')))
            time.sleep(0.05)
            self.button(True)
            time.sleep(0.013)
            self.button(False)
        elif word == 'double':
            self.move_to(*(float(n) for n in rest.split(',')))
            for down in (True, False, True, False):
                time.sleep(0.05)
                self.button(down)
        elif word == 'drag':
            x, y, to_x, to_y = (float(n) for n in rest.split(','))
            self.move_to(x, y)
            time.sleep(0.05)
            self.button(True)
            self.move_to(to_x, to_y, 40)
            time.sleep(0.15)
            self.button(False)
        elif word == 'move':
            self.move_to(*(float(n) for n in rest.split(',')), 20)
        else:
            raise ValueError(f'real-input: no step {step!r}')


def pass_on(proc: subprocess.Popen, ready: threading.Event) -> None:
    """Hands the program's output on, and looks for its first word."""
    for line in proc.stdout:
        print(line, end='', flush=True)
        if line.startswith('lrg-smoke:'):
            ready.set()


def main() -> int:
    # real input goes to whatever session bus this is: only the private
    # headless one (tools/lattice-headless.sh), never the developer's display
    if os.environ.get('LATTICE_HEADLESS') != '1':
        print('real-input.py: only under tools/lattice-headless.sh', file=sys.stderr)
        return 2
    if len(sys.argv) < 4 or sys.argv[2] != '--':
        print('usage: real-input.py STEPS -- COMMAND [ARGS...]', file=sys.stderr)
        return 2
    proc: subprocess.Popen = subprocess.Popen(sys.argv[3:], stdout=subprocess.PIPE, text=True, bufsize=1)
    # its script says when the window is up and has rooms ("lrg-smoke: ...",
    # the first thing it waits for); a loaded machine takes its time
    ready: threading.Event = threading.Event()
    reader: threading.Thread = threading.Thread(target=pass_on, args=(proc, ready), daemon=True)
    reader.start()
    ready.wait(40.0)
    time.sleep(0.7)
    hands: Input = Input()
    for step in sys.argv[1].split():
        hands.step(step)
    status: int = proc.wait()
    reader.join(5.0)
    return status


if __name__ == '__main__':
    sys.exit(main())
