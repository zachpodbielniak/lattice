-- main.lua - reminder: /remind 10m text
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.set_timer(name, seconds) calls on_timer(ev) with ev.name once
-- the time is up (1 second to 24 hours, at most 16 timers).  Timers do
-- not survive a restart.
--
-- The "Upcoming reminders" widget lists the reminders still waiting.  The
-- plugin remembers the widgets it drew (on_widget's ev.args) and sends them
-- the new list with lattice.widget_update() whenever a reminder is added
-- or fires, so the widget is live without a timer of its own.

lattice.register_command("remind", "Remind me later: /remind 10m text (s, m or h)")

local texts = {}
local due = {}
local widgets = {}
local UNITS = { s = 1, m = 60, h = 3600 }

-- the waiting reminders as widget data, soonest first
local function upcoming()
	local items = {}
	for name, text in pairs(texts) do
		table.insert(items, { title = text, time = due[name], icon = "alarm-symbolic", badge = "waiting" })
	end
	table.sort(items, function(a, b) return a.time < b.time end)
	if #items == 0 then
		return { kind = "empty", text = "No reminders. /remind 10m stretch" }
	end
	return { kind = "list", items = items }
end

-- every widget drawn so far gets the new list
local function push()
	local data = upcoming()
	for instance, _ in pairs(widgets) do
		local ok = pcall(lattice.widget_update, instance, data)
		if not ok then
			widgets[instance] = nil
		end
	end
end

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
	-- first: it fails with 16 timers waiting, and then there is no reminder
	lattice.set_timer(name, seconds)
	texts[name] = text
	due[name] = os.time() + seconds
	push()
	return string.format("I'll remind you in %s%s: %s", amount, unit, text)
end

function on_timer(ev)
	local text = texts[ev.name]
	texts[ev.name] = nil
	due[ev.name] = nil
	if text ~= nil then
		lattice.notify("Reminder", text)
		push()
	end
end

function on_widget(ev)
	widgets[ev.args] = true
	lattice.widget_update(ev.args, upcoming())
	return nil
end
