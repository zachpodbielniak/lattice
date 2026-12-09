-- main.lua - glab-issue: /glab group/project#12
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.setting(key) reads this plugin's settings (Preferences >
-- Plugins, or /plugins): "host" is the GitLab to ask, "detail" how much to
-- show, "labels" ("true"/"false") whether to add the labels.
-- lattice.http_get() returns a request id at once; the answer arrives in
-- on_http_response(ev): ev.name = the id, ev.args = the HTTP status ("0"
-- when it failed), ev.body = the body (at most 64 KiB).  There is no JSON
-- library in the sandbox, so the fields are picked out by pattern.

lattice.register_command("glab", "Show a GitLab issue: /glab group/project#12")

local asked = {}

-- "group/sub/project" -> "group%2Fsub%2Fproject" (the API's project id)
local function encode(path)
	return (string.gsub(path, "[^%w%-%._~]", function(c)
		return string.format("%%%02X", string.byte(c))
	end))
end

function on_command(ev)
	local host = lattice.setting("host")
	if host == nil or host == "" then
		return "/glab: set the GitLab host first (Preferences > Plugins > GitLab issue)"
	end
	local project, number = string.match(ev.args or "", "^([%w%-%._/]+)#(%d+)$")
	if project == nil then
		return "Usage: /glab group/project#12"
	end
	local url = string.format("%s/api/v4/projects/%s/issues/%s", host, encode(project), number)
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
	local link = string.match(ev.body, '"web_url":"(.-)"') or ""
	local detail = lattice.setting("detail") or "title and state"
	local text = title
	if detail ~= "title" then
		text = text .. " [" .. state .. "]"
	end
	if detail == "title, state and link" and link ~= "" then
		text = text .. " " .. link
	end
	if lattice.setting("labels") == "true" then
		local labels = string.match(ev.body, '"labels":%[(.-)%]') or ""
		labels = string.gsub(labels, '"', "")
		if labels ~= "" then
			text = text .. " (" .. labels .. ")"
		end
	end
	lattice.notify(which, text)
end
