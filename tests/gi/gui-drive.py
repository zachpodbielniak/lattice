# gui-drive.py - click through the GTK frontend over AT-SPI (make gui-drive)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Run by tools/lattice-gui-drive.sh inside a private headless session with
# `lattice --demo --backend gtk` already starting.  Finds the application
# on the accessibility bus and uses it the way a person would: every step
# acts on a widget (set text, press a button, select a room) and then
# checks what the window shows.  Exit 0 only when every check passed.
#
# It found a real bug on its first run: a vote changed the poll's counts
# but the card kept showing the old ones until the room was reopened.

import sys
import time
from typing import Callable, Optional

import gi

gi.require_version("Atspi", "2.0")
from gi.repository import Atspi  # noqa: E402

WAIT_S: float = 6.0


def find_app(name: str, wait: float = 25.0) -> Optional[Atspi.Accessible]:
    """The application whose accessible name starts with @name."""
    end: float = time.monotonic() + wait
    while time.monotonic() < end:
        desktop: Atspi.Accessible = Atspi.get_desktop(0)
        for i in range(desktop.get_child_count()):
            app: Optional[Atspi.Accessible] = desktop.get_child_at_index(i)
            if app is not None and (app.get_name() or "").lower().startswith(name):
                return app
        time.sleep(0.5)
    return None


def nodes(root: Atspi.Accessible) -> list[tuple[str, str, Atspi.Accessible]]:
    """Every accessible under @root as (role, name, node), depth first."""
    out: list[tuple[str, str, Atspi.Accessible]] = []
    stack: list[Atspi.Accessible] = [root]
    while stack:
        node: Atspi.Accessible = stack.pop()
        try:
            out.append((node.get_role_name(), node.get_name() or "", node))
            for i in range(node.get_child_count() - 1, -1, -1):
                child: Optional[Atspi.Accessible] = node.get_child_at_index(i)
                if child is not None:
                    stack.append(child)
        except Exception:
            # a row recycled while we walked: skip it
            pass
    return out


def find(root: Atspi.Accessible, role: str, match: Callable[[str], bool],
         wait: float = WAIT_S) -> Optional[Atspi.Accessible]:
    """The first node of @role whose name @match accepts, waiting up to @wait."""
    end: float = time.monotonic() + wait
    while time.monotonic() < end:
        for r, name, node in nodes(root):
            if r == role and match(name):
                return node
        time.sleep(0.3)
    return None


def shows(root: Atspi.Accessible, text: str, wait: float = WAIT_S) -> bool:
    """Whether a label containing @text appears within @wait."""
    return find(root, "label", lambda s: text in s, wait) is not None


def press(node: Atspi.Accessible) -> bool:
    """The node's first action (a button's click)."""
    return Atspi.Action.do_action(node, 0)


def inside(node: Atspi.Accessible, name: str) -> bool:
    """Whether an ancestor of @node is named @name."""
    parent: Optional[Atspi.Accessible] = node.get_parent()
    while parent is not None:
        if (parent.get_name() or "") == name:
            return True
        parent = parent.get_parent()
    return False


def open_room(app: Atspi.Accessible, title: str) -> bool:
    """Selects the room-list row titled @title (not a dashboard widget's row
    with the same title)."""
    for role, _name, node in nodes(app):
        if role == "list item" and any(r == "label" and n == title for r, n, _ in nodes(node)) \
                and not inside(node, "Dashboard"):
            try:
                # the list's section headers are children too: count rows only
                parent: Atspi.Accessible = node.get_parent()
                position: int = 0
                for i in range(node.get_index_in_parent()):
                    sibling: Optional[Atspi.Accessible] = parent.get_child_at_index(i)
                    if sibling is not None and sibling.get_role_name() == "list item":
                        position += 1
                if Atspi.Selection.select_child(parent, position):
                    return True
            except Exception:
                pass
    return False


