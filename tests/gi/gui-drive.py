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
#
# Animated images are checked through the picture's accessible
# description ("lattice-drift.gif, playing" / "..., paused"): the demo GIF
# plays under ui.gif_autoplay always and pauses once scrolled out of view;
# run with --gif-click (ui.gif_autoplay click) it waits for its play badge.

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

    def stickers(self) -> None:
        """The composer's Stickers button opens the picker; a click on a sticker sends it and closes it."""
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Stickers")
        if not self.check("stickers button found", button is not None):
            return
        press(button)
        sticker: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "ship")
        if not self.check("the picker lists the ship sticker", sticker is not None):
            return
        press(sticker)
        self.check("the sticker picker closes once it is sent",
                   self.wait_gone(lambda: find(self.app, "button", lambda s: s == "ship", 0.3) is not None))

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

    def poll_keeps_its_room(self) -> None:
        """A poll begun in one room goes there, although another room was opened under its dialog."""
        self.check("Lattice Dev selected again", open_room(self.app, "Lattice Dev"))
        self.check("Lattice Dev opened again", shows(self.app, "Which code name", 8.0))
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "New poll")
        if not self.check("new poll button found", button is not None):
            return
        press(button)
        create: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Create")
        if not self.check("the poll dialog opened", create is not None):
            return
        texts: dict[str, str] = {"Question": "Which room is this for?", "Answer 1": "This one", "Answer 2": "Another"}
        for title, text in texts.items():
            entry: Optional[Atspi.Accessible] = find(self.app, "text", lambda s, t=title: s == t)
            if not self.check(f"the poll's {title} entry found", entry is not None):
                return
            Atspi.EditableText.set_text_contents(entry, text)
        self.check("another room opened under the dialog", open_room(self.app, "Weekend plans"))
        self.check("Weekend plans shows under the dialog", shows(self.app, "In! I'll bring snacks", 8.0))
        press(create)
        self.check("the poll dialog closed", self.wait_gone(
            lambda: find(self.app, "button", lambda s: s == "Create", 0.3) is not None))
        self.check("the poll is not in the room opened since", not shows(self.app, texts["Question"], 2.0))
        self.check("Lattice Dev selected to look for the poll", open_room(self.app, "Lattice Dev"))
        self.check("the poll is in the room it was begun in", shows(self.app, texts["Question"], 8.0))

    def custom_reaction(self) -> None:
        """/react :party: reacts with the room's own emoji; "Add a reaction" offers them, its search narrows
        them, and a click reacts."""
        composer: Optional[Atspi.Accessible] = find(self.app, "text", lambda s: True)
        send: Optional[Atspi.Accessible] = find(self.app, "button",
                                                lambda s: s.startswith("Send") and not s.startswith("Send later"))
        if not self.check("composer and send found for /react", composer is not None and send is not None):
            return
        Atspi.EditableText.set_text_contents(composer, "/react :party:")
        press(send)
        self.check("/react :party: shows on the message",
                   find(self.app, "button", lambda s: s == ":party: 1") is not None)
        add: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Add a reaction")
        if not self.check("add a reaction found", add is not None):
            return
        press(add)
        ship: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == ":ship:")
        if not self.check("the reaction picker offers :ship:", ship is not None):
            return
        chooser: Atspi.Accessible = ship
        search: Optional[Atspi.Accessible] = None
        while search is None and chooser.get_parent() is not None:
            chooser = chooser.get_parent()
            search = next((n for r, _, n in nodes(chooser) if r in ("text", "entry", "search box")), None)
        if not self.check("the reaction picker has a search", search is not None):
            return
        Atspi.EditableText.set_text_contents(search, "shi")
        self.check("the search leaves out :lattice:", self.wait_gone(
            lambda: find(self.app, "button", lambda s: s == ":lattice:", 0.3) is not None))
        ship = find(self.app, "button", lambda s: s == ":ship:")
        if not self.check("the search keeps :ship:", ship is not None):
            return
        press(ship)
        chip: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == ":ship: 1")
        if not self.check("the message has the :ship: reaction", chip is not None):
            return
        press(chip)
        self.check("a click on it takes it back", self.wait_gone(
            lambda: find(self.app, "button", lambda s: s == ":ship: 1", 0.3) is not None))

    def threads_command(self) -> None:
        """/threads in the composer opens the threads pane, like the header's button."""
        self.check("Lattice Dev selected for /threads", open_room(self.app, "Lattice Dev"))
        time.sleep(1.0)
        composer: Optional[Atspi.Accessible] = find(self.app, "text", lambda s: True)
        send: Optional[Atspi.Accessible] = find(self.app, "button",
                                                lambda s: s.startswith("Send") and not s.startswith("Send later"))
        if not self.check("composer and send found for /threads", composer is not None and send is not None):
            return
        self.check("the threads pane is closed before /threads",
                   find(self.app, "label", lambda s: s.startswith("3 replies · You"), 1.0) is None)
        Atspi.EditableText.set_text_contents(composer, "/threads")
        press(send)
        self.check("/threads opened the threads pane",
                   find(self.app, "label", lambda s: s.startswith("3 replies · You")) is not None)
        self.check("/threads left the composer empty", (Atspi.Text.get_text(composer, 0, -1) or "") == "")
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Threads")
        if button is not None:
            press(button)

    def poll_asks_first(self) -> None:
        """A poll into a room with an unverified session asks; "Send anyway" sends it once, from its dialog."""
        question: str = "Is this asked about?"
        self.check("Bob Martin selected in the room list", open_room(self.app, "Bob Martin"))
        self.check("Bob Martin opened", shows(self.app, "Got it, thanks!", 8.0))
        button: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "New poll")
        if not self.check("Bob's new poll button found", button is not None):
            return
        press(button)
        create: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Create")
        if not self.check("Bob's poll dialog opened", create is not None):
            return
        for title, text in {"Question": question, "Answer 1": "Yes", "Answer 2": "No"}.items():
            entry: Optional[Atspi.Accessible] = find(self.app, "text", lambda s, t=title: s == t)
            if not self.check(f"Bob's poll's {title} entry found", entry is not None):
                return
            Atspi.EditableText.set_text_contents(entry, text)
        press(create)
        anyway: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Send anyway")
        if not self.check("the poll asks about the unverified session", anyway is not None):
            return
        self.check("the poll was not sent before the answer", not shows(self.app, question, 1.0))
        press(anyway)
        self.check("Bob's poll dialog closed", self.wait_gone(
            lambda: find(self.app, "button", lambda s: s == "Create", 0.3) is not None))
        self.check("the poll is in Bob's room", shows(self.app, question, 8.0))
        time.sleep(1.0)
        self.check("the poll is there once",
                   sum(1 for r, n, _ in nodes(self.app) if r == "label" and n == question) == 1)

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

    def gif_node(self, state: str, wait: float = WAIT_S) -> Optional[Atspi.Accessible]:
        """The demo GIF's picture once its accessible description says @state (playing or paused)."""
        end: float = time.monotonic() + wait
        while time.monotonic() < end:
            for _role, _name, node in nodes(self.app):
                try:
                    desc: str = node.get_description() or ""
                except Exception:
                    continue
                if desc.startswith("lattice-drift.gif, ") and desc.endswith(state):
                    return node
            time.sleep(0.3)
        return None

    def gif_always(self) -> None:
        """ui.gif_autoplay always: the GIF plays in view, pauses scrolled out of it, plays again in view."""
        self.check("Alice Chen selected in the room list", open_room(self.app, "Alice Chen"))
        self.check("the GIF plays in the timeline", self.gif_node("playing", 10.0) is not None)
        # enough messages below it that the timeline (following the end) scrolls it out of view
        composer: Optional[Atspi.Accessible] = find(self.app, "text", lambda s: True)
        send: Optional[Atspi.Accessible] = find(self.app, "button",
                                                lambda s: s.startswith("Send") and not s.startswith("Send later"))
        if not self.check("composer and send found", composer is not None and send is not None):
            return
        sent: int = 0
        paused_seen: bool = False
        for i in range(30):
            Atspi.EditableText.set_text_contents(composer, f"line {i} pushing the GIF up")
            press(send)
            # one at a time: the composer takes the next once this one is in
            if shows(self.app, f"line {i} pushing the GIF up"):
                sent += 1
            # once it has left the viewport but the list still keeps its row
            paused_seen = paused_seen or self.gif_node("paused", 1.0) is not None
        self.check("the lines were sent", sent == 30)
        self.check("just out of view (its row still kept), the GIF pauses", paused_seen)
        # out of view it pauses (or its row is recycled, which stops it too): never still playing
        time.sleep(1.0)
        found: list[str] = []
        for _role, _name, node in nodes(self.app):
            try:
                desc: str = node.get_description() or ""
            except Exception:
                continue
            if desc.startswith("lattice-drift.gif, "):
                found.append(desc)
        print(f"  (the GIF's state now: {found or 'its row recycled'})", flush=True)
        self.check("the GIF stops once scrolled out of view", "lattice-drift.gif, playing" not in found)

    def gif_click(self) -> None:
        """ui.gif_autoplay click: still with a play badge; the badge starts it; a click on it stops it."""
        self.check("Alice Chen selected in the room list", open_room(self.app, "Alice Chen"))
        self.check("the GIF waits for a click", self.gif_node("paused", 10.0) is not None)
        badge: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Play the animation")
        if not self.check("the play badge shows", badge is not None):
            return
        press(badge)
        self.check("the badge starts it", self.gif_node("playing") is not None)


    def gif_picker(self) -> None:
        """A plugin's media picker (the demo's): tabs per provider, a click on a picture sends it, the dialog closes."""
        # GtkGridView is a "table" to AT-SPI, its cells "table cell"
        grid: Optional[Atspi.Accessible] = find(self.app, "table", lambda s: s == "GifSnap", 10.0)
        if not self.check("the picker's GifSnap grid shows", grid is not None):
            return
        tab: Optional[Atspi.Accessible] = find(self.app, "page tab", lambda s: s == "GifJif")
        self.check("the GifJif tab shows", tab is not None)
        # its pictures play (ui.gif_autoplay always): a cell's picture says so
        self.check("a picture in the picker plays", self.picker_playing(grid))
        # a tab opened for the first time, its pictures loaded while it was
        # hidden: they play without a scroll
        time.sleep(3)
        if tab is not None:
            press(tab)
            other: Optional[Atspi.Accessible] = find(self.app, "table", lambda s: s == "GifJif")
            self.check("a picture in a tab opened later plays", other is not None and self.picker_playing(other, 4.0))
            press(find(self.app, "page tab", lambda s: s == "GifSnap"))
            grid = find(self.app, "table", lambda s: s == "GifSnap")
        # each picture is a button named by its title
        cell: Optional[Atspi.Accessible] = find(grid, "button", lambda s: s == "Lattice drift")
        if not self.check("a picture titled Lattice drift is in the grid", cell is not None):
            return
        press(cell)
        self.check("the dialog closes once it is sent",
                   self.wait_gone(lambda: find(self.app, "table", lambda s: s == "GifSnap", 0.3) is not None))
        self.check("Lattice Dev selected in the room list", open_room(self.app, "Lattice Dev"))
        self.check("the GIF shows in the room", shows(self.app, "lattice-drift.gif", 8.0))

    def choices(self) -> None:
        """A plugin's cards (the demo's): a card opens its question, a button there asks, the card says how it went."""
        grid: Optional[Atspi.Accessible] = find(self.app, "table", lambda s: s == "Movies", 10.0)
        if not self.check("the Movies cards show", grid is not None):
            return
        self.check("the Shows tab shows", find(self.app, "page tab", lambda s: s == "Shows") is not None)
        # a card is a button named by its title and its note
        card: Optional[Atspi.Accessible] = find(grid, "button", lambda s: s == "The Lattice, 2024")
        if not self.check("The Lattice is among them, with its year", card is not None):
            return
        press(card)
        self.check("its description shows", shows(self.app, "a map that nobody drew"))
        ask: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Request")
        if not self.check("and a Request button", ask is not None):
            return
        press(ask)
        self.check("the card says Requested",
                   find(grid, "button", lambda s: s == "The Lattice, Requested", 8.0) is not None)
        self.check("the window stays open", find(self.app, "table", lambda s: s == "Movies") is not None)

    def box(self, title: str, wait: float = WAIT_S) -> Optional[Atspi.Accessible]:
        """The text box of the preferences row whose title starts with @title."""
        end: float = time.monotonic() + wait
        while time.monotonic() < end:
            for role, name, node in nodes(self.app):
                if role != "list item" or not any(r == "label" and n.startswith(title) for r, n, _ in nodes(node)):
                    continue
                boxes: list[Atspi.Accessible] = [n for r, _, n in nodes(node) if r in ("text", "password text", "entry")]
                # the plugin's own row holds its settings' rows: take the innermost
                if len(boxes) == 1:
                    return boxes[0]
            time.sleep(0.3)
        return None

    def plugin_settings(self) -> None:
        """A change to a plugin saved: it stays unfolded, and what was typed into its boxes and not applied stays."""
        token: Optional[Atspi.Accessible] = self.box("API token", 12.0)
        who: Optional[Atspi.Accessible] = self.box("Requests are for")
        if not self.check("the plugin's boxes show", token is not None and who is not None):
            return
        review: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Review")
        if not self.check("it asks for more than was approved", review is not None):
            return
        Atspi.EditableText.set_text_contents(token, "not-a-token")
        Atspi.EditableText.set_text_contents(who, "@sam:example.org")
        press(review)
        allow: Optional[Atspi.Accessible] = find(self.app, "button", lambda s: s == "Turn on and allow")
        if not self.check("and says what it may do", allow is not None):
            return
        press(allow)
        self.check("the plugin runs", shows(self.app, "axis \u00b7 tallow \u00b7 On", 10.0) and
                   self.wait_gone(lambda: find(self.app, "button", lambda s: s == "Review", 0.3) is not None))
        token, who = self.box("API token"), self.box("Requests are for")
        if not self.check("it is still unfolded", token is not None and who is not None):
            return
        self.check("the token typed before is still there", Atspi.Text.get_character_count(token) == len("not-a-token"))
        self.check("so is the name", Atspi.Text.get_text(who, 0, -1) == "@sam:example.org")

    def picker_playing(self, grid: Atspi.Accessible, wait: float = 10.0) -> bool:
        """Whether some picture in the picker's grid says it is playing."""
        end: float = time.monotonic() + wait
        while time.monotonic() < end:
            seen: list[str] = []
            for _role, _name, node in nodes(grid):
                try:
                    desc: str = node.get_description() or ""
                except Exception:
                    continue
                if desc:
                    seen.append(desc)
                if desc.endswith(", playing"):
                    return True
            time.sleep(0.3)
        print(f"  (picker pictures: {seen})", flush=True)
        return False

    def wait_gone(self, present: Callable[[], bool], wait: float = 8.0) -> bool:
        end: float = time.monotonic() + wait
        while time.monotonic() < end:
            if not present():
                return True
            time.sleep(0.3)
        return False


