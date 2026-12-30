# real-touch.py - touch the GTK frontend with real fingers (make gui-smoke)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: python3 -I tests/gi/real-touch.py STEPS -- COMMAND [ARGS...]
#
# Run inside tools/lattice-headless.sh (never the real display), with a
# window as large as the screen, so its coordinates are the screen's:
# starts COMMAND, waits for its window, then does STEPS (space-separated)
# on a touchscreen, as real-keys.py does for keys:
#
#   PLACE        tap
#   PLACE*2      double tap
#   PLACE~       hold (longer than GTK's long press), then let go
#   PLACE:DX,DY  put a finger down there and drag it that far
#   @NAME        type a key: Back (what Android's Back sends), Escape,
#                BackSpace or a character; F9 and F10: the on-screen
#                keyboard comes and goes (the window pretends)
#   =SECONDS     wait
#
# PLACE is X,Y or a name the window tells (LATTICE_GUI_SMOKE_TOUCH=1, see
# clients/gtk/lattice-gtk-touch-smoke.c): message, composer, [Copy_text].
# What it says after each step is what the caller looks at.  At the end
# Ctrl+Q quits it, so a crash on the way out is one too.
#
# A touch goes through GTK's own gestures, claimed and refused as on a
# phone, which nothing that calls the handlers directly shows: that a
# message took the finger and selected its text instead of scrolling was
# invisible to every other test.
#
# The headless mutter only takes touches for a screen that is being cast,
# and casts through PipeWire: one is started here, in the private runtime
# directory of the headless session.  Exits with COMMAND's status, 3 when a
# place was not there, 77 where there is no PipeWire.

import os
import shutil
import subprocess
import sys
import threading
import time

import gi

gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib  # noqa: E402

RD: str = 'org.gnome.Mutter.RemoteDesktop'
SC: str = 'org.gnome.Mutter.ScreenCast'
DC: str = 'org.gnome.Mutter.DisplayConfig'
KEYS: dict[str, int] = {'Back': 0x1008ff26, 'Escape': 0xff1b, 'Return': 0xff0d, 'Shift': 0xffe1,
                        'BackSpace': 0xff08, 'F9': 0xffc6, 'F10': 0xffc7}
MOVES: int = 16
HOLD_S: float = 0.9


class Finger:
    """One RemoteDesktop session with a screen cast; it ends with this bus connection."""

    def __init__(self) -> None:
        self.bus: Gio.DBusConnection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.session: str = self.ask(RD, '/org/gnome/Mutter/RemoteDesktop', RD, 'CreateSession', None, '(o)')[0]
        ident: str = self.ask(RD, self.session, 'org.freedesktop.DBus.Properties', 'Get',
                              GLib.Variant('(ss)', (RD + '.Session', 'SessionId')), '(v)')[0]
        cast: str = self.ask(SC, '/org/gnome/Mutter/ScreenCast', SC, 'CreateSession',
                             GLib.Variant('(a{sv})', ({'remote-desktop-session-id': GLib.Variant('s', ident)},)),
                             '(o)')[0]
        monitors: list = self.ask(DC, '/org/gnome/Mutter/DisplayConfig', DC, 'GetCurrentState', None, None)[1]
        self.stream: str = self.ask(SC, cast, SC + '.Session', 'RecordMonitor',
                                    GLib.Variant('(sa{sv})', (monitors[0][0][0], {})), '(o)')[0]
        self.call('Start', None)

    def ask(self, dest: str, path: str, iface: str, method: str, args: GLib.Variant | None, reply: str | None) -> tuple:
        return self.bus.call_sync(dest, path, iface, method, args, GLib.VariantType(reply) if reply else None,
                                  Gio.DBusCallFlags.NONE, 5000, None).unpack()

    def call(self, method: str, args: GLib.Variant | None) -> None:
        self.ask(RD, self.session, RD + '.Session', method, args, None)

    def down(self, x: float, y: float) -> None:
        self.call('NotifyTouchDown', GLib.Variant('(sudd)', (self.stream, 0, x, y)))

    def move(self, x: float, y: float) -> None:
        self.call('NotifyTouchMotion', GLib.Variant('(sudd)', (self.stream, 0, x, y)))

    def up(self) -> None:
        self.call('NotifyTouchUp', GLib.Variant('(u)', (0,)))

    def key(self, name: str) -> None:
        code: int = KEYS[name] if name in KEYS else ord(name)
        for down in (True, False):
            self.call('NotifyKeyboardKeysym', GLib.Variant('(ub)', (code, down)))

    def quit(self) -> None:
        for code, down in ((0xffe3, True), (ord('q'), True), (ord('q'), False), (0xffe3, False)):
            self.call('NotifyKeyboardKeysym', GLib.Variant('(ub)', (code, down)))

    def tap(self, x: float, y: float) -> None:
        self.down(x, y)
        time.sleep(0.05)
        # a fingertip is never quite still
        self.move(x + 1.0, y + 1.0)
        time.sleep(0.03)
        self.up()

    def hold(self, x: float, y: float) -> None:
        self.down(x, y)
        time.sleep(0.1)
        self.move(x + 2.0, y - 1.0)
        time.sleep(HOLD_S)
        self.up()

    def drag(self, start: tuple[float, float], end: tuple[float, float]) -> None:
        self.down(*start)
        for i in range(1, MOVES + 1):
            time.sleep(0.016)
            self.move(start[0] + (end[0] - start[0]) * i / MOVES, start[1] + (end[1] - start[1]) * i / MOVES)
        self.up()


