/* lattice-config-schema.c - every configuration option lattice knows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Adding an option is one row here.  Then run `make config-files` to
 * regenerate data/default-config.yaml and docs/configuration/options.org;
 * test-config-schema fails until you do, so the shipped default config
 * can never fall out of sync with what the program reads.
 *
 * Rows are ordered as they render: a section row precedes its children,
 * and children are contiguous.  Secrets (tokens, passwords, keys) are
 * never config options: they live in the secret store.
 */

#include "lattice.h"

#include <string.h>
#include <stdlib.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

/* the iOS app starts in the colours of its icon and its sign-in screen */
#if defined(__APPLE__) && TARGET_OS_IPHONE
#define DEFAULT_THEME "catppuccin-mocha"
#else
#define DEFAULT_THEME "system"
#endif

#define S  LATTICE_CONFIG_TYPE_SECTION
#define B  LATTICE_CONFIG_TYPE_BOOLEAN
#define I  LATTICE_CONFIG_TYPE_INT
#define T  LATTICE_CONFIG_TYPE_STRING
#define E  LATTICE_CONFIG_TYPE_ENUM
#define L  LATTICE_CONFIG_TYPE_STRING_LIST
#define NF LATTICE_CONFIG_FLAG_NONE
#define CM LATTICE_CONFIG_FLAG_COMMENTED
#define RS LATTICE_CONFIG_FLAG_RESTART
#define SC LATTICE_CONFIG_FLAG_SECURITY
#define DY LATTICE_CONFIG_FLAG_DYNAMIC
#define MC LATTICE_CONFIG_FLAG_MACOS

