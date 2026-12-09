-- main.lua - gitlab-issue: /issue group/project#12
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.http_get() returns a request id at once; the answer arrives in
-- on_http_response(ev): ev.name = the id, ev.args = the HTTP status ("0"
-- when it failed), ev.body = the body (at most 64 KiB).  There is no JSON
-- library in the sandbox, so the two fields are picked out by pattern.

lattice.register_command("issue", "Show a gitlab.com issue: /issue group/project#12")

local asked = {}

-- "group/sub/project" -> "group%2Fsub%2Fproject" (the API's project id)
local function encode(path)
	return (string.gsub(path, "[^%w%-%._~]", function(c)
		return string.format("%%%02X", string.byte(c))
	end))
end

function on_command(ev)
	local project, number = string.match(ev.args or "", "^([%w%-%._/]+)#(%d+)$")
	if project == nil then
		return "Usage: /issue group/project#12"
	end
	local url = string.format("https://gitlab.com/api/v4/projects/%s/issues/%s", encode(project), number)
	local id = lattice.http_get(url)
	asked[id] = project .. "#" .. number
	return "Looking up " .. asked[id] .. " ..."
end

function on_http_response(ev)
	local which = asked[ev.name] or "issue"
	asked[ev.name] = nil
	if ev.args ~= "200" then
		lattice.notify(which, "not found (HTTP " .. ev.args .. ")")
		return
	end
	local title = string.match(ev.body, '"title":"(.-)","') or "?"
	local state = string.match(ev.body, '"state":"(%a+)"') or "?"
	lattice.notify(which, title .. " [" .. state .. "]")
end
