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
