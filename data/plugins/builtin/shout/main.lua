-- main.lua - shout: "!shout hello" is sent as "HELLO"
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- on_before_send() sees the text as the previous plugin in the chain
-- left it.  Return a string to replace it, nil to leave it alone, or
-- false (or call lattice.veto("why")) to stop the send.

function on_before_send(ev)
	local rest = string.match(ev.body, "^!shout%s+(.+)$")
	if rest == nil then
		return nil
	end
	return string.upper(rest)
end
