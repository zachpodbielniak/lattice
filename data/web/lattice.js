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
 *   - completion: sends the cursor (in characters) with the composer's
 *     text, Tab takes the first suggestion, Escape drops the list, and
 *     the cursor lands where the library put it;
 *   - keeps the timeline scrolled to the newest row while it was there,
 *     or scrolls to the message a pane was opened at (data-focus);
 *   - says what was read (POST /read) only when the newest message is in
 *     view on a visible page;
 *   - loads the page again when the gate (sign-in, passphrase, lock) is
 *     another one than the page shows ("gate");
 *   - appends the pieces of an AI answer ("ai-delta") as text, never
 *     markup;
 *   - copies a text box or an answer (buttons with data-copy);
 *   - opens links from messages in a new tab without an opener;
 *   - on a narrow page, shows the chat pane when something opened in it
 *     and the room list again after the back link.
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

	/* asks htmx to re-fetch an element that listens for lattice-refresh.  The
	 * security pane only where it is seen: a narrow page keeps it behind the
	 * room list, and fetching it counts as having seen the request in it */
	function refresh(id) {
		var el = document.getElementById(id);
		if (el && window.htmx && (id !== "security" || el.offsetParent !== null)) {
			window.htmx.trigger(el, "lattice-refresh");
		}
	}

	/* a gate (sign-in, passphrase, lock) is a whole page: load it again,
	 * but only when it is another one than this page shows, so what is
	 * typed into it stays */
	function onGate(state) {
		var shown = document.body.getAttribute("data-gate");
		if (shown !== null && state !== shown) {
			window.location.reload();
		}
	}

	function gated() {
		return document.getElementById("gate") !== null;
	}

	/* the room or thread, and its newest message, that was last reported read */
	var lastRead = null;

	/* the newest message is on a visible page: it was read */
	function reportRead() {
		var chat = document.getElementById("chat");
		var timeline = document.getElementById("timeline");
		var scroller = document.querySelector(".chat-body");
		var room = currentRoom();
		var thread;
		var rows;
		var i;
		var newest = "";
		var values;
		var key;

		if (!chat || !timeline || !scroller || !room || !window.htmx || gated() ||
		    document.visibilityState !== "visible" || chat.offsetParent === null || timeline.hasAttribute("data-window") ||
		    scroller.scrollHeight - scroller.scrollTop - scroller.clientHeight >= 48) {
			return;
		}
		rows = timeline.querySelectorAll("li[data-event]");
		for (i = rows.length - 1; i >= 0 && newest === ""; i--) {
			newest = rows[i].getAttribute("data-event");
		}
		thread = chat.getAttribute("data-thread");
		key = JSON.stringify([room, thread, newest]);
		if (key === lastRead) {
			return;
		}
		lastRead = key;
		values = {room: room};
		if (thread) {
			values.thread = thread;
		}
		window.htmx.ajax("POST", "/read", {source: document.body, target: document.body, swap: "none", values: values});
	}

	/* asks for every part again: what was told meanwhile did not get here */
	function refreshAll() {
		if (gated()) {
			return;
		}
		["rooms", "timeline", "pins", "security", "verify-ask", "dashboard", "room-info", "query-result", "ai"].forEach(refresh);
	}

	/* the stream of events, and whether it was open before */
	var source = null;
	var wasOpen = false;

	function connect() {
		if (!window.EventSource) {
			/* no server-sent events: poll instead */
			window.setInterval(function () {
				window.fetch("/gate", {credentials: "same-origin"}).then(function (answer) {
					return answer.ok ? answer.text() : null;
				}).then(function (state) {
					if (state !== null) {
						onGate(state);
					}
				}).catch(function () {
					/* lattice is away: the next one asks again */
				});
				refreshAll();
			}, 5000);
			return;
		}
		source = new window.EventSource("/events");
		/* open again after a break (lattice was restarted, or a phone stopped
		 * the page): the server does not repeat what it sent meanwhile */
		source.addEventListener("open", function () {
			if (wasOpen) {
				refreshAll();
			}
			wasOpen = true;
		});
		source.addEventListener("gate", function (event) {
			onGate(event.data);
		});
		source.addEventListener("rooms", function () {
			refresh("rooms");
		});
		/* the account has another picture */
		source.addEventListener("me", function () {
			refresh("tab-face");
		});
		source.addEventListener("timeline", function (event) {
			if (event.data === currentRoom()) {
				refresh("timeline");
				refresh("pins");
			}
		});
		/* a shown widget, the room info, the query pane, the AI pane moved on */
		source.addEventListener("widgets", function () {
			refresh("dashboard");
			refresh("room-info");
		});
		source.addEventListener("query", function () {
			refresh("query-result");
		});
		source.addEventListener("ai", function () {
			refresh("ai");
		});
		/* a plugin's media picker (/gif-search) opened or moved on: the
		 * chat pane shows it (only from the server, same origin) */
		source.addEventListener("picker", function () {
			var chat = document.getElementById("chat");
			if (chat && window.htmx) {
				var picker = document.getElementById("picker");
				var group = picker ? picker.querySelector(".picker-tab.selected") : null;
				var url = "/picker";
				if (group) {
					url += "?group=" + encodeURIComponent(group.textContent);
				}
				window.htmx.ajax("GET", url, {target: "#chat", swap: "outerHTML"});
			}
		});
		/* a piece of the answer being written: text, appended as text */
		source.addEventListener("ai-delta", function (event) {
			var pane = document.getElementById("ai");
			var answer = document.getElementById("ai-answer");
			if (pane && answer && pane.getAttribute("data-state") === "running") {
				answer.appendChild(document.createTextNode(event.data));
			}
		});
		/* the security pane, when it is open (a verification moved on) */
		source.addEventListener("security", function () {
			refresh("security");
			refresh("verify-ask");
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
		/* only a room's timeline sticks to its end; other panes start at the top */
		if (scroller && stickToBottom && scroller.querySelector("#timeline:not([data-window])")) {
			scroller.scrollTop = scroller.scrollHeight;
		}
	}

	function trackScroll() {
		var scroller = timelineScroller();
		if (scroller && !scroller.dataset.tracked) {
			scroller.dataset.tracked = "1";
			scroller.addEventListener("scroll", function () {
				stickToBottom = scroller.scrollHeight - scroller.scrollTop - scroller.clientHeight < 48;
				if (stickToBottom) {
					reportRead();
				}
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

	/* the composer's cursor in characters (code points), as the library counts */
	function cursorChars(text) {
		return Array.from(text.value.slice(0, text.selectionStart)).length;
	}

	/* puts the cursor at @chars code points into the text */
	function placeCursor(text, chars) {
		var units = Array.from(text.value).slice(0, chars).join("").length;
		text.setSelectionRange(units, units);
	}

	function clearCompletion() {
		var box = document.getElementById("completion");
		if (box) {
			box.textContent = "";
		}
	}

	/* scrolls to the row of the message the chat pane was opened at */
	function focusEvent() {
		var chat = document.getElementById("chat");
		var wanted = chat ? chat.getAttribute("data-focus") : null;
		var rows;
		var i;
		if (!wanted) {
			return false;
		}
		chat.removeAttribute("data-focus");
		rows = chat.querySelectorAll("li[data-event]");
		for (i = 0; i < rows.length; i++) {
			if (rows[i].getAttribute("data-event") === wanted) {
				rows[i].classList.add("focused");
				rows[i].scrollIntoView({ block: "center" });
				stickToBottom = false;
				return true;
			}
		}
		return false;
	}

	/* Copy: the text of the element a button names (data-copy) */
	function copyFrom(id) {
		var el = document.getElementById(id);
		var text;
		if (!el) {
			return;
		}
		text = (el.value !== undefined && el.tagName === "TEXTAREA") ? el.value : el.textContent;
		if (navigator.clipboard && navigator.clipboard.writeText) {
			navigator.clipboard.writeText(text);
		} else if (el.select) {
			el.select();
			document.execCommand("copy");
		}
	}

	/* a narrow page shows the room list or the chat pane (lattice.css) */
	function showChat(open) {
		var app = document.getElementById("app");
		if (app) {
			app.classList.toggle("chat-open", open);
			if (open) {
				refresh("security");
			}
		}
	}

	/* a touch keyboard has no Shift+Enter to explain */
	function shortHint() {
		var text = document.getElementById("composer-text");
		if (text && window.matchMedia("(pointer: coarse)").matches) {
			text.setAttribute("placeholder", "Message");
		}
	}

	/* a picture that cannot be loaded: the initial under it shows again */
	document.addEventListener("error", function (event) {
		var image = event.target;
		if (image && image.matches && image.matches(".avatar img")) {
			image.remove();
		}
	}, true);

	document.addEventListener("click", function (event) {
		var back = event.target && event.target.closest ? event.target.closest("#to-rooms, .tab-chats") : null;
		if (back) {
			event.preventDefault();
			showChat(false);
			window.history.replaceState(null, "", "/");
		}
	});

	document.addEventListener("click", function (event) {
		var button = event.target && event.target.closest ? event.target.closest("[data-copy]") : null;
		if (button) {
			event.preventDefault();
			copyFrom(button.getAttribute("data-copy"));
			button.textContent = "Copied";
		}
	});

	/* a sent file: the picker empties for the next one; refused, it stays */
	document.addEventListener("htmx:afterRequest", function (event) {
		var form = event.detail && event.detail.elt;
		if (form && form.id === "upload" && event.detail.successful &&
		    !document.querySelector("#upload-notice:not(:empty)")) {
			form.reset();
		}
	});

	/* every request that carries the composer's text also carries its cursor */
	document.addEventListener("htmx:configRequest", function (event) {
		var text = document.getElementById("composer-text");
		if (text && Object.prototype.hasOwnProperty.call(event.detail.parameters, "body")) {
			event.detail.parameters.cursor = String(cursorChars(text));
		}
	});

	document.addEventListener("keydown", function (event) {
		var target = event.target;
		var first;
		/* Tab takes the first suggestion, Escape drops the list */
		if (target && target.id === "composer-text" && (event.key === "Tab" || event.key === "Escape")) {
			first = document.querySelector("#completion .suggestion");
			if (first && event.key === "Tab" && !event.shiftKey) {
				event.preventDefault();
				first.click();
				return;
			}
			if (first && event.key === "Escape") {
				event.preventDefault();
				clearCompletion();
				return;
			}
		}
		if (target && target.id === "composer-text" && event.key === "Enter" &&
		    !event.shiftKey && !event.isComposing) {
			event.preventDefault();
			if (target.form && target.value.trim() !== "") {
				target.form.requestSubmit();
			}
		}
	});

	document.addEventListener("htmx:afterSettle", function (event) {
		if (event.target && event.target.id === "chat") {
			showChat(true);
			stickToBottom = true;
		}
		shortHint();
		trackScroll();
		fixLinks(event.target);
		if (event.target && (event.target.id === "chat" || event.target.id === "timeline")) {
			if (!focusEvent()) {
				scrollToEnd();
			}
			reportRead();
		}
		/* the composer comes back after a send: keep typing */
		if (event.target && event.target.id === "composer") {
			var text = document.getElementById("composer-text");
			if (text) {
				text.focus();
				/* after a completion: the cursor goes where the library said */
				if (text.dataset.cursor !== undefined) {
					placeCursor(text, parseInt(text.dataset.cursor, 10));
				}
			}
		}
	});

	/* what is round the page (a phone's status bar, the iOS app) takes its colour */
	function tellColour() {
		var meta = document.querySelector("meta[name=theme-color]");
		if (!meta) {
			meta = document.createElement("meta");
			meta.setAttribute("name", "theme-color");
			document.head.appendChild(meta);
		}
		meta.setAttribute("content", window.getComputedStyle(document.body).backgroundColor);
	}

	/* another theme has been loaded */
	document.addEventListener("load", function (event) {
		if (event.target && event.target.id === "theme-css") {
			tellColour();
		}
	}, true);
	if (window.matchMedia) {
		window.matchMedia("(prefers-color-scheme: dark)").addEventListener("change", tellColour);
	}

	document.addEventListener("DOMContentLoaded", function () {
		tellColour();
		shortHint();
		trackScroll();
		fixLinks(document);
		stickToBottom = true;
		scrollToEnd();
		connect();
		reportRead();
	});

	/* back at a tab that was hidden: what came meanwhile is seen now; a
	 * stream that the browser gave up is opened again */
	document.addEventListener("visibilitychange", function () {
		if (document.visibilityState === "visible" && source !== null &&
		    source.readyState === window.EventSource.CLOSED) {
			connect();
		}
		reportRead();
	});
}());
