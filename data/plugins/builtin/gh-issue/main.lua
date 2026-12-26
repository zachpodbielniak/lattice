-- main.lua - gh-issue: /gh owner/repo#12
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- lattice.setting(key) reads this plugin's settings (Preferences >
-- Plugins, or /plugins): "host" is the GitHub to ask, "detail" how much
-- to show, "labels" ("true"/"false") whether to add the labels.
-- lattice.http_get() returns a request id at once; the answer arrives in
-- on_http_response(ev): ev.name = the id, ev.args = the HTTP status ("0"
-- when it failed), ev.body = the body (at most 64 KiB), read with
-- lattice.json_decode().

lattice.register_command("gh", "Show a GitHub issue: /gh owner/repo#12")

local asked = {}

function on_command(ev)
	local host = lattice.setting("host")
	if host == nil or host == "" then
		return "/gh: set the GitHub API host first (Preferences > Plugins > GitHub issue)"
	end
	local owner, repo, number = string.match(ev.args or "", "^([%w%-%._]+)/([%w%-%._]+)#(%d+)$")
	if owner == nil then
		return "Usage: /gh owner/repo#12"
	end
	-- api.github.com serves the API at its root; an Enterprise host at /api/v3
	local base = host
	if host ~= "https://api.github.com" then
		base = host .. "/api/v3"
	end
	local id = lattice.http_get(string.format("%s/repos/%s/%s/issues/%s", base, owner, repo, number))
	asked[id] = owner .. "/" .. repo .. "#" .. number
	return "Looking up " .. asked[id] .. " ..."
end

-- what an HTTP status means for the reader: the token, the spelling
local function http_hint(status, body)
	if status == "401" then
		return "the server refused the access token (check it in the plugin's settings)"
	elseif status == "403" then
		return "forbidden: the token cannot read this repository, or the server is rate limiting"
	elseif status == "404" then
		return "not found: check the spelling; a private repository needs an access token in the plugin's settings"
	elseif status == "422" then
		-- a search of a repository that is not there, or not to be seen
		return "not found, or not readable without an access token that covers it"
	elseif status == "0" then
		-- lattice's own reason about the token (none saved, its store
		-- locked) is shown; a network error stays generic
		if body ~= nil and string.find(body, "token", 1, true) ~= nil then
			return body
		end
		return "no answer from the server"
	end
	return "HTTP " .. status .. " from the server"
end

