/* lattice.js - the web frontend's own script (served from 'self')
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Small on purpose: htmx does the requests and swaps, this file only
 *   - listens to /events (server-sent events) and asks htmx to refresh
 *     the room list, the open room's timeline or the security pane; the
 *     stream carries
 *     event names and room ids, never markup, and nothing is evaluated;
 *   - sends the composer on Enter (Shift+Enter is a new line);
 *   - keeps the timeline scrolled to the newest row while it was there;
 *   - opens links from messages in a new tab without an opener.
 * No inline script exists anywhere (the Content-Security-Policy forbids
 * it), so this file is the whole of the page's own code.
 */
(function () {
	"use strict";

	/* the room the chat pane shows, or null */
	function currentRoom() {
		var chat = document.getElementById("chat");
		return chat ? chat.getAttribute("data-room") : null;
	}

	/* asks htmx to re-fetch an element that listens for lattice-refresh */
	function refresh(id) {
		var el = document.getElementById(id);
		if (el && window.htmx) {
			window.htmx.trigger(el, "lattice-refresh");
		}
	}

	/* a gate (sign-in, passphrase, lock) is a whole page: reload it */
	function onRooms() {
		if (document.getElementById("gate")) {
			window.location.reload();
			return;
		}
		refresh("rooms");
	}

	function connect() {
		var source;

		if (!window.EventSource) {
			/* no server-sent events: poll instead */
			window.setInterval(function () { onRooms(); refresh("timeline"); refresh("security"); }, 5000);
			return;
		}
		source = new window.EventSource("/events");
		source.addEventListener("rooms", onRooms);
		source.addEventListener("timeline", function (event) {
			if (event.data === currentRoom()) {
				refresh("timeline");
			}
		});
		/* the security pane, when it is open (a verification moved on) */
		source.addEventListener("security", function () {
			refresh("security");
		});
		source.addEventListener("theme", function () {
			var link = document.getElementById("theme-css");
			if (link) {
				link.setAttribute("href", "/theme.css?" + Date.now());
			}
		});
	}

	/* the timeline follows the newest row when it was at the bottom */
	var stickToBottom = true;

	function timelineScroller() {
		return document.querySelector(".chat-body");
	}

	function scrollToEnd() {
		var scroller = timelineScroller();
		if (scroller && stickToBottom) {
			scroller.scrollTop = scroller.scrollHeight;
		}
	}

	function trackScroll() {
		var scroller = timelineScroller();
		if (scroller && !scroller.dataset.tracked) {
			scroller.dataset.tracked = "1";
			scroller.addEventListener("scroll", function () {
				stickToBottom = scroller.scrollHeight - scroller.scrollTop - scroller.clientHeight < 48;
			});
		}
	}

	/* links in messages: a new tab, no opener, no referrer */
	function fixLinks(root) {
		var links = (root || document).querySelectorAll(".content a[href]");
		var i;
		for (i = 0; i < links.length; i++) {
			links[i].setAttribute("target", "_blank");
			links[i].setAttribute("rel", "noopener noreferrer");
		}
	}

	document.addEventListener("keydown", function (event) {
		var target = event.target;
		if (target && target.id === "composer-text" && event.key === "Enter" &&
		    !event.shiftKey && !event.isComposing) {
			event.preventDefault();
			if (target.form && target.value.trim() !== "") {
				target.form.requestSubmit();
			}
		}
	});

	document.addEventListener("htmx:afterSettle", function (event) {
		trackScroll();
		fixLinks(event.target);
		if (event.target && (event.target.id === "chat" || event.target.id === "timeline")) {
			scrollToEnd();
		}
		/* the composer comes back after a send: keep typing */
		if (event.target && event.target.id === "composer") {
			var text = document.getElementById("composer-text");
			if (text) {
				text.focus();
			}
		}
	});

	document.addEventListener("DOMContentLoaded", function () {
		trackScroll();
		fixLinks(document);
		stickToBottom = true;
		scrollToEnd();
		connect();
	});
}());