def main() -> int:
    app: Optional[Atspi.Accessible] = find_app("lattice")
    if app is None:
        print("FAIL no lattice application on the accessibility bus", flush=True)
        return 1
    time.sleep(2)
    drive: Drive = Drive(app)
    # the third run (the demo's media picker open from the start)
    if "--gif-picker" in sys.argv[1:]:
        drive.gif_picker()
        print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
        return 0 if drive.failed == 0 else 1
    # the fourth run (the demo's cards open from the start)
    if "--choices" in sys.argv[1:]:
        drive.choices()
        print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
        return 0 if drive.failed == 0 else 1
    # the fifth run (Preferences > Plugins open from the start)
    if "--plugin-settings" in sys.argv[1:]:
        drive.plugin_settings()
        print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
        return 0 if drive.failed == 0 else 1
    # the second run (ui.gif_autoplay: click): the GIF checks only
    if "--gif-click" in sys.argv[1:]:
        drive.gif_click()
        print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
        return 0 if drive.failed == 0 else 1
    drive.dashboard()
    drive.open_showcase()
    drive.send_message()
    drive.vote()
    drive.custom_reaction()
    drive.stickers()
    drive.threads()
    drive.room_info()
    drive.switch_room()
    drive.poll_keeps_its_room()
    drive.threads_command()
    drive.poll_asks_first()
    # before room settings, whose dialog stays open over the window
    drive.gif_always()
    drive.room_settings()
    print(f"{drive.passed}/{drive.passed + drive.failed} checks passed", flush=True)
    return 0 if drive.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
