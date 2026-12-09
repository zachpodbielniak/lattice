-- main.lua - hello-lua: registers /hello
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- The chunk runs once when the plugin loads: that is the only time
-- lattice.register_command() is allowed.  /hello then calls on_command()
-- with an event table; the string it returns is shown to the user (it is
-- never sent to the room).

lattice.register_command("hello", "Say hello: /hello [name]")

function on_command(ev)
	local who = ev.args
	if who == nil or who == "" then
		who = "world"
	end
	return "Hello, " .. who .. "!"
end
