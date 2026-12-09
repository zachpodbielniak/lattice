-- main.lua - fj-issue: /fj owner/repo#12
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.setting(key) reads this plugin's settings (Preferences >
-- Plugins, or /plugins): "host" is the Forgejo to ask, "detail" how much
-- to show, "labels" ("true"/"false") whether to add the labels.
-- lattice.http_get() returns a request id at once; the answer arrives in
-- on_http_response(ev): ev.name = the id, ev.args = the HTTP status ("0"
-- when it failed), ev.body = the body (at most 64 KiB).  There is no JSON
-- library in the sandbox, so the fields are picked out by pattern.

lattice.register_command("fj", "Show a Forgejo issue: /fj owner/repo#12")

local asked = {}

function on_command(ev)
	local host = lattice.setting("host")
	if host == nil or host == "" then
		return "/fj: set the Forgejo host first (Preferences > Plugins > Forgejo issue)"
	end
	local owner, repo, number = string.match(ev.args or "", "^([%w%-%._]+)/([%w%-%._]+)#(%d+)$")
	if owner == nil then
		return "Usage: /fj owner/repo#12"
	end
	local id = lattice.http_get(string.format("%s/api/v1/repos/%s/%s/issues/%s", host, owner, repo, number))
	asked[id] = owner .. "/" .. repo .. "#" .. number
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
	local link = string.match(ev.body, '"html_url":"(.-)"') or ""
	local detail = lattice.setting("detail") or "title and state"
	local text = title
	if detail ~= "title" then
		text = text .. " [" .. state .. "]"
	end
	if detail == "title, state and link" and link ~= "" then
		text = text .. " " .. link
	end
	if lattice.setting("labels") == "true" then
		local names = {}
		local labels = string.match(ev.body, '"labels":%[(.-)%]') or ""
		for name in string.gmatch(labels, '"name":"(.-)"') do
			names[#names + 1] = name
		end
		if #names > 0 then
			text = text .. " (" .. table.concat(names, ", ") .. ")"
		end
	end
	lattice.notify(which, text)
end
