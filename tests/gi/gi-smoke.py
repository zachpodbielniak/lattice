# gi-smoke.py - Lattice-1.0 typelib smoke test (make gi-check)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Exercises the introspected API the way a binding consumer does; it
# caught a double-unref in a GPtrArray return that C tests could not.
# No display is used.

import gi
gi.require_version("Lattice","1.0")
from gi.repository import Lattice
c = Lattice.Config.new()
print("version", Lattice.get_version())
print("ui.theme =", c.get_string("ui.theme"), "| chat_width =", c.get_int("ui.chat_width"))
themes = Lattice.Theme.list(None)
print("themes:", [t.props.label for t in themes])
try:
    c.set_int("ui.chat_width", 5)
except Exception as e:
    print("refused:", e.message)
app = Lattice.App.new(c)
print("active theme:", app.get_theme().props.nick)

# M3 rendering and view-models through the typelib: returned GListModels
# and transfer annotations are exactly what a binding would trip over.
rt = Lattice.html_sanitize('<b>hi</b><script>x</script><a href="javascript:1">j</a>', -1, None)
print("sanitized:", rt.get_html(), "|", rt.get_text())
assert "<script" not in rt.get_html()
spans = rt.get_spans()
print("spans:", [(s.get_start(), s.get_end(), int(s.get_style())) for s in spans])
ok, body, html = Lattice.markdown_render("**bold** @alice:example.org")
print("markdown:", ok, body, html)
print("links:", [s.get_link() for s in Lattice.text_find_links("see https://example.org now")])
print("typing:", Lattice.text_typing_summary(["Alice", "Bob"]))
px = Lattice.blurhash_decode("LEHV6nWB2yk8pyo0adR*.7kCMdnj", 8, 8, 1.0)
print("blurhash bytes:", px.get_size())
print("emoji:", Lattice.emoji_lookup("thumbs_up"), [i.get_label() for i in Lattice.emoji_search("tad", 3)])
tl = Lattice.TimelineModel.new("@me:example.org")
ev = Lattice.EventData.new("$1", "@alice:example.org", 1765100000000, Lattice.TimelineItemKind.TEXT)
ev.set_body("hello", None)
tl.append_event(ev)
re = Lattice.EventData.new("$r", "@me:example.org", 1765100001000, Lattice.TimelineItemKind.TEXT)
re.set_relation(Lattice.EventRelation.ANNOTATION, "$1", "+")
tl.append_event(re)
items = list(tl)
print("timeline:", [(int(i.get_kind()), i.get_body()) for i in items],
      [(r.get_key(), r.get_count(), r.get_mine()) for r in items[1].get_reactions()], items[1].get_read_by())
rooms = Lattice.RoomListModel.new()
rd = Lattice.RoomData.new("!a:example.org", "Room A")
rd.set_alias("#a:example.org")
rooms.update_room(rd)
comp = Lattice.ComposerCompletion.new()
comp.set_rooms(rooms)
cands = comp.complete("see #a", -1, 0)
print("completion:", [c.get_replacement() for c in cands])
print("applied:", Lattice.ComposerCompletion.apply("see #a", -1, cands.get_item(0)))
store = Lattice.DraftStore.new(None)
store.set("!a:example.org", "draft")
print("drafts:", store.list_rooms())