class Window:
    """COMMAND, and the places its window tells."""

    def __init__(self, command: list[str]) -> None:
        self.places: dict[str, tuple[float, float]] = {}
        self.proc: subprocess.Popen = subprocess.Popen(command, stdout=subprocess.PIPE, text=True, errors='replace')
        self.reader: threading.Thread = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self) -> None:
        now: dict[str, tuple[float, float]] = {}
        for line in self.proc.stdout:
            line = line.rstrip('\n')
            if line == 'gui-smoke: places':
                now = {}
            elif line == 'gui-smoke: placed':
                self.places = now
            elif line.startswith('gui-smoke: at '):
                name, at = line[len('gui-smoke: at '):].rsplit(' ', 1)
                # the last of several: in a transcript the newest one
                now[name] = numbers(at)
            else:
                print(line, flush=True)

    def point(self, place: str) -> tuple[float, float]:
        if place[0].isdigit():
            return numbers(place)
        return self.places[place]


def numbers(text: str) -> tuple[float, float]:
    x, y = text.split(',')
    return float(x), float(y)


def do(finger: Finger, window: Window, step: str) -> None:
    if step.startswith('='):
        time.sleep(float(step[1:]))
    elif step.startswith('@'):
        finger.key(step[1:])
    elif step.endswith('~'):
        finger.hold(*window.point(step[:-1]))
    elif step.endswith('*2'):
        at: tuple[float, float] = window.point(step[:-2])
        finger.tap(*at)
        time.sleep(0.08)
        finger.tap(*at)
    elif ':' in step:
        place, by = step.rsplit(':', 1)
        start: tuple[float, float] = window.point(place)
        finger.drag(start, (start[0] + numbers(by)[0], start[1] + numbers(by)[1]))
    else:
        finger.tap(*window.point(step))


def main() -> int:
    # real input goes to whatever session bus this is: only the private
    # headless one (tools/lattice-headless.sh), never the developer's display
    if os.environ.get('LATTICE_HEADLESS') != '1':
        print('real-touch.py: only under tools/lattice-headless.sh', file=sys.stderr)
        return 2
    if len(sys.argv) < 4 or sys.argv[2] != '--':
        print('usage: real-touch.py STEPS -- COMMAND [ARGS...]', file=sys.stderr)
        return 2
    if shutil.which('pipewire') is None:
        print('real-touch.py: no pipewire', file=sys.stderr)
        return 77
    steps: list[str] = sys.argv[1].split()
    cast: subprocess.Popen = subprocess.Popen(['pipewire'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        window: Window = Window(sys.argv[3:])
        # up and laid out
        for _ in range(60):
            time.sleep(0.25)
            if window.places:
                break
        time.sleep(1.0)
        finger: Finger = Finger()
        # the seat gets its touchscreen with the first touch, which the
        # window misses: one that means nothing, in the corner
        finger.tap(1.0, 1.0)
        # and its keyboard with the first key
        finger.key('Shift')
        time.sleep(0.7)
        for step in steps:
            print(f'real-touch: {step}', flush=True)
            try:
                do(finger, window, step)
            except KeyError as missing:
                print(f'real-touch: {missing} is not on show; there is: {" ".join(sorted(window.places))}', flush=True)
                window.proc.kill()
                return 3
            # longer than a double tap and GTK's animations
            time.sleep(0.9)
        finger.quit()
        return window.proc.wait(timeout=20)
    finally:
        cast.terminate()


if __name__ == '__main__':
    sys.exit(main())
