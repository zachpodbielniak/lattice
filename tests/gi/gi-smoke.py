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

# M4: the plugin manager and sticker store through the typelib (GListModel
# returns, out strings, enums); no plugin is on the scratch search path.
plugins = app.get_plugins()
plugins.set_search_path([])
plugins.load_all()
print("plugins:", plugins.get_plugins().get_n_items(), "| lua:", Lattice.PluginRuntime.is_supported("lua"),
      "| tallow:", Lattice.PluginRuntime.is_supported("tallow"))
ok, text, reason = plugins.run_before_send("!r:example.org", "hi")
print("before_send:", ok, text, reason)
pack = Lattice.StickerPack.new_from_msc2545_json("room",
    '{"pack":{"display_name":"P"},"images":{"wave":{"url":"mxc://h/w1"},"bad":{"url":"https://x/y"}}}')
print("pack:", pack.get_display_name(), [s.get_shortcode() for s in pack.get_stickers()],
      "| warnings:", len(pack.get_warnings()))
store = app.get_stickers()
store.add_pack(pack)
hits = store.search("wa", Lattice.StickerUsage.NONE, 0)
print("search:", [s.get_shortcode() for s in hits])
print("json:", pack.to_msc2545_json())

# the shipped example plugins, loaded and run from a binding
c2 = Lattice.Config.new()
c2.set_string_list("plugins.grants", ["hello-lua:commands", "hello-tallow:commands"])
m = Lattice.PluginManager.new(c2)
m.set_search_path(["data/plugins/examples"])
m.load_all()
print("examples:", [(p.get_id(), p.get_state().value_nick) for p in m.get_plugins()])
print("commands:", m.list_commands(), "->", m.run_command("!r:example.org", "/hello gi"))
