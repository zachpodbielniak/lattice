-- main.lua - org-capture: /capture text -> an org TODO in your inbox
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- File calls never block: lattice.file_append() returns an id at once
-- and the result arrives later in on_file_result(ev) (ev.name = the id,
-- ev.args = "ok" or "error", ev.body = what went wrong).  The path must
-- be inside a files: entry of plugin.yaml; anything else is refused.

local INBOX = "~/Documents/notes/00_inbox/lattice.org"

lattice.register_command("capture", "Add a TODO to your org inbox: /capture text")

-- capture ids waiting for their result, and what they captured
local pending = {}

function on_command(ev)
	local text = ev.args or ""
	if text == "" then
		return "Usage: /capture text"
	end
	-- one heading, with an inactive timestamp in org syntax
	local entry = string.format("* TODO %s\n  [%s]\n", text, os.date("%Y-%m-%d %a %H:%M"))
	local id = lattice.file_append(INBOX, entry)
	pending[id] = text
	return "Capturing: " .. text
end

function on_file_result(ev)
	local text = pending[ev.name]
	pending[ev.name] = nil
	if ev.args == "ok" then
		lattice.notify("Captured", text or "")
	else
		lattice.notify("Capture failed", ev.body)
	end
end