class Drive(object):
    def __init__(self, app: Atspi.Accessible):
        self.app: Atspi.Accessible = app
        self.passed: int = 0
        self.failed: int = 0

    def check(self, what: str, ok: bool) -> bool:
        if ok:
            self.passed += 1
        else:
            self.failed += 1
        print(("PASS " if ok else "FAIL ") + what, flush=True)
        return ok

    def send_message(self) -> None:
        """Types into the composer, presses Send: the message shows, the composer empties."""
        msg: str = "hello from an accessibility drive"
        composer: Optional[Atspi.Accessible] = find(self.app, "text", lambda s: True)
        if not self.check("composer found", composer is not None):
            return
        Atspi.EditableText.set_text_contents(composer, msg)
        # "Send (Enter)", not the "Send later" menu beside it
        send: Optional[Atspi.Accessible] = find(self.app, "button",
                                                lambda s: s.startswith("Send") and not s.startswith("Send later"))
        if not self.check("send button found", send is not None):
            return
        press(send)
        self.check("the sent message shows in the transcript", shows(self.app, msg))
        self.check("the composer is empty after sending", (Atspi.Text.get_text(composer, 0, -1) or "") == "")

    def vote(self) -> None:
        """Votes Kestrel in the demo poll (we voted Ironwood): the card updates at once."""
        kestrel: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s.startswith("Kestrel"))
        if not self.check("poll answer found", kestrel is not None):
            return
        press(kestrel)
        self.check("the card shows the vote moved to Kestrel (2 votes)",
                   find(self.app, "button", lambda s: s.startswith("Kestrel · 2 votes")) is not None)
        self.check("the card shows Ironwood without our vote (2 votes)",
                   find(self.app, "button", lambda s: s.startswith("Ironwood · 2 votes")) is not None)

    def threads(self) -> None:
        """The header's Threads button opens the pane with the review thread, and closes it."""
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Threads")
        if not self.check("threads button found", button is not None):
            return
        press(button)
        self.check("the threads pane lists the review thread", shows(self.app, "Reviews welcome"))
        press(button)

    def switch_room(self) -> None:
        """Selecting another room in the list opens it."""
        self.check("Weekend plans selected in the room list", open_room(self.app, "Weekend plans"))
        self.check("Weekend plans opened (its last message shows)", shows(self.app, "In! I'll bring snacks", 8.0))

    def dashboard(self) -> None:
        """lattice opens on the dashboard: its widgets show, and a widget can be added."""
        self.check("the dashboard shows at start (Unread rooms)", shows(self.app, "Unread rooms", 10.0))
        self.check("the dashboard's chart widget shows", shows(self.app, "Messages this week"))
        add: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Add widget")
        if not self.check("add widget button found", add is not None):
            return
        press(add)
        # the dialog's Add buttons are named after their rows
        lql: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s in ("Add LQL query", "LQL query"))
        if not self.check("the Add widget dialog lists LQL query", lql is not None):
            return
        press(lql)
        save: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Save")
        if not self.check("the new widget's settings opened", save is not None):
            return
        press(save)
        time.sleep(1.0)
        self.check("the added LQL widget shows on the dashboard",
                   find(self.app, "label", lambda s: s == "LQL query") is not None)

    def open_showcase(self) -> None:
        """Selecting the showcase room leaves the dashboard for the room."""
        self.check("Lattice Dev selected in the room list", open_room(self.app, "Lattice Dev"))
        self.check("Lattice Dev opened (its poll shows)", shows(self.app, "Which code name", 8.0))

    def room_info(self) -> None:
        """The header's Room info button opens the pane with its entries, badges and widgets, and closes it."""
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Room info")
        if not self.check("room info button found", button is not None):
            return
        press(button)
        self.check("the room info pane shows its entries (Pinned messages)", shows(self.app, "Pinned messages"))
        self.check("the room info pane shows the encryption badge", shows(self.app, "Encrypted"))
        self.check("the room info pane lists People", shows(self.app, "People"))
        self.check("the room info pane shows the room's sidebar widget", shows(self.app, "Who talks here"))
        press(button)

    def room_settings(self) -> None:
        """The header's Room settings button opens the dialog."""
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Room settings")
        if not self.check("room settings button found", button is not None):
            return
        press(button)
        self.check("the room settings dialog opened", find(self.app, "dialog", lambda s: True) is not None)


def main() -> int:
    app: Optional[Atspi.Accessible] = find_app("lattice")
    if app is None:
        print("FAIL no lattice application on the accessibility bus", flush=True)
        return 1
    time.sleep(2)
    drive: Drive = Drive(app)
    drive.dashboard()
    drive.open_showcase()
    drive.send_message()
    drive.vote()
    drive.threads()
    drive.room_info()
    drive.switch_room()
    drive.room_settings()
    print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
    return 0 if drive.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