local function command_response(ev)
	local which = asked[ev.name] or "issue"
	asked[ev.name] = nil
	if ev.args ~= "200" then
		lattice.notify(which, http_hint(ev.args, ev.body))
		return
	end
	-- decoded, not matched by pattern: labels, a milestone and people have
	-- a "state" and a "title" of their own, before the issue's
	local issue = lattice.json_decode(ev.body)
	if type(issue) ~= "table" then
		lattice.notify(which, "the answer was too long to read (64 KiB), or not JSON")
		return
	end
	local title = tostring(issue.title or "?")
	local state = tostring(issue.state or "?")
	local link = tostring(issue.html_url or "")
	local detail = lattice.setting("detail") or "title and state"
	local text = title
	if detail ~= "title" then
		text = text .. " [" .. state .. "]"
	end
	if detail == "title, state and link" and link ~= "" then
		text = text .. " " .. link
	end
	if lattice.setting("labels") == "true" and type(issue.labels) == "table" then
		local names = {}
		for _, label in ipairs(issue.labels) do
			if type(label) == "table" then
				label = label.name
			end
			names[#names + 1] = tostring(label or "?")
		end
		if #names > 0 then
			text = text .. " (" .. table.concat(names, ", ") .. ")"
		end
	end
	lattice.notify(which, text)
end

-- ── widgets ─────────────────────────────────────────────────────────────
--
-- The widgets (turn the plugin on and allow "widgets" and "network"):
-- open issues, pull requests and workflow runs of one project.  on_widget(ev) is called to draw one:
-- ev.name = the widget ("issues", ...), ev.args = the placed widget's id,
-- ev.config = its settings.  It asks the API and returns nothing; the
-- answer arrives in on_http_response, which sends the widget its data with
-- lattice.widget_update(instance, data).  A private project
-- needs the access token setting: lattice adds it to requests for the host
-- itself (from its secret store); the plugin never sees it.

local widget_asks = {}

local function widget_text(kind, text)
	return { kind = kind, text = text }
end

local function plural(n, one, many)
	if n == 1 then
		return one
	end
	return many
end

-- the rows of an issue or merge request list
local function list_rows(list, what, project, number_key)
	local items = {}
	for _, it in ipairs(list) do
		local labels = ""
		if type(it.labels) == "table" and #it.labels > 0 then
			local names = {}
			for _, l in ipairs(it.labels) do
				if type(l) == "table" then
					table.insert(names, l.name or "")
				else
					table.insert(names, tostring(l))
				end
			end
			labels = " · " .. table.concat(names, ", ")
		end
		local author = ""
		if type(it.author) == "table" then
			author = it.author.name or it.author.username or ""
		elseif type(it.user) == "table" then
			author = it.user.login or ""
		end
		local url = it.web_url or it.html_url
		local row = {
			title = "#" .. tostring(it[number_key] or "?") .. " " .. tostring(it.title or ""),
			subtitle = author .. labels,
			badge = it.state,
			time = it.updated_at,
			icon = what == "issues" and "emblem-important-symbolic" or "mail-forward-symbolic",
		}
		if type(url) == "string" then
			row.action = { type = "uri", uri = url }
		end
		table.insert(items, row)
	end
	if #items == 0 then
		return widget_text("empty", "No " .. (what == "issues" and "issues" or "merge requests") .. " here")
	end
	return { kind = "list", items = items, footer = project }
end

-- a pipeline or run status as an icon
local function status_icon(status)
	if status == "success" then
		return "emblem-ok-symbolic"
	elseif status == "failed" or status == "failure" then
		return "dialog-error-symbolic"
	elseif status == "running" or status == "in_progress" then
		return "media-playback-start-symbolic"
	end
	return "content-loading-symbolic"
end

-- an answer for a widget: its data, sent with lattice.widget_update
local function widget_answer(ask, ev)
	if ev.args ~= "200" then
		lattice.widget_update(ask.instance, widget_text("error",
			http_hint(ev.args, ev.body)))
		return
	end
	local answer = lattice.json_decode(ev.body)
	if answer == nil then
		lattice.widget_update(ask.instance, widget_text("error",
			"The answer was too long to read (64 KiB); show fewer rows"))
		return
	end
	lattice.widget_update(ask.instance, ask.build(answer))
end

function on_widget(ev)
	local host = lattice.setting("host")
	if host == nil or host == "" then
		lattice.widget_update(ev.args, widget_text("error",
			"Set the GitHub API host first (Preferences > Plugins > GitHub issue)"))
		return nil
	end
	local owner, repo = string.match(ev.config.repository or "", "^([%w%-%._]+)/([%w%-%._]+)$")
	if owner == nil then
		lattice.widget_update(ev.args, widget_text("empty", "Set the repository (owner/repo) in the widget's settings"))
		return nil
	end
	local base = host
	if host ~= "https://api.github.com" then
		base = host .. "/api/v3"
	end
	local api = base
	base = string.format("%s/repos/%s/%s", base, owner, repo)
	local limit = tonumber(ev.config.limit) or 5
	local state = ev.config.state or "open"
	local project = owner .. "/" .. repo
	local ask = { instance = ev.args }
	local url
	if ev.name == "issues" then
		-- searched, not listed: /repos/.../issues holds pull requests too, and
		-- leaving them out of an answer of @limit entries leaves too few (asking
		-- for many more would pass the 64 KiB a plugin reads of an answer)
		local query = "repo:" .. project .. "%20is:issue"
		if state ~= "all" then
			query = query .. "%20state:" .. state
		end
		url = string.format("%s/search/issues?q=%s&per_page=%d&sort=updated", api, query, limit)
		ask.build = function(answer) return list_rows(answer.items or {}, "issues", project, "number") end
	elseif ev.name == "pull_requests" then
		url = string.format("%s/pulls?state=%s&per_page=%d&sort=updated", base, state, limit)
		ask.build = function(list) return list_rows(list, "pull_requests", project, "number") end
	else
		url = string.format("%s/actions/runs?per_page=%d", base, limit)
		ask.build = function(answer)
			local items = {}
			for _, r in ipairs(answer.workflow_runs or {}) do
				local status = r.conclusion or r.status
				local row = {
					title = tostring(r.name or "run") .. " #" .. tostring(r.run_number or "?"),
					subtitle = tostring(r.head_branch or ""),
					badge = status,
					time = r.updated_at,
					icon = status_icon(status),
				}
				if type(r.html_url) == "string" then
					row.action = { type = "uri", uri = r.html_url }
				end
				table.insert(items, row)
			end
			if #items == 0 then
				return widget_text("empty", "No workflow runs yet")
			end
			return { kind = "list", items = items, footer = project }
		end
	end
	widget_asks[lattice.http_get(url)] = ask
	return nil
end

function on_http_response(ev)
	local ask = widget_asks[ev.name]
	if ask ~= nil then
		widget_asks[ev.name] = nil
		widget_answer(ask, ev)
		return
	end
	command_response(ev)
end