static const LatticeConfigOption schema[] = {
	/* ── ui ─────────────────────────────────────────────────────────── */
	{ "ui", S, NF, NULL, NULL, 0, 0, NULL,
	  "User interface settings shared by every backend." },
	{ "ui.backend", E, RS, "gtk4", "gtk4|gtk|tui|web|htmx|libregnum|lrg", 0, 0, NULL,
	  "Frontend started when --backend is not given. `gtk` is an alias of `gtk4`; `htmx` is an alias of `web` (the browser frontend, see `web`).\n"
	  "Precedence: --backend, then $LATTICE_BACKEND, then this option.\n"
	  "When this is left at the default and no display is available, lattice falls back to `tui` with a notice." },
	{ "ui.theme", T, NF, DEFAULT_THEME, NULL, 0, 0, NULL,
	  "Colour theme nick. Built in: system, light, dark, catppuccin-mocha, catppuccin-latte, gruvbox-dark, nord.\n"
	  "User themes are *.css files in ~/.config/lattice/themes/; the file name (without .css) is the nick.\n"
	  "The same theme colours both the GTK and the terminal backend." },
	{ "ui.font", T, CM, "", NULL, 0, 0, "Inter 11",
	  "Interface font as a Pango description. Empty uses the desktop font." },
	{ "ui.monospace_font", T, CM, "", NULL, 0, 0, "JetBrains Mono 10",
	  "Font for code blocks and inline code. Empty uses the desktop monospace font." },
	{ "ui.code_style", E, NF, "theme", "theme|plain|slack|claude-code", 0, 0, NULL,
	  "How inline code and code blocks in messages look (GTK, terminal, web): theme puts inline code "
	  "on a pill and blocks in a box, all in the colours of ui.theme; plain is the code font alone; slack "
	  "writes inline code red (orange on dark) in a bordered pill and puts blocks in a box; claude-code puts inline code "
	  "on a grey pill and blocks in a rounded box." },
	{ "ui.corporate_code_style", B, NF, "false", NULL, 0, 0, NULL,
	  "Inline code in red or orange whatever your theme says, as in that app your employer pays for. The same as "
	  "ui.code_style: slack, which it overrides. Off, your own theme decides, as it should." },
	{ "ui.chat_width", I, NF, "0", NULL, 0, 4000, NULL,
	  "Width of the message column (GTK and libregnum): 0 follows the window (ui.chat_fill of the conversation's width); "
	  "a number is a fixed maximum in pixels (at least 360), wider windows centre it." },
	{ "ui.zoom", I, NF, "100", NULL, 50, 300, NULL,
	  "Zoom of the GTK window in percent: text, icons and avatars, the room list as well as the messages "
	  "(Ctrl+= in, Ctrl+- out, Ctrl+0 back to 100)." },
	{ "ui.keymap", E, NF, "none", "none|doom|emacs|vim", 0, 0, NULL,
	  "The style of keys (GTK and terminal): none is a desktop application's usual shortcuts and nothing else "
	  "(Ctrl+F searches the room, Ctrl+Shift+F every room, Ctrl+Shift+P runs any command, F1 lists the keys); "
	  "doom is vim navigation out of the composer with Emacs chords everywhere (C-x C-f, C-x b, C-x C-s, M-x, "
	  "C-c C-c) and a SPC leader; emacs is the chords without modes; vim is navigation only. Half-typed chords "
	  "list what may follow at the bottom of the window." },
	{ "ui.tab_width", I, NF, "4", NULL, 1, 16, NULL,
	  "How many columns a tab advances in messages and code blocks (GTK, terminal, web, libregnum). The text keeps its tabs: "
	  "copying gives them back." },
	{ "ui.window_buttons", E, NF, "auto", "auto|show|hide", 0, 0, NULL,
	  "The window's minimize, maximize and close buttons (GTK), and lattice's own title bar on desktops that draw none (libregnum): auto hides them under a tiling window manager "
	  "(gowl, cmacs --gowl, sway, Hyprland, niri, river, i3, ...), which places and closes windows from the "
	  "keyboard, and shows them everywhere else; show and hide say so outright." },
	{ "ui.tile_layout", E, NF, "columns", "columns|rows|grid|main", 0, 0, NULL,
	  "How rooms opened side by side are tiled (GTK): columns, rows, a grid, or one main pane with the rest "
	  "stacked beside it (Ctrl+Alt+L for the next)." },
	{ "ui.chat_fill", I, NF, "90", NULL, 40, 100, NULL,
	  "With ui.chat_width 0: how much of the conversation's width the message column takes, in percent (GTK)." },
	{ "ui.sidebar_width", I, NF, "0", NULL, 0, 2000, NULL,
	  "Width of the room list (GTK) in pixels at 100 % text size: 0 follows the window (a quarter of it, 300 to 400). "
	  "Dragging the list's edge sets it and a double click there goes back to 0; a list too wide for the window "
	  "gives way to the conversation." },
	{ "ui.message_spacing", I, NF, "12", NULL, 0, 64, NULL,
	  "Vertical space between message groups, in pixels (GTK) or blank lines / 6 (TUI)." },
	{ "ui.compact", B, NF, "false", NULL, 0, 0, NULL,
	  "IRC-style compact layout: no bubbles, sender on every line." },
	{ "ui.show_avatars", B, NF, "true", NULL, 0, 0, NULL,
	  "Show avatars beside messages and in the room list." },
	{ "ui.time_format", E, NF, "24h", "24h|12h", 0, 0, NULL,
	  "Clock format for message timestamps." },
	{ "ui.show_read_receipts", B, NF, "true", NULL, 0, 0, NULL,
	  "Show who has read up to each message." },
	{ "ui.show_typing", B, NF, "true", NULL, 0, 0, NULL,
	  "Show typing notifications from other users." },
	{ "ui.show_hidden_events", B, NF, "false", NULL, 0, 0, NULL,
	  "Show state events and events lattice cannot render (as their type)." },
	{ "ui.thread_replies_in_timeline", B, NF, "false", NULL, 0, 0, NULL,
	  "Also show thread replies in the room's main timeline. Off: they appear only in the thread view, with a summary under the root message." },
	{ "ui.animations", B, NF, "true", NULL, 0, 0, NULL,
	  "Enable interface animations (GTK and libregnum)." },
	{ "ui.scroll_speed", I, NF, "100", NULL, 25, 400, NULL,
	  "How far one notch of a mouse wheel scrolls, in percent (GTK, terminal and libregnum). 100 moves a tall transcript "
	  "about 1.6 times GTK's own step (three lines in a terminal); turning the wheel quickly goes further. In GTK "
	  "a notch glides instead of jumping while ui.animations is on. Touchpads scroll as far as the fingers move "
	  "and are not changed by this." },
	{ "ui.gif_autoplay", E, NF, "always", "always|hover|click|never", 0, 0, NULL,
	  "Animated images (GIF, animated WebP and PNG) in the timeline: `always` plays them, looping; `hover` while "
	  "the pointer is over one; `click` shows a play badge and plays on a click; `never` shows the first frame. "
	  "The image viewer always plays. With ui.animations off (or the desktop's animations off) `always` and "
	  "`hover` act as `click`. GTK plays them; the web page plays them under `always`; the terminal shows the "
	  "first frame (docs/media/index.org)." },
	{ "ui.emoji_preview_size", I, NF, "96", NULL, 0, 256, NULL,
	  "How large an emoji is shown while the pointer is over a reaction, or over a custom emoji in a message, in "
	  "pixels at 100 % text size (GTK). 0 shows only its name." },
	{ "ui.start_page", E, NF, "dashboard", "dashboard|first-room", 0, 0, NULL,
	  "What lattice shows at start: `dashboard` (the home screen of widgets; see docs/widgets/dashboard.org) or "
	  "`first-room` (the first room of the list)." },
	{ "ui.tray", B, SC, "false", NULL, 0, 0, NULL,
	  "Show an icon with the unread count in the desktop's tray, on macOS in the menu bar (GTK). A Linux desktop "
	  "needs a tray: KDE has one, GNOME with the AppIndicator extension. The count stays away while the app is locked. Turning it on asks "
	  "first: the unread total, encrypted rooms included, is then readable by who sees the screen, and on Linux "
	  "by the panel and any program on the session bus, whatever notifications.show_content says." },
	{ "ui.share_rooms", B, NF, "true", NULL, 0, 0, NULL,
	  "Offer the rooms you wrote in last in Android's share sheet, and on a long press on lattice's icon (GTK on "
	  "Android). Android then keeps the names and pictures of up to eight rooms outside of lattice, and shows them "
	  "while lattice is locked too. Off, lattice asks for the room after you chose it in the share sheet." },
	{ "ui.background", B, NF, "true", NULL, 0, 0, NULL,
	  "Stay connected while lattice is not on the screen, so that messages arrive and are notified at once (GTK on "
	  "Android). Android shows a quiet notification meanwhile, and it takes some battery. After the phone was "
	  "switched off, or Android ended lattice, open it once. Off, messages come in when you open lattice." },
	{ "ui.close_to_tray", B, NF, "false", NULL, 0, 0, NULL,
	  "Closing the window hides it and lattice keeps running, as long as its tray icon is shown (ui.tray); "
	  "without one, closing quits (GTK). Ctrl+Q (Cmd+Q on macOS) and Quit in the icon's menu always quit." },
	{ "ui.tui", S, NF, NULL, NULL, 0, 0, NULL,
	  "Terminal backend settings." },
	{ "ui.tui.keymap", E, NF, "vi", "vi|emacs", 0, 0, NULL,
	  "Replaced by ui.keymap (the terminal is modal for doom and vim, always typing for emacs and none); still "
	  "read when ui.keymap is not in the file and this one is." },
	{ "ui.tui.images", E, NF, "auto", "auto|kitty|sixel|none", 0, 0, NULL,
	  "Inline image protocol. `auto` detects kitty or sixel support and falls back to `none`." },
	{ "ui.tui.mouse", B, NF, "true", NULL, 0, 0, NULL,
	  "Enable mouse selection and scrolling." },
	{ "ui.tui.room_list_width", I, NF, "28", NULL, 12, 80, NULL,
	  "Width of the room list pane in columns." },
	{ "ui.tui.room_info_width", I, NF, "36", NULL, 24, 80, NULL,
	  "Width of the room info column (I) in columns. A terminal narrower than the room list, this column and 40 "
	  "columns of conversation shows the room info full screen instead." },

	/* ── composer ───────────────────────────────────────────────────── */
	{ "composer", S, NF, NULL, NULL, 0, 0, NULL,
	  "Message composer behaviour." },
	{ "composer.send_on_enter", B, NF, "true", NULL, 0, 0, NULL,
	  "Enter sends and Shift+Enter inserts a newline. When false, Ctrl+Enter sends." },
	{ "composer.touch_enter_sends", B, NF, "false", NULL, 0, 0, NULL,
	  "Enter sends with a phone's on-screen keyboard too (GTK). When false it inserts a newline there, whatever "
	  "composer.send_on_enter says: such a keyboard has no Shift+Enter, and the Send button is beside the text." },
	{ "composer.markdown", B, NF, "true", NULL, 0, 0, NULL,
	  "Format outgoing messages (sent with an HTML formatted_body), read as composer.syntax. "
	  "Per room: /md-off turns it off, /md-on and /org-on turn it on." },
	{ "composer.syntax", E, NF, "markdown", "markdown|org", 0, 0, NULL,
	  "What formatted messages are written in: `markdown` (CommonMark with tables and strikethrough) or "
	  "`org` (org-mode markup: emphasis, code, links, lists, headings, src and quote blocks, tables). "
	  "Per room: /org-on and /org-off." },
	{ "composer.send_later", S, NF, NULL, NULL, 0, 0, NULL,
	  "Send later: /later 30m text, the Send later menu beside Send, M-x scheduled-messages "
	  "(docs/frontends/send-later.org)." },
	{ "composer.send_later.server", E, NF, "auto", "auto|never", 0, 0, NULL,
	  "Where a message sent later waits. auto: on your homeserver when it supports delayed events (MSC4140), "
	  "so it is sent even while lattice is closed (in an encrypted room it is encrypted now and the server "
	  "keeps ciphertext); never: in this account's encrypted store, sent by lattice while it runs (a message "
	  "due while lattice was closed waits for you to send or cancel it)." },
	{ "composer.emoji_completion", B, NF, "true", NULL, 0, 0, NULL,
	  "Complete :shortcodes: to emoji while typing." },
	{ "composer.spellcheck", B, NF, "true", NULL, 0, 0, NULL,
	  "Spell-check the composer where the backend supports it." },
	{ "composer.editor", T, CM, "", NULL, 0, 0, "emacsclient -t",
	  "External editor command for composing long messages (Ctrl+G). Empty uses $VISUAL, then $EDITOR." },
	{ "composer.terminal", T, CM, "", NULL, 0, 0, "gst -e",
	  "Terminal to run a terminal editor in when the editor fails at once without one (GTK, Ctrl+G): the command and the flag before the program. Empty uses $TERMINAL -e, else the first of gst, foot, kitty, alacritty, wezterm, gnome-terminal, xterm, xdg-terminal-exec found." },

	/* ── notifications ──────────────────────────────────────────────── */
	{ "notifications", S, NF, NULL, NULL, 0, 0, NULL,
	  "Desktop and terminal notifications." },
	{ "notifications.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Show notifications for messages that match your push rules." },
	{ "notifications.show_content", B, SC, "false", NULL, 0, 0, NULL,
	  "Include the message text in notifications. Off by default so decrypted content never reaches the notification daemon, lock screen or logs." },
	{ "notifications.sound", B, NF, "true", NULL, 0, 0, NULL,
	  "Play a sound with notifications." },
	{ "notifications.mentions_only", B, NF, "false", NULL, 0, 0, NULL,
	  "Only notify for mentions and direct messages." },
	{ "notifications.push", B, SC, "false", NULL, 0, 0, NULL,
	  "iOS and Android only: tell of new messages while lattice is closed, each as \"New message\". On Android this needs a UnifiedPush app, such as ntfy; on iOS it is Apple's push service. These and the push gateway see when a message arrives, the ids of its room and event, and the unread count, never the text or a name. Rooms muted on this device stay quiet: on Android the phone leaves them out, on iOS the homeserver and the gateway are given their ids, and with push_previews the bridges whose space is muted, and that needs a gateway with lattice's filter. \"Mentions only\" does not apply to these: every message that the account's push rules notify of comes." },
	{ "notifications.push_previews", B, SC, "false", NULL, 0, 0, NULL,
	  "iOS only: a push notification says who wrote and what, as far as this device can read it. The homeserver then gives the push gateway the names and the message as it has it; the gateway encrypts them for this device, so Apple reads neither. For encrypted rooms, copies of the room keys in use are kept outside the encrypted store, readable while the phone is locked; they open only messages newer than those lattice has read. Needs a gateway with lattice's filter." },
	{ "notifications.push_gateway", T, CM, "", NULL, 0, 0, "https://matrix.example.org/_matrix/push/v1/notify",
	  "iOS and Android only: the push gateway, which passes on what your homeserver says. For iOS it needs the app's own key for Apple. Empty: on iOS the one at your homeserver's address, on Android the server of your UnifiedPush app." },
	{ "notifications.muted_rooms", L, CM, "", NULL, 0, 0, "!abcdefg:example.org",
	  "Rooms, by room id, whose messages never notify on this device, mentions and direct messages included. Incoming calls still ring, and watched smart folders still tell; other devices and unread counts are not affected." },
	{ "notifications.muted_spaces", L, CM, "", NULL, 0, 0, "!abcdefg:example.org",
	  "Spaces, by room id, whose messages never notify on this device, mentions and direct messages included. Incoming calls still ring, and watched smart folders still tell; other devices and unread counts are not affected." },

	/* ── matrix ─────────────────────────────────────────────────────── */
	{ "matrix", S, NF, NULL, NULL, 0, 0, NULL,
	  "Protocol and network settings." },
	{ "matrix.sync_mode", E, RS, "auto", "auto|sliding|v2", 0, 0, NULL,
	  "Sync API. `auto` uses simplified sliding sync (MSC4186) when the server advertises it, else /sync v2." },
	{ "matrix.sync_timeout", I, NF, "30000", NULL, 1000, 120000, NULL,
	  "Long-poll timeout for sync requests, in milliseconds." },
	{ "matrix.lazy_load_members", B, NF, "true", NULL, 0, 0, NULL,
	  "Lazy-load room members (much faster in large rooms)." },
	{ "matrix.request_timeout", I, NF, "60", NULL, 5, 600, NULL,
	  "Timeout for ordinary API requests, in seconds." },
	{ "matrix.max_retries", I, NF, "5", NULL, 0, 50, NULL,
	  "Retries for failed sends before a message is marked failed." },
	{ "matrix.proxy", T, CM, "", NULL, 0, 0, "socks5://127.0.0.1:9050",
	  "Proxy URI for all homeserver and media traffic (http://, https:// or socks5://). Empty uses the system proxy settings." },
	{ "matrix.allow_insecure_loopback", B, SC, "false", NULL, 0, 0, NULL,
	  "Allow plain http:// homeservers on loopback addresses only (local development servers). Never applies to other hosts." },

	/* ── security ───────────────────────────────────────────────────── */
	{ "security", S, NF, NULL, NULL, 0, 0, NULL,
	  "Encryption and privacy. Defaults are the strictest reasonable choice; loosening one asks for confirmation in the UI." },
	{ "security.share_keys_with", E, SC, "verified", "verified|cross_signed|all", 0, 0, NULL,
	  "Which devices receive room keys for messages you send.\n"
	  "`verified`: devices you or your cross-signing verified. `cross_signed`: devices their owner cross-signed. `all`: every device (Matrix default, weakest)." },
	{ "security.accept_forwarded_keys", E, SC, "own_verified", "own_verified|none", 0, 0, NULL,
	  "Which forwarded room keys to accept. `own_verified`: only from your own verified devices. `none`: never." },
	{ "security.warn_unverified_devices", B, NF, "true", NULL, 0, 0, NULL,
	  "Warn before sending into a room where a member has an unverified device." },
	{ "security.verify_unencrypted", B, SC, "false", NULL, 0, 0, NULL,
	  "Verify with everybody whose app sends the steps of a verification unencrypted, as Element does between two "
	  "sessions. Off, lattice takes such steps only from the people in security.verify_unencrypted_users. On, anybody on "
	  "the server can send a step, and only comparing the emoji on both screens proves the other session." },
	{ "security.verify_unencrypted_users", L, CM | SC, "", NULL, 0, 0, "@alice:example.org",
	  "People to verify with that way while security.verify_unencrypted is off, one Matrix ID per line; your own is "
	  "for your own other sessions. In force while a verification is open and everybody who has one open is listed. "
	  "Compare the emoji on both screens: nothing else proves the other session." },
	{ "security.key_backup", B, NF, "true", NULL, 0, 0, NULL,
	  "Back up room keys to the server (encrypted with your recovery key) so history survives losing devices." },
	{ "security.send_presence", B, SC, "false", NULL, 0, 0, NULL,
	  "Share your presence: online while lattice is in front, away when it is not, and the status you set with "
	  "/status. Off: lattice tells your server you are offline at every sync, so it does not show you online "
	  "just for running (Element and most clients share it by default). The people you share rooms with see it." },
	{ "security.show_presence", B, NF, "true", NULL, 0, 0, NULL,
	  "Show whether the other person in a direct chat is online, away or offline, and their status. With "
	  "sliding sync it is asked from the server once a minute for up to 50 direct chats." },
	{ "security.key_backup_auto_restore", B, NF, "true", NULL, 0, 0, NULL,
	  "Restore the key backup by itself as soon as this session holds its key (after you verify it with "
	  "another of your sessions, or unlock it with your recovery key), so messages from before this session "
	  "can be read. A message that still cannot be decrypted looks its key up in the backup either way." },
	{ "security.dehydrated_device", B, SC, "false", NULL, 0, 0, NULL,
	  "Keep receiving room keys while no session is online: a dehydrated device (MSC3814), encrypted with a key from your secret storage, is kept on the server and rotated weekly; a new sign-in imports its keys. Needs cross-signing and recovery set up." },
	{ "security.secret_backend", E, RS, "libsecret", "libsecret|passphrase", 0, 0, NULL,
	  "Where access tokens and the store key are kept. `libsecret` uses the desktop keyring; `passphrase` encrypts them with a passphrase asked for at start-up (for headless or keyring-less systems). On macOS and Android, which have no desktop keyring lattice can use, both mean `passphrase`; on Android the fingerprint or the screen lock opens it." },
	{ "security.send_read_receipts", B, NF, "true", NULL, 0, 0, NULL,
	  "Send public read receipts. When false, private receipts (m.read.private) are sent instead." },
	{ "security.send_typing", B, NF, "true", NULL, 0, 0, NULL,
	  "Send typing notifications." },
	{ "security.url_previews", B, SC, "false", NULL, 0, 0, NULL,
	  "Fetch link previews through your homeserver. Off by default: previews reveal the links you receive to the server, and are never fetched in encrypted rooms." },
	{ "security.app_lock", B, NF, "false", NULL, 0, 0, NULL,
	  "Lock lattice after it has been idle. Unlocking needs the start-up passphrase (security.secret_backend: passphrase) or an app-lock PIN (App lock in the GTK account menu, /lockpin); while locked nothing of your rooms is shown and notifications carry no sender or text." },
	{ "security.app_lock_timeout", I, NF, "15", NULL, 1, 1440, NULL,
	  "Idle minutes before the app lock engages." },

	/* ── media ──────────────────────────────────────────────────────── */
	{ "media", S, NF, NULL, NULL, 0, 0, NULL,
	  "Images, files and the media cache." },
	{ "media.auto_download_max_mb", I, NF, "10", NULL, 0, 1024, NULL,
	  "Download images and files up to this size automatically, in MiB. 0 downloads nothing until clicked." },
	{ "media.hidden_rooms", L, CM, "", NULL, 0, 0, "!abcdefg:example.org",
	  "Rooms, by room id, whose pictures, stickers and video previews stay hidden on this device, and are not downloaded, until you click them." },
	{ "media.cache_max_mb", I, NF, "512", NULL, 16, 65536, NULL,
	  "Maximum size of the (encrypted) media cache, in MiB." },
	{ "media.strip_metadata", B, SC, "true", NULL, 0, 0, NULL,
	  "Remove the place, the time and the camera from pictures and films before upload; what cannot be cleaned is not sent." },
	{ "media.compress_images", B, NF, "true", NULL, 0, 0, NULL,
	  "Downscale large images before upload (the original can still be sent as a file)." },
	{ "media.macos", S, MC, NULL, NULL, 0, 0, NULL,
	  "Only macOS reads these. It has no glycin, so animated images (GIF, WebP, APNG) are decoded by the system's "
	  "ImageIO, in a process of their own that is sandboxed before it reads one. Off: the first frame is shown." },
	{ "media.macos.animate_unencrypted", B, MC, "true", NULL, 0, 0, NULL,
	  "Play animated images in unencrypted rooms, as ui.gif_autoplay says." },
	{ "media.macos.animate_encrypted", B, SC | MC, "false", NULL, 0, 0, NULL,
	  "Play animated images in end-to-end encrypted rooms, and wherever the room is not known (a profile picture)." },
	{ "media.video", S, NF, NULL, NULL, 0, 0, NULL,
	  "Video links (YouTube, X, Odysee, Vimeo, ...) and video messages: played in the chat, in a window of their "
	  "own, or in your video player. Links are described by yt-dlp; nothing is fetched until you ask (see load)." },
	{ "media.video.embeds", B, NF, "true", NULL, 0, 0, NULL,
	  "Show a player under messages that link a video on one of the sites below." },
	{ "media.video.open", E, NF, "inline", "inline|popout|external", 0, 0, NULL,
	  "What Play does: inline in the chat, popout in a window of its own, external in your video player "
	  "(video messages too)." },
	{ "media.video.load", E, SC, "on_click", "on_click|automatic", 0, 0, NULL,
	  "When a link's title and thumbnail are fetched: on_click when you press Play; automatic as the message "
	  "shows (the site learns you saw it; never in encrypted rooms)." },
	{ "media.video.thumbnails", E, SC, "unencrypted", "unencrypted|always|never", 0, 0, NULL,
	  "Show a video's thumbnail before you press Play. Fetching it tells the site (YouTube, ...) the link was seen: "
	  "unencrypted only in unencrypted rooms, always in every room, never waits for Play. YouTube's comes straight "
	  "from its image server; other sites' need a yt-dlp lookup." },
	{ "media.video.quality", E, NF, "720p", "best|2160p|1440p|1080p|720p|480p|360p|audio", 0, 0, NULL,
	  "The quality videos start at: the highest at or below this (best, or audio for sound only); the "
	  "player's menu changes it." },
	{ "media.video.volume", I, NF, "80", NULL, 0, 100, NULL,
	  "The volume videos start at, in percent; the player's volume slider changes it." },
	{ "media.video.ytdlp", T, NF, "yt-dlp", NULL, 0, 0, NULL,
	  "The yt-dlp command that describes video links (a program on PATH, a full path, or a command such as "
	  "`flatpak run --command=yt-dlp io.mpv.Mpv`). It is run without a shell, with your own yt-dlp configuration "
	  "ignored, through matrix.proxy when set." },
	{ "media.video.external_player", E, NF, "auto", "auto|mpv|celluloid|haruna|clapper|vlc|custom", 0, 0, NULL,
	  "The video player Open in player starts: auto is the first found of mpv, Celluloid, Haruna, Clapper and VLC, "
	  "installed as programs on PATH or as Flatpak apps (user or system); custom runs external_command." },
	{ "media.video.external_command", T, CM, "", NULL, 0, 0, "mpv --force-window=immediate %u",
	  "With external_player: custom, the player's command (no shell); %u is the link or file, else it goes last; "
	  "%t is where the link asks to start, in seconds (0 for the beginning)." },
	{ "media.video.sites", L, NF,
	  "youtube.com,youtu.be,x.com,twitter.com,odysee.com,vimeo.com,twitch.tv,rumble.com,"
	  "dailymotion.com,streamable.com,bitchute.com,reddit.com,v.redd.it,bsky.app",
	  NULL, 0, 0, NULL,
	  "Sites whose links get a player (a site matches itself and its subdomains). yt-dlp knows many more; add them "
	  "here." },

	/* ── plugins ────────────────────────────────────────────────────── */
	{ "keys", S, NF, NULL, NULL, 0, 0, NULL,
	  "Your own key bindings, over the profile ui.keymap chose." },
	{ "keys.bindings", L, CM, "", NULL, 0, 0, "C-c t = next-theme",
	  "One binding per item: SEQUENCE = COMMAND, optionally after normal: (only out of the composer). Keys are "
	  "written as Emacs prints them (C-x, M-x, SPC, RET, C-S-p); none unbinds. M-x lists the commands." },
	/* ── search ─────────────────────────────────────────────────────── */
	{ "search", S, NF, NULL, NULL, 0, 0, NULL,
	  "Searching history with quick search and LQL queries (C-c s, C-c S, C-c q; see docs/search)." },
	{ "search.enabled", B, NF, "true", NULL, 0, 0, NULL,
	  "Keep a local index of messages so history can be searched across rooms. It lives in the account's "
	  "encrypted store. Turning it off deletes the index." },
	{ "search.index_encrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Index the decrypted text of end-to-end encrypted messages too (only inside the encrypted store). "
	  "Turning it off deletes those rows; encrypted rooms are then not searchable." },
	{ "search.backfill_days", I, NF, "0", NULL, 0, 3650, NULL,
	  "Fetch this many days of older history per room from the server at start-up, slowly, so search reaches "
	  "further back than what this device has seen. 0 searches only what is already here." },
	{ "search.max_rows", I, NF, "50000", NULL, 100, 1000000, NULL,
	  "The most messages one query reads, newest first. A query reaching it says so; add a filter "
	  "(a room, a sender, a time) to look further back." },
	{ "search.timeout_ms", I, NF, "5000", NULL, 100, 600000, NULL,
	  "How long one query may run before it stops with an error." },
	{ "search.server", E, SC, "ask", "never|ask|always", 0, 0, NULL,
	  "Ask your homeserver too, for history this device never synced. The search words leave this computer; "
	  "the server cannot search encrypted rooms. ask: quick search offers \"Search the server too\" when few "
	  "results are found here; always: it is offered with every quick search; never: never (and the LQL "
	  "source server_messages refuses). The words are sent only when you choose it." },
	{ "search.saved", L, CM, "", NULL, 0, 0, "photos from alice = attachments | filter sender == user(\"alice\") and kind == \"image\"",
	  "Saved queries, one per item: NAME = QUERY. SPC s h and M-x saved-queries list them; C-c C-s in the "
	  "query pane adds one." },
	{ "plugins", S, NF, NULL, NULL, 0, 0, NULL,
	  "Lua (LuaJIT) and Tallow (suet) plugins. Plugins are opt-in: an installed plugin does nothing until you turn it on "
	  "(Preferences, Plugins; or /plugins) and accept what it asks for. They run sandboxed with only the capabilities in "
	  "plugins.grants." },
	{ "plugins.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Allow plugins at all. Off: none load, whatever plugins.enable says." },
	{ "plugins.enable", L, CM, "", NULL, 0, 0, "hello-lua",
	  "Plugin ids you turned on. Nothing is on by default; the plugins page adds an id here after you accept its "
	  "permissions." },
	{ "plugins.dirs", L, CM, "", NULL, 0, 0, "~/src/my-lattice-plugins",
	  "Extra directories searched for plugins, after $LATTICE_PLUGINS_DIR and before ~/.config/lattice/plugins, "
	  "~/.local/share/lattice/plugins, /etc/lattice/plugins and /usr/share/lattice/plugins (a plugin found earlier "
	  "overrides one with the same id later)." },
	{ "plugins.disabled", L, CM, "", NULL, 0, 0, "shout",
	  "Plugin ids never to load, even when listed in plugins.enable." },
	{ "plugins.settings", L, CM, "", NULL, 0, 0, "glab-issue:host=https://gitlab.com",
	  "Plugin settings as `plugin-id:key=value`, the values the plugins page shows (text boxes, drop-downs, check "
	  "boxes) for the settings a plugin's manifest declares. A setting that names a site (a host) is part of the "
	  "plugin's network permission: change it and the plugin asks for your approval again. Use the plugins page "
	  "rather than writing these by hand." },
	{ "plugins.grants", L, CM, "", NULL, 0, 0, "reminder:send_messages",
	  "Capabilities granted to plugins as `plugin-id:capability`. Capabilities: read_messages, send_messages, notify, "
	  "storage, network, commands, files. network and files reach only the sites and paths the plugin's manifest lists; "
	  "their grant records a fingerprint of that list (`id:files@0123456789abcdef`), so a plugin that later asks for "
	  "more loses the capability until you approve again. Use the plugins page rather than writing these by hand. "
	  "Nothing is granted by default." },
	{ "plugins.lua_max_instructions", I, NF, "10000000", NULL, 10000, 1000000000, NULL,
	  "Instruction budget per Lua plugin call before it is aborted." },
	{ "plugins.lua_max_memory_mb", I, NF, "64", NULL, 1, 4096, NULL,
	  "Memory limit per Lua plugin, in MiB." },
	{ "plugins.tallow_max_steps", I, NF, "10000000", NULL, 10000, 1000000000, NULL,
	  "Step budget per Tallow (suet) plugin call before it is aborted." },
	{ "plugins.tallow_max_memory_mb", I, NF, "64", NULL, 1, 4096, NULL,
	  "Memory limit per Tallow plugin VM, in MiB." },

	/* ── stickers ───────────────────────────────────────────────────── */
	{ "stickers", S, NF, NULL, NULL, 0, 0, NULL,
	  "Sticker and custom emoji packs (MSC2545 im.ponies.* packs plus local packs)." },
	{ "stickers.dirs", L, CM, "", NULL, 0, 0, "~/Pictures/stickers",
	  "Extra directories of local packs, besides ~/.local/share/lattice/stickers." },
	{ "stickers.show_room_packs", B, NF, "true", NULL, 0, 0, NULL,
	  "Offer packs published in the current room and in rooms you enabled them from." },
	{ "stickers.max_size_kb", I, NF, "512", NULL, 16, 8192, NULL,
	  "Largest sticker image accepted on import, in KiB." },

	/* ── calls ──────────────────────────────────────────────────────── */
	{ "calls", S, NF, NULL, NULL, 0, 0, NULL,
	  "MatrixRTC voice and video calls (Element Call compatible; needs a build with CALLS=1)." },
	{ "calls.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Offer calls and show incoming ones. Off: no call buttons, no ringing, no call sessions." },
	{ "calls.default_camera_on", B, NF, "false", NULL, 0, 0, NULL,
	  "Turn the camera on when accepting or joining a call. The camera never starts by itself otherwise." },
	{ "calls.ring_timeout", I, NF, "60", NULL, 10, 120, NULL,
	  "How long an incoming call rings before it counts as missed, in seconds." },
	{ "calls.allow_unencrypted", B, SC, "false", NULL, 0, 0, NULL,
	  "Allow joining a call in an encrypted room when this session cannot encrypt it (asked per call)." },
	{ "calls.audio_device", T, CM, "", NULL, 0, 0, "Built-in Audio Analog Stereo",
	  "Microphone to use, by name as the device list shows it. Empty: the system default." },
	{ "calls.video_device", T, CM, "", NULL, 0, 0, "Integrated Camera",
	  "Camera to use, by name as the device list shows it. Empty: the system default." },

	/* ── ai (AI=1) ──────────────────────────────────────────────────── */
	{ "ai", S, NF, NULL, NULL, 0, 0, NULL,
	  "AI features through ai-glib (a build with AI=1). Off until ai.enabled. Local Ollama is the default everywhere.\n"
	  "A provider other than a local Ollama sends the text it works on to that provider: lattice warns first, and for an encrypted room asks twice.\n"
	  "Each feature is allowed or refused separately for unencrypted and encrypted rooms (ai.features). See docs/ai/index.org." },
	{ "ai.enabled", B, NF, "false", NULL, 0, 0, NULL,
	  "The master switch. Off: no AI action is offered and nothing is sent to any model." },
	{ "ai.ollama_host", T, NF, "http://localhost:11434", NULL, 0, 0, NULL,
	  "The Ollama server. Only a loopback address (localhost, 127.0.0.1, ::1) counts as local; any other host is remote and warned about like a hosted provider." },
	{ "ai.openai_compatible_url", T, CM, "", NULL, 0, 0, "http://localhost:8080/v1",
	  "Base URL of an OpenAI-compatible server (llama.cpp, vLLM, LM Studio), for the openai-compatible provider. Local only on a loopback address." },
	{ "ai.max_input_messages", I, NF, "500", NULL, 1, 5000, NULL,
	  "The most messages one request sends to the model; a longer thread or range is cut to its newest messages, and the answer says so." },
	{ "ai.max_output_tokens", I, NF, "1024", NULL, 64, 16384, NULL,
	  "The longest answer to ask for, in tokens." },
	{ "ai.timeout", I, NF, "120", NULL, 5, 3600, NULL,
	  "Give up on a model that has not answered after this many seconds." },
	{ "ai.unencrypted", S, NF, NULL, NULL, 0, 0, NULL,
	  "The model that works on messages from an unencrypted room." },
	{ "ai.unencrypted.provider", E, DY, "ollama", "ollama|openai-compatible|claude|openai|gemini|grok|claude-code|opencode|claude-tmux|codex|cursor|grok-build|antigravity|acp", 0, 0, NULL,
	  "Which provider. Remote ones ask before anything is sent.\n"
	  "ollama (and openai-compatible) on a loopback address is local; every other choice is remote, and lattice asks before sending to it.\n"
	  "A CLI agent (claude-code, opencode, claude-tmux, codex, cursor, grok-build, antigravity, acp) is offered only when ai-glib can run it with every tool off; the list shows the ones it can." },
	{ "ai.unencrypted.model", T, DY, "", NULL, 0, 0, NULL,
	  "Which model, chosen from the provider's list. Empty: the provider's default (Ollama: gpt-oss:20b)." },
	{ "ai.unencrypted.effort", E, DY, "default", "default|low|medium|high|xhigh|max", 0, 0, NULL,
	  "How hard the model thinks. Only the levels the chosen model takes are offered; default sends none." },
	{ "ai.encrypted", S, NF, NULL, NULL, 0, 0, NULL,
	  "The model that works on messages from an encrypted room (its decrypted text)." },
	{ "ai.encrypted.provider", E, DY, "ollama", "ollama|openai-compatible|claude|openai|gemini|grok|claude-code|opencode|claude-tmux|codex|cursor|grok-build|antigravity|acp", 0, 0, NULL,
	  "Which provider. Remote ones ask twice before anything is sent.\n"
	  "ollama (and openai-compatible) on a loopback address is local; every other choice is remote, and lattice asks before sending to it, twice for an encrypted room.\n"
	  "A CLI agent (claude-code, opencode, claude-tmux, codex, cursor, grok-build, antigravity, acp) is offered only when ai-glib can run it with every tool off; the list shows the ones it can." },
	{ "ai.encrypted.model", T, DY, "", NULL, 0, 0, NULL,
	  "Which model, chosen from the provider's list. Empty: the provider's default (Ollama: gpt-oss:20b)." },
	{ "ai.encrypted.effort", E, DY, "default", "default|low|medium|high|xhigh|max", 0, 0, NULL,
	  "How hard the model thinks. Only the levels the chosen model takes are offered; default sends none." },
	{ "ai.media", S, NF, NULL, NULL, 0, 0, NULL,
	  "The model for audio and video summaries (after transcription). same: the room's model (ai.unencrypted / ai.encrypted)." },
	{ "ai.media.provider", E, DY, "same", "same|ollama|openai-compatible|claude|openai|gemini|grok|claude-code|opencode|claude-tmux|codex|cursor|grok-build|antigravity|acp", 0, 0, NULL,
	  "Which provider, or same for the room's." },
	{ "ai.media.model", T, DY, "", NULL, 0, 0, NULL,
	  "Which model, from the provider's list. Empty: the provider's default." },
	{ "ai.media.effort", E, DY, "default", "default|low|medium|high|xhigh|max", 0, 0, NULL,
	  "How hard the model thinks; only the levels the model takes are offered." },
	{ "ai.vision", S, NF, NULL, NULL, 0, 0, NULL,
	  "The model for image descriptions (needs a vision model, e.g. qwen2.5vl, gemma3, llava). same: the room's model (ai.unencrypted / ai.encrypted)." },
	{ "ai.vision.provider", E, DY, "same", "same|ollama|openai-compatible|claude|openai|gemini|grok|claude-code|opencode|claude-tmux|codex|cursor|grok-build|antigravity|acp", 0, 0, NULL,
	  "Which provider, or same for the room's." },
	{ "ai.vision.model", T, DY, "", NULL, 0, 0, NULL,
	  "Which model, from the provider's list. Empty: the provider's default." },
	{ "ai.vision.effort", E, DY, "default", "default|low|medium|high|xhigh|max", 0, 0, NULL,
	  "How hard the model thinks; only the levels the model takes are offered." },
	{ "ai.triage", S, NF, NULL, NULL, 0, 0, NULL,
	  "Notification triage (ai.features.triage): a typed yes/no decision model on the local Ollama, never a hosted provider." },
	{ "ai.triage.model", T, DY, "tev1", NULL, 0, 0, NULL,
	  "The Ollama decision model." },
	{ "ai.triage.timeout_ms", I, NF, "3000", NULL, 200, 30000, NULL,
	  "A notification is never held longer than this for triage; one not decided in time is shown unmarked." },
	{ "ai.features", S, NF, NULL, NULL, 0, 0, NULL,
	  "Each AI feature, allowed or refused separately for unencrypted and encrypted rooms. Refused features are not offered there, and the library refuses them even if asked." },
	{ "ai.features.summarize", S, NF, NULL, NULL, 0, 0, NULL,
	  "Summarize a message; for a message in a thread (or a thread's root) the whole thread, root and every reply." },
	{ "ai.features.summarize.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.summarize.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.summarize_range", S, NF, NULL, NULL, 0, 0, NULL,
	  "Summarize a room's messages between two times (the last hour, today, since you last read, a range you pick)." },
	{ "ai.features.summarize_range.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.summarize_range.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.catch_up", S, NF, NULL, NULL, 0, 0, NULL,
	  "\"What did I miss\": one digest of every room with unread messages." },
	{ "ai.features.catch_up.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.catch_up.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.rephrase", S, NF, NULL, NULL, 0, 0, NULL,
	  "Rephrase the text in the composer (clearer, shorter, friendlier, more formal, or grammar only). Replaces the draft only when you accept; never sends." },
	{ "ai.features.rephrase.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.rephrase.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.media_summary", S, NF, NULL, NULL, 0, 0, NULL,
	  "Summarize an audio or video message, or a video link, from a local transcription (see ai.transcribe)." },
	{ "ai.features.media_summary.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.media_summary.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.ask_history", S, NF, NULL, NULL, 0, 0, NULL,
	  "Turn a plain-English question into an LQL query over your history. The query is shown for you to run; the model never sees the results." },
	{ "ai.features.ask_history.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.ask_history.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.action_items", S, NF, NULL, NULL, 0, 0, NULL,
	  "List the to-dos, questions for you and dates in a message, thread or range as org TODO lines, to copy or capture." },
	{ "ai.features.action_items.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.action_items.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.describe_image", S, NF, NULL, NULL, 0, 0, NULL,
	  "Describe an image you received, or suggest a caption (alt text) for one you send." },
	{ "ai.features.describe_image.unencrypted", B, NF, "true", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.describe_image.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.triage", S, NF, NULL, NULL, 0, 0, NULL,
	  "Mark incoming notifications that need a reply from you, or look like spam or a scam. Runs on every notification while enabled; local Ollama only." },
	{ "ai.features.triage.unencrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.triage.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.features.call_notes", S, NF, NULL, NULL, 0, 0, NULL,
	  "Speaker-labelled transcript and notes of a call, from a recording made only on your action." },
	{ "ai.features.call_notes.unencrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in unencrypted rooms." },
	{ "ai.features.call_notes.encrypted", B, NF, "false", NULL, 0, 0, NULL,
	  "Allowed in encrypted rooms. Turning this on with a remote provider asks twice." },
	{ "ai.confirmed", L, SC | CM, "", NULL, 0, 0, "unencrypted:claude",
	  "The destinations you have agreed to send to, written only by the confirmation dialogs: \"unencrypted:claude\", \"encrypted:ollama@http://localhost:11434\".\n"
	  "An entry names the room kind and the provider (with its host for Ollama and openai-compatible); changing the provider or host needs a new confirmation. Remove an entry to be asked again." },
	{ "ai.transcribe", S, NF, NULL, NULL, 0, 0, NULL,
	  "Local speech-to-text for ai.features.media_summary and call_notes. Audio never goes to a model; only the transcript does." },
	{ "ai.transcribe.backend", E, NF, "auto", "auto|emacsctl|whisper|command", 0, 0, NULL,
	  "auto: emacsctl when it is on PATH (cmacs' speech engine), else whisper. command: ai.transcribe.command." },
	{ "ai.transcribe.emacsctl", T, NF, "emacsctl tool audio transcribe --audio_path {path}", NULL, 0, 0, NULL,
	  "The emacsctl command. {path} is replaced by the audio file's absolute path (never a relative one); {language} by ai.transcribe.language. Split like a shell would, never run through one." },
	{ "ai.transcribe.whisper", T, NF, "whisper-cli -m {model} -f {wav} -otxt -of {out} -np", NULL, 0, 0, NULL,
	  "The whisper.cpp command (any binary path: your own build works). {model} is ai.transcribe.whisper_model, {wav} the 16 kHz mono WAV made with ffmpeg, {out} the output path without .txt." },
	{ "ai.transcribe.whisper_model", T, CM, "", NULL, 0, 0, "~/.local/share/whisper.cpp/ggml-base.en.bin",
	  "The whisper.cpp model file (ggml). Needed by the whisper backend." },
	{ "ai.transcribe.ffmpeg", T, NF, "ffmpeg", NULL, 0, 0, NULL,
	  "ffmpeg, to turn audio or video into the WAV whisper.cpp reads." },
	{ "ai.transcribe.command", T, CM, "", NULL, 0, 0, "my-transcriber --input {path}",
	  "Your own transcriber for the command backend: {path} is the absolute path of the audio or video file; the transcript is read from its standard output." },
	{ "ai.transcribe.language", T, CM, "", NULL, 0, 0, "en",
	  "An ISO 639-1 language hint. Empty: detected." },
	{ "ai.transcribe.diarize", B, NF, "false", NULL, 0, 0, NULL,
	  "Label who spoke when (emacsctl --diarize)." },
	{ "ai.transcribe.max_minutes", I, NF, "120", NULL, 1, 1440, NULL,
	  "Refuse media longer than this many minutes." },
	{ "ai.transcribe.timeout", I, NF, "1800", NULL, 10, 86400, NULL,
	  "Stop a transcription that has not finished after this many seconds." },

	/* ── logging ────────────────────────────────────────────────────── */
	{ "logging", S, NF, NULL, NULL, 0, 0, NULL,
	  "Diagnostics. Logs never contain tokens, keys or message content." },
	{ "logging.level", E, NF, "warning", "error|warning|info|debug", 0, 0, NULL,
	  "Minimum level written to stderr and the log file." },
	{ "logging.file", T, CM, "", NULL, 0, 0, "~/.local/state/lattice/lattice.log",
	  "Also append logs to this file (created 0600). Empty logs to stderr only." },

	/* ── daemon ─────────────────────────────────────────────────────── */
	{ "daemon", S, NF, NULL, NULL, 0, 0, NULL,
	  "The lattice daemon: one process has the accounts, and the window, the terminal and other programs are its "
	  "clients, so several can be open at once. `lattice daemon status`, `stop` and `restart` control it." },
	{ "daemon.enabled", B, RS, "true", NULL, 0, 0, NULL,
	  "Start as a client of the daemon, and start the daemon in the background when it is not running. It keeps "
	  "running when the last client closes: notifications go on. `false`, or `lattice --standalone`, opens the "
	  "accounts in the program itself, one program at a time." },
	{ "daemon.tray", B, NF, "true", NULL, 0, 0, NULL,
	  "Show the daemon's icon in the desktop's tray while it runs, with a menu to open, restart and stop it. "
	  "The unread count is only on it with ui.tray." },
	/* ── web ────────────────────────────────────────────────────────── */
	{ "web", S, NF, NULL, NULL, 0, 0, NULL,
	  "The browser frontend (`lattice --backend web`): a server-rendered HTMX interface on a local HTTP port.\n"
	  "Every start prints a fresh access token to the terminal; a browser needs it once, then holds an HttpOnly, SameSite=Strict session cookie." },
	{ "web.listen", T, SC | RS, "127.0.0.1", NULL, 0, 0, NULL,
	  "Address the web frontend listens on: an IP address or `localhost`. Loopback (127.0.0.1, ::1, localhost) keeps it on this computer.\n"
	  "Any other address puts it on the network over plain HTTP (no TLS): the access token and every message travel unencrypted. lattice asks for confirmation on the terminal at every start and refuses without one." },
	{ "web.port", I, RS, "8765", NULL, 0, 65535, NULL,
	  "TCP port of the web frontend. 0 lets the system choose a free port (the address is printed at start)." },
	{ "web.max_request_kb", I, NF, "64", NULL, 4, 1024, NULL,
	  "Largest request body the web frontend reads, in KiB; a bigger one is refused (413) before it is read." },
	{ "web.max_upload_mb", I, NF, "100", NULL, 1, 1024, NULL,
	  "The largest attachment the browser may upload (POST /upload), in MiB; the homeserver's own limit (m.upload.size) applies first when it is smaller. Only /upload takes a body larger than web.max_request_kb." },
	{ "web.session_hours", I, NF, "12", NULL, 1, 720, NULL,
	  "How long a browser stays signed in to the web frontend after it presented the access token, in hours. Sessions end when lattice exits." },

	/* ── lrg ────────────────────────────────────────────────────────── */
	{ "lrg", S, NF, NULL, NULL, 0, 0, NULL,
	  "The libregnum frontend (`lattice --lrg`, a build with LRG_BACKEND=1): the interface drawn on the graphics card, with living backgrounds, glass and particles.\n"
	  "Colours come from ui.theme; a scene says what they are painted on. ui.animations off stops everything that moves here." },
	{ "lrg.scene", T, NF, "deep-space", NULL, 0, 0, NULL,
	  "The look. Built in: deep-space, holographic, aurora, underwater. Your own are *.yaml files in ~/.config/lattice/scenes/; the file name (without .yaml) is the name.\n"
	  "Every key of a scene file: docs/frontends/lrg/scenes.org." },
	{ "lrg.effects", E, NF, "balanced", "off|subtle|balanced|full", 0, 0, NULL,
	  "How much moves and glows. `off`: a still, plain background and no particles; `subtle`: a still background, glass and short transitions; `balanced`: a slowly moving background, glow and particles for events; `full`: every particle at the full frame rate while the window is visible." },
	{ "lrg.particles", B, NF, "true", NULL, 0, 0, NULL,
	  "Particles: drifting ones, and bursts when a message is sent, a reaction appears or you are mentioned." },
	{ "lrg.glass", B, NF, "true", NULL, 0, 0, NULL,
	  "Blur and bend the background behind panels. Off: plain, tinted panels, for slow graphics cards." },
	{ "lrg.bloom", B, NF, "true", NULL, 0, 0, NULL,
	  "Let the background's bright parts glow. Text never does." },
	{ "lrg.background_fps", I, NF, "30", NULL, 1, 240, NULL,
	  "Frames a second while only the background moves (`full` ignores it). Input and animations always get the display's full rate, and a window without the focus gets a third of this." },
};

