-- main.lua - reminder: /remind 10m text
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.set_timer(name, seconds) calls on_timer(ev) with ev.name once
-- the time is up (1 second to 24 hours, at most 16 timers).  Timers do
-- not survive a restart.

lattice.register_command("remind", "Remind me later: /remind 10m text (s, m or h)")

local texts = {}
local UNITS = { s = 1, m = 60, h = 3600 }

function on_command(ev)
	local amount, unit, text = string.match(ev.args or "", "^(%d+)([smh])%s+(.+)$")
	if amount == nil then
		return "Usage: /remind 10m text"
	end
	local seconds = tonumber(amount) * UNITS[unit]
	if seconds < 1 or seconds > 86400 then
		return "Between 1s and 24h, please."
	end
	local count = tonumber(lattice.storage_get("count") or "0") + 1
	lattice.storage_set("count", tostring(count))
	local name = "r" .. count
	texts[name] = text
	lattice.set_timer(name, seconds)
	return string.format("I'll remind you in %s%s: %s", amount, unit, text)
end

function on_timer(ev)
	local text = texts[ev.name]
	texts[ev.name] = nil
	if text ~= nil then
		lattice.notify("Reminder", text)
	end
end
