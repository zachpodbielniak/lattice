-- main.lua - feed: RSS and Atom headlines as widgets
--
-- Copyright (C) 2026 Zach Podbielniak
-- SPDX-License-Identifier: AGPL-3.0-or-later
--
-- on_widget(ev) draws one widget: ev.args is the placed widget's id and
-- ev.config.url its feed.  The feed must be on one of the sites in the
-- plugin's settings (the only sites the network permission reaches).
-- lattice.http_get() fetches it (at most 64 KiB: a longer feed is cut,
-- and the items before the cut are shown); lattice.feed_parse() reads
-- it into {title, truncated, items = {{title, link, time, summary}}};
-- lattice.widget_update() sends the widget its rows.

local asks = {}

local function message(instance, kind, text)
	lattice.widget_update(instance, { kind = kind, text = text })
end

-- whether @url is on one of the plugin's sites
local function allowed(url)
	local site = string.match(url, "^(https://[^/?#]+)")
	if site == nil then
		return false, nil
	end
	site = string.lower(site)
	for i = 1, 4 do
		local value = lattice.setting("site_" .. i)
		if value ~= nil and value ~= "" and string.lower(value) == site then
			return true, site
		end
	end
	return false, site
end

function on_widget(ev)
	local url = ev.config.url or ""
	if url == "" then
		message(ev.args, "empty", "Set the feed's address in the widget's settings")
		return nil
	end
	local ok, site = allowed(url)
	if not ok then
		message(ev.args, "error", "Add " .. (site or "the feed's site") ..
			" to the plugin's sites first (Preferences > Plugins > Feeds)")
		return nil
	end
	local id = lattice.http_get(url)
	asks[id] = {
		instance = ev.args,
		limit = tonumber(ev.config.limit) or 8,
		summaries = ev.config.summaries == "true",
	}
	return nil
end

function on_http_response(ev)
	local ask = asks[ev.name]
	asks[ev.name] = nil
	if ask == nil then
		return
	end
	if ev.args ~= "200" then
		message(ask.instance, "error", "The feed answered HTTP " .. ev.args)
		return
	end
	local feed, problem = lattice.feed_parse(ev.body)
	if feed == nil then
		message(ask.instance, "error", "Not a feed: " .. tostring(problem))
		return
	end
	local items = {}
	for _, it in ipairs(feed.items) do
		if #items >= ask.limit then
			break
		end
		local row = { title = it.title, icon = "application-rss+xml-symbolic" }
		if ask.summaries and it.summary ~= "" then
			row.subtitle = it.summary
		end
		if it.time > 0 then
			row.time = it.time
		end
		if it.link ~= "" then
			row.action = { type = "uri", uri = it.link }
		end
		table.insert(items, row)
	end
	if #items == 0 then
		message(ask.instance, "empty", "The feed has no items")
		return
	end
	local footer = feed.title
	if feed.truncated then
		footer = footer .. " (the first part of the feed)"
	end
	lattice.widget_update(ask.instance, { kind = "list", items = items, footer = footer })
end