/**
 * lattice_config_schema_get_n_options:
 *
 * Returns: the number of schema entries, sections included
 */
guint
lattice_config_schema_get_n_options(void)
{
	return G_N_ELEMENTS(schema);
}

/**
 * lattice_config_schema_get_option:
 * @index: entry index, < lattice_config_schema_get_n_options()
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL out of range
 */
const LatticeConfigOption *
lattice_config_schema_get_option(
	guint index
){
	if (index >= G_N_ELEMENTS(schema))
		return NULL;
	return &schema[index];
}

/**
 * lattice_config_schema_lookup:
 * @key: a dotted option key
 *
 * Returns: (transfer none) (nullable): the entry for @key, or %NULL
 */
const LatticeConfigOption *
lattice_config_schema_lookup(
	const gchar *key
){
	guint i;

	if (key == NULL)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		if (strcmp(schema[i].key, key) == 0)
			return &schema[i];
	}
	return NULL;
}

/* Titles that say more than the key does. */
static const struct
{
	const gchar *key;
	const gchar *title;
} titles[] = {
	{ "ui.corporate_code_style", "Use popular closed-source corporate messaging app styling for inline code and "
	                             "codeblocks instead of applied theme" },
};

/**
 * lattice_config_option_get_title:
 * @option: a schema entry
 *
 * A short title for a settings row, from the last part of the key:
 * `ui.show_avatars` is "Show avatars", `matrix.sync_timeout` is "Sync
 * timeout".  A few options have a title of their own.  Frontends that build their settings from the schema use it
 * for every option alike.
 *
 * Returns: (transfer full): the title
 */
gchar *
lattice_config_option_get_title(
	const LatticeConfigOption *option
){
	const gchar *last;
	gchar *title;
	gchar *p;
	guint i;

	g_return_val_if_fail(option != NULL, NULL);
	for (i = 0; i < G_N_ELEMENTS(titles); i++)
		if (strcmp(titles[i].key, option->key) == 0)
			return g_strdup(titles[i].title);
	last = strrchr(option->key, '.');
	last = (last != NULL) ? last + 1 : option->key;
	title = g_strdup(last);
	for (p = title; *p != '\0'; p++)
		if (*p == '_')
			*p = ' ';
	if (title[0] != '\0')
		title[0] = g_ascii_toupper(title[0]);
	return title;
}

/**
 * lattice_config_option_get_summary:
 * @option: a schema entry
 *
 * Returns: (transfer full): the first line of the option's documentation
 */
gchar *
lattice_config_option_get_summary(
	const LatticeConfigOption *option
){
	const gchar *nl;

	g_return_val_if_fail(option != NULL, NULL);
	if (option->doc == NULL)
		return g_strdup("");
	nl = strchr(option->doc, '\n');
	return (nl != NULL) ? g_strndup(option->doc, (gsize)(nl - option->doc)) : g_strdup(option->doc);
}

/**
 * lattice_config_option_get_choices:
 * @option: a schema entry
 *
 * Returns: (transfer full) (array zero-terminated=1): an enum option's
 *   values in schema order (empty for other types)
 */
gchar **
lattice_config_option_get_choices(
	const LatticeConfigOption *option
){
	g_return_val_if_fail(option != NULL, NULL);
	if (option->type != LATTICE_CONFIG_TYPE_ENUM || option->choices == NULL)
		return g_new0(gchar *, 1);
	return g_strsplit(option->choices, "|", -1);
}

/**
 * lattice_config_option_get_section:
 * @option: a schema entry
 *
 * The section row an option belongs to: the entry whose key is the
 * longest dotted prefix of @option's (`ui.tui.keymap` belongs to
 * `ui.tui`).  A section returns its own key.
 *
 * Returns: (transfer none): the section key
 */
const gchar *
lattice_config_option_get_section(
	const LatticeConfigOption *option
){
	const gchar *best;
	gsize best_len;
	guint i;

	g_return_val_if_fail(option != NULL, NULL);
	if (option->type == LATTICE_CONFIG_TYPE_SECTION)
		return option->key;
	best = option->key;
	best_len = 0;
	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		gsize len;

		if (schema[i].type != LATTICE_CONFIG_TYPE_SECTION)
			continue;
		len = strlen(schema[i].key);
		if (len > best_len && strncmp(option->key, schema[i].key, len) == 0 && option->key[len] == '.')
		{
			best = schema[i].key;
			best_len = len;
		}
	}
	return best;
}

/*
 * The option boxed type copies by identity: every instance is a static
 * schema row, so there is nothing to duplicate or free.
 */
static gpointer
option_copy(
	gpointer boxed
){
	return boxed;
}

static void
option_free(
	gpointer boxed
){
	(void)boxed;
}

G_DEFINE_BOXED_TYPE(LatticeConfigOption, lattice_config_option, option_copy, option_free)

/**
 * lattice_config_option_validate:
 * @option: a schema entry
 * @value: (nullable): the value as YAML scalar text
 * @error: return location for a #GError
 *
 * Checks that @value is acceptable for @option: booleans are `true` or
 * `false`, ints parse fully and sit within min..max, enums are one of the
 * choices.  Strings accept anything except embedded NULs (impossible in C
 * text) and are not trimmed.  String lists are validated element-wise by
 * the caller.
 *
 * Returns: %TRUE if valid
 */
gboolean
lattice_config_option_validate(
	const LatticeConfigOption  *option,
	const gchar                *value,
	GError                    **error
){
	g_return_val_if_fail(option != NULL, FALSE);

	if (value == NULL && option->type != LATTICE_CONFIG_TYPE_SECTION)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "%s: missing value", option->key);
		return FALSE;
	}
	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_SECTION:
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		            "%s is a section and takes no value", option->key);
		return FALSE;
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		if (g_ascii_strcasecmp(value, "true") == 0 || g_ascii_strcasecmp(value, "false") == 0)
			return TRUE;
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		            "%s must be true or false, not \"%s\"", option->key, value);
		return FALSE;
	case LATTICE_CONFIG_TYPE_INT:
		{
			gint64 n;
			gchar *end;

			end = NULL;
			n = g_ascii_strtoll(value, &end, 10);
			if (*value == '\0' || end == NULL || *end != '\0')
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
				            "%s must be an integer, not \"%s\"", option->key, value);
				return FALSE;
			}
			if (n < option->min || n > option->max)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
				            "%s must be between %" G_GINT64_FORMAT " and %" G_GINT64_FORMAT
				            ", not %" G_GINT64_FORMAT, option->key, option->min, option->max, n);
				return FALSE;
			}
			return TRUE;
		}
	case LATTICE_CONFIG_TYPE_ENUM:
		{
			g_auto(GStrv) choices = g_strsplit(option->choices, "|", -1);

			if (g_strv_contains((const gchar * const *)choices, value))
				return TRUE;
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
			            "%s must be one of %s, not \"%s\"", option->key, option->choices, value);
			return FALSE;
		}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_STRING_LIST:
		return TRUE;
	}
	g_assert_not_reached();
	return FALSE;
}

/* ── rendering ───────────────────────────────────────────────────────── */

static guint
key_depth(
	const gchar *key
){
	guint depth;

	depth = 0;
	for (; *key != '\0'; key++)
	{
		if (*key == '.')
			depth++;
	}
	return depth;
}

static const gchar *
key_leaf(
	const gchar *key
){
	const gchar *dot;

	dot = strrchr(key, '.');
	return dot != NULL ? dot + 1 : key;
}

/*
 * yaml_scalar:
 *
 * Renders a default/example as a YAML scalar.  Strings are always quoted:
 * that keeps "", "yes", "on" and "1.0" strings rather than letting a YAML
 * 1.1 reader reinterpret them.
 */
static gchar *
yaml_scalar(
	LatticeConfigType  type,
	const gchar       *text
){
	GString *out;
	const gchar *p;

	if (type != LATTICE_CONFIG_TYPE_STRING)
		return g_strdup(text);
	out = g_string_new("\"");
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

static void
append_doc_comment(
	GString     *out,
	const gchar *indent,
	const gchar *doc
){
	g_auto(GStrv) lines = g_strsplit(doc, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
		g_string_append_printf(out, "%s# %s\n", indent, lines[i]);
}

/**
 * lattice_config_option_is_for_this_system:
 * @option: an option or a section
 *
 * Whether @option is read on the system lattice runs on.  What lists the
 * options for a person (preferences, settings, a new config file) leaves
 * out the others; one that is in the user's file is kept there.
 *
 * Returns: %FALSE for an option of another system
 *
 * Since: 0.67.1
 */
gboolean
lattice_config_option_is_for_this_system(
	const LatticeConfigOption *option
){
	g_return_val_if_fail(option != NULL, FALSE);
#if defined(__APPLE__) && TARGET_OS_IPHONE
	/* the app has one frontend, one process and no window buttons, and
	 * what is not built in there (docs/development/ios.org) needs no
	 * settings */
	static const gchar *const others[] = {
		"ui.backend", "ui.window_buttons", "ui.tray", "ui.close_to_tray", "ui.tui", "plugins", "calls", "ai",
		"daemon", "web"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(others); i++)
	{
		gsize n = strlen(others[i]);

		if (strncmp(option->key, others[i], n) == 0 && (option->key[n] == '\0' || option->key[n] == '.'))
			return FALSE;
	}
	return TRUE;
#else
	/* an app of another system gets nothing from Apple's push service;
	 * Android has UnifiedPush, which knows no previews */
	if (g_str_has_prefix(option->key, "notifications.push"))
#ifdef __ANDROID__
		return g_strcmp0(option->key, "notifications.push_previews") != 0;
#else
		return FALSE;
#endif
#ifdef __APPLE__
	return TRUE;
#else
	return (option->flags & LATTICE_CONFIG_FLAG_MACOS) == 0;
#endif
#endif
}

/* The commented configuration: of every system, or of this one. */
static gchar *
render_yaml(
	gboolean every_system
){
	GString *out;
	guint i;

	out = g_string_new(NULL);
	g_string_append(out,
		"# lattice configuration\n"
		"#\n"
		"# Generated from the option schema (src/config/lattice-config-schema.c) by\n"
		"# `make config-files`; `lattice --generate-yaml-config` prints the options that\n"
		"# are read on your system.\n"
		"#\n"
		"# lattice reads the first of: --config PATH, $LATTICE_CONFIG,\n"
		"# $XDG_CONFIG_HOME/lattice/config.yaml (~/.config/lattice/config.yaml),\n"
		"# each $XDG_CONFIG_DIRS/lattice/config.yaml, /etc/lattice/config.yaml.\n"
		"# With none present it uses these built-in defaults.\n"
		"#\n"
		"# Settings changed in the app are written back here; your comments and\n"
		"# layout are preserved.  Commented-out options show an example value and\n"
		"# use the built-in default until you uncomment them.\n"
		"#\n"
		"# Secrets (access tokens, passwords, keys) never belong in this file: they\n"
		"# are kept in your keyring.\n");

	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		const LatticeConfigOption *o;
		g_autofree gchar *indent = NULL;
		gboolean commented;

		o = &schema[i];
		if (!every_system && !lattice_config_option_is_for_this_system(o))
			continue;
		indent = g_strnfill(key_depth(o->key) * 2, ' ');
		commented = (o->flags & LATTICE_CONFIG_FLAG_COMMENTED) != 0;

		g_string_append_c(out, '\n');
		if (o->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			if (key_depth(o->key) == 0)
				g_string_append(out, "# ────────────────────────────────────────────────────────────────────\n");
			append_doc_comment(out, indent, o->doc);
			g_string_append_printf(out, "%s%s:\n", indent, key_leaf(o->key));
			continue;
		}

		append_doc_comment(out, indent, o->doc);
		switch (o->type)
		{
		case LATTICE_CONFIG_TYPE_BOOLEAN:
			g_string_append_printf(out, "%s# type: boolean, default: %s\n", indent, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_INT:
			g_string_append_printf(out, "%s# type: integer %" G_GINT64_FORMAT "..%" G_GINT64_FORMAT
			                       ", default: %s\n", indent, o->min, o->max, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_ENUM:
			g_string_append_printf(out, "%s# one of: %s, default: %s\n", indent, o->choices, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_STRING:
			g_string_append_printf(out, "%s# type: string, default: \"%s\"\n", indent, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_STRING_LIST:
			if (o->default_value != NULL && *o->default_value != '\0')
				g_string_append_printf(out, "%s# type: list of strings\n", indent);
			else
				g_string_append_printf(out, "%s# type: list of strings, default: empty\n", indent);
			break;
		case LATTICE_CONFIG_TYPE_SECTION:
			break;
		}

		if (o->type == LATTICE_CONFIG_TYPE_STRING_LIST)
		{
			g_auto(GStrv) items = NULL;
			const gchar *shown;
			guint j;

			shown = (commented && o->example != NULL) ? o->example : o->default_value;
			items = g_strsplit(shown, ",", -1);
			if (items[0] == NULL || *items[0] == '\0')
			{
				g_string_append_printf(out, "%s%s%s: []\n", indent, commented ? "# " : "", key_leaf(o->key));
				continue;
			}
			g_string_append_printf(out, "%s%s%s:\n", indent, commented ? "# " : "", key_leaf(o->key));
			for (j = 0; items[j] != NULL; j++)
			{
				g_autofree gchar *item = yaml_scalar(LATTICE_CONFIG_TYPE_STRING, g_strstrip(items[j]));

				g_string_append_printf(out, "%s%s  - %s\n", indent, commented ? "# " : "", item);
			}
		}
		else
		{
			g_autofree gchar *value = NULL;
			const gchar *shown;

			shown = (commented && o->example != NULL) ? o->example : o->default_value;
			value = yaml_scalar(o->type, shown);
			g_string_append_printf(out, "%s%s%s: %s\n", indent, commented ? "# " : "",
			                       key_leaf(o->key), value);
		}
	}
	return g_string_free(out, FALSE);
}

/**
 * lattice_config_schema_render_yaml:
 *
 * Renders the complete, commented default configuration: every option is
 * present, optional ones commented out with an example, and each carries
 * its documentation, type and allowed values.  This is exactly the text
 * of data/default-config.yaml, the same on every system.
 *
 * Returns: (transfer full): the YAML text
 */
gchar *
lattice_config_schema_render_yaml(void)
{
	return render_yaml(TRUE);
}

/**
 * lattice_config_schema_render_system_yaml:
 *
 * lattice_config_schema_render_yaml() without the options that are only
 * read on other systems (lattice_config_option_is_for_this_system()): the
 * text of `lattice --generate-yaml-config`, of a new config file and of
 * the installed default-config.yaml.
 *
 * Returns: (transfer full): the YAML text
 *
 * Since: 0.67.1
 */
gchar *
lattice_config_schema_render_system_yaml(void)
{
	return render_yaml(FALSE);
}

/**
 * lattice_config_schema_render_org:
 *
 * Renders the option reference for docs/configuration/options.org.
 *
 * Returns: (transfer full): the org text
 */
gchar *
lattice_config_schema_render_org(void)
{
	GString *out;
	guint i;

	out = g_string_new(
		"#+title: Configuration options\n"
		"#+description: Every lattice configuration option, generated from the schema\n"
		"#+authors: Zach Podbielniak\n"
		"#+created: 2026-12-07\n\n"
		"Generated by =make config-files= from =src/config/lattice-config-schema.c=; do not edit by hand. "
		"See [[file:index.org][the configuration guide]] for how the file is found, loaded and written back.\n");

	for (i = 0; i < G_N_ELEMENTS(schema); i++)
	{
		const LatticeConfigOption *o;
		g_autofree gchar *doc = NULL;

		o = &schema[i];
		doc = g_strdelimit(g_strdup(o->doc), "\n", ' ');
		if (o->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			g_string_append_printf(out, "\n%s =%s=\n\n%s\n", key_depth(o->key) == 0 ? "*" : "**", o->key, doc);
			continue;
		}
		g_string_append_printf(out, "\n- =%s= :: %s\n", o->key, doc);
		switch (o->type)
		{
		case LATTICE_CONFIG_TYPE_BOOLEAN:
			g_string_append_printf(out, "  - Type: boolean; default =%s=\n", o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_INT:
			g_string_append_printf(out, "  - Type: integer %" G_GINT64_FORMAT "..%" G_GINT64_FORMAT
			                       "; default =%s=\n", o->min, o->max, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_ENUM:
			g_string_append_printf(out, "  - One of =%s=; default =%s=\n", o->choices, o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_STRING:
			g_string_append_printf(out, "  - Type: string; default =\"%s\"=\n", o->default_value);
			break;
		case LATTICE_CONFIG_TYPE_STRING_LIST:
			if (o->default_value != NULL && *o->default_value != '\0')
				g_string_append_printf(out, "  - Type: list of strings; default =%s=\n", o->default_value);
			else
				g_string_append(out, "  - Type: list of strings; default empty\n");
			break;
		case LATTICE_CONFIG_TYPE_SECTION:
			break;
		}
		if (o->flags & LATTICE_CONFIG_FLAG_COMMENTED)
			g_string_append_printf(out, "  - Optional; example =%s=\n", o->example != NULL ? o->example : "");
		if (o->flags & LATTICE_CONFIG_FLAG_RESTART)
			g_string_append(out, "  - Takes effect after a restart\n");
		if (o->flags & LATTICE_CONFIG_FLAG_SECURITY)
			g_string_append(out, "  - Security-relevant: loosening it asks for confirmation\n");
		if (o->flags & LATTICE_CONFIG_FLAG_MACOS)
			g_string_append(out, "  - macOS only: not shown on other systems\n");
	}
	return g_string_free(out, FALSE);
}

/* ── GEnum/GFlags registration ───────────────────────────────────────── */

static const GEnumValue config_type_values[] = {
	{ LATTICE_CONFIG_TYPE_SECTION, "LATTICE_CONFIG_TYPE_SECTION", "section" },
	{ LATTICE_CONFIG_TYPE_BOOLEAN, "LATTICE_CONFIG_TYPE_BOOLEAN", "boolean" },
	{ LATTICE_CONFIG_TYPE_INT, "LATTICE_CONFIG_TYPE_INT", "int" },
	{ LATTICE_CONFIG_TYPE_STRING, "LATTICE_CONFIG_TYPE_STRING", "string" },
	{ LATTICE_CONFIG_TYPE_ENUM, "LATTICE_CONFIG_TYPE_ENUM", "enum" },
	{ LATTICE_CONFIG_TYPE_STRING_LIST, "LATTICE_CONFIG_TYPE_STRING_LIST", "string-list" },
	{ 0, NULL, NULL }
};

static const GFlagsValue config_flags_values[] = {
	{ LATTICE_CONFIG_FLAG_NONE, "LATTICE_CONFIG_FLAG_NONE", "none" },
	{ LATTICE_CONFIG_FLAG_COMMENTED, "LATTICE_CONFIG_FLAG_COMMENTED", "commented" },
	{ LATTICE_CONFIG_FLAG_RESTART, "LATTICE_CONFIG_FLAG_RESTART", "restart" },
	{ LATTICE_CONFIG_FLAG_SECURITY, "LATTICE_CONFIG_FLAG_SECURITY", "security" },
	{ LATTICE_CONFIG_FLAG_DYNAMIC, "LATTICE_CONFIG_FLAG_DYNAMIC", "dynamic" },
	{ LATTICE_CONFIG_FLAG_MACOS, "LATTICE_CONFIG_FLAG_MACOS", "macos" },
	{ 0, NULL, NULL }
};

/**
 * lattice_config_type_get_type:
 *
 * Returns: the #GType of #LatticeConfigType
 */
GType
lattice_config_type_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeConfigType"),
		                                              config_type_values));
	return (GType)id;
}

/**
 * lattice_config_flags_get_type:
 *
 * Returns: the #GType of #LatticeConfigFlags
 */
GType
lattice_config_flags_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeConfigFlags"),
		                                               config_flags_values));
	return (GType)id;
}
