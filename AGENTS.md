# AGENTS.md - lattice

Guide for agents and contributors working on lattice: a library-first Matrix client for GLib/GObject, written in gnu89 C, licensed AGPL-3.0-or-later. Nearly everything lives in `liblattice-1.0`; the `lattice` binary draws it with GTK4/libadwaita, ncursesw, (`--backend web`) a server-rendered HTMX page in a browser or (`--lrg`, only with `LRG_BACKEND=1`) libregnum on the graphics card. The protocol engine is the sibling library matrix-glib (`deps/matrix-glib`), which has its own `AGENTS.md` with its own hard rules; read it before touching anything that talks to a homeserver or holds a key. Deeper material lives in `docs/` (org-mode); the entry point is `docs/index.org`.

## Security first

lattice renders untrusted content from strangers on every sync (message bodies, HTML, display names, avatars, media, room state) and it holds end-to-end encryption state: device keys, room keys, the cross-signing and recovery secrets, access tokens. A rendering bug is a remote bug; a leaked key or token is a permanent loss of confidentiality. Every rule in this section is a hard rule. A change that breaks one is wrong even if the tests pass. The threat model is `docs/security/threat-model.org`.

### Protocol and crypto

- All Matrix protocol and all cryptography go through matrix-glib (`deps/matrix-glib`) and its `MatrixCryptoProvider`. lattice never hand-rolls crypto, never speaks the client-server API itself and never parses Olm/Megolm payloads. If lattice needs something matrix-glib cannot do, the change lands in matrix-glib first (see Versioning).
- The one local primitive outside matrix-glib is the app lock's verifier: `PKCS5_PBKDF2_HMAC()` (SHA-512), `RAND_bytes()` and `CRYPTO_memcmp()` from OpenSSL's libcrypto (a liblattice dependency for this only), never anything on the wire.
- Only `src/` (liblattice) may use matrix-glib. `clients/` never includes a matrix-glib header and never calls `matrix_*` (see Library first).
- Games (`src/game/`, `docs/games/index.org`) take all their cryptography from matrix-glib's game primitives (`matrix-game-crypto.h`: salted commitments, CSPRNG permutations, the SRA cipher as `MatrixGameSraKey`); lattice only runs the protocols. Secret game state (a Battleship board, a hand's keys) stays in memory, is wiped on free, and never reaches a log, an error or a config file. Every game event is a stranger's data: content is size-capped (`LATTICE_GAME_MAX_CONTENT`) and type-checked member by member, malformed actions are ignored (never fatal), names shown are the room's, and card work runs on worker threads only.
- Media pickers (`media`, `src/plugin/lattice-media-picker.c`): the plugin only ever passes text (URLs, titles); lattice fetches every picture (the network scope, `matrix.proxy`, no redirects, size caps), checks it (magic bytes, header size) and sends the chosen one to the room the command was typed in. Never let a plugin name the room, hand it a picture's bytes, or let a frontend load a provider's URL itself.
- Plugins are opt-in and capability-scoped (`src/plugin/`, docs/plugins/index.org, docs/security/plugin-sandbox.org): a discovered plugin never loads unless its id is in `plugins.enable`, which only the consent flow writes (`lattice_plugin_manager_approve()` after showing every permission with `lattice_plugin_capability_describe()` and `lattice_plugin_get_capability_scope()`); turning one off removes its grants. Every host function checks its capability in `lattice-plugin-host.c`; anything reaching outside lattice (`files`, `network`) must be declared in the manifest, shown in the dialog, checked on every call, and its grant must carry the scope fingerprint. Never add a host function without a capability, never let a plugin reach lattice's own directories, and never do a plugin's file or network I/O on the main loop.
- Nothing that can block runs on the main loop: no disk access (reads, writes, `g_file_test`, `stat`, directory listings, fsync), no decoding, no waiting on a child, a device or a lock held by a worker. Use `lattice_io_run_in_thread()` for lattice's own files (ordered), `g_task_run_in_thread()` for anything else, and GIO's `_async` calls; a blocking form of an API is for command-line tools and tests only and says so in its documentation. The table is in docs/architecture/index.org ("Threads: nothing that can block runs on the main loop"). A new feature that touches the disk ships with its asynchronous form and the frontends use that.
- Only `src/query/` uses liblql (LQL, search). It is linked privately: `clients/` and public headers never include `lql.h` or call `lql_*`, and a query environment never registers a file, program, git or network provider (docs/search/privacy-security.org). Search never blocks the main loop: a query executes on its own thread (`lattice_query_engine_run_async`, `g_task_run_in_thread`), reads only what `LatticeQueryContext` copied or asks the main loop for (never a main-loop object directly; weak references only), and the event index is read and written on matrix-glib's index thread (`matrix_client_query_events_async`). Never add a synchronous store call on the main loop. matrix-glib's SQL store writes on its own thread (reads on the main loop see what is queued); restore with `matrix_client_load_from_store_async()` (the synchronous `matrix_client_load_from_store()` is only for `lattice --query`), and wait for the disk with `matrix_store_flush_async()`, never `matrix_store_flush()`, outside tests.
- matrix-glib's own rules apply unchanged inside lattice: TLS verification is never disabled, plain `http://` only for loopback homeservers and only when `matrix.allow_insecure_loopback` is on, secrets wiped with `matrix_secure_*`, constant-time comparison of secret-derived values.

### AI (`AI=1`)

- AI is opt-in twice: the build (`make AI=1`, never auto-detected) and `ai.enabled` (off). Only `src/ai/lattice-ai-glib.c` includes `<ai-glib.h>`; ai-glib is linked privately (`--exclude-libs`) and `make layering-check` keeps it out of `clients/` and public headers. Details: `docs/ai/`.
- The gate is the library's (`lattice_ai_check()`, `src/ai/lattice-ai-policy.c`), never a frontend's: every feature has a switch per room kind (`ai.features.<f>.unencrypted|encrypted`); every encrypted switch, triage and call notes default to off; a room this device does not know is encrypted; a request can only make itself stricter. Never add a feature that skips the gate, and never default an encrypted switch on.
- Local means Ollama or an OpenAI-compatible server at a loopback address (read from the URL, never resolved) with a model that is not an Ollama cloud model (`:cloud`, `-cloud`); the policy and the backend must both agree. Anything else is remote and needs an agreement in `ai.confirmed` (one step; two for encrypted rooms, the second headed "ARE YOU REALLY SURE!?"); an encrypted room needs one even locally. An agreement names the room kind and the destination; never widen what one covers.
- Room text is untrusted: it goes to a model only inside the nonce-fenced block (`lattice_ai_prompt_data()` / `_text()`), answers are cleaned (`lattice_ai_output_clean()`) and shown as text, never markup, and nothing an answer says is sent, run or opened (an ask-history query is checked LQL, shown, not run). A CLI agent runs only with `tools-disabled` (ai-glib refuses one that cannot honour it).
- Keys live in the secret store (account `lattice-ai`), are wiped after use, and never reach the config or a log; ai-glib gets a hermetic config (`ai_config_new_empty()`), so no environment variable or ai-glib config file can redirect a request.
- Audio never goes to a model: it is transcribed here, through an argv (no shell) with the file's absolute path, in a 0700 private directory wiped when the request ends. Nothing AI does blocks the main loop.

### Secrets

- Secrets (access and refresh tokens, passwords, device and room keys, the store key, recovery keys and passphrases) never appear in config files, logs, `GError` messages, notifications, window titles, toasts or screenshots. The schema enforces the config side by design: there is no option that can hold a secret, and none may be added.
- Notification text is a leak path for decrypted content: `notifications.show_content` defaults to `false`, so plaintext never reaches the notification daemon, the lock screen or its logs unless the user opts in.
- Secret storage is libsecret by default (`security.secret_backend: libsecret`), or a start-up passphrase (`passphrase`, asked through the frontend's `LatticeSecretPrompt`) on keyring-less systems, and always on macOS and Android (`lattice_secret_backend_is_passphrase_internal()`, which every reader of the option uses). On Android nobody types that passphrase: `LatticeSystemKey` seals it with a Keystore key that needs the fingerprint or the screen lock (docs/accounts/index.org, "The system's key"); never log, store or show it. Access and refresh tokens and the store key live only there; `accounts.yaml` holds user ids and homeservers. The encrypted local store (SQLCipher via orm-glib) is matrix-glib's, keyed with 32 random bytes from the secret store; lattice never opens a second, unencrypted store of message content. Tests search every file lattice wrote for the tokens; keep them passing.
- The SSO/OIDC loopback redirect listener (`src/account/lattice-loopback.c`) binds 127.0.0.1 only, uses a random path, accepts only `GET` with the exact `Host`, checks the state in constant time and closes after one accepted redirect. Never loosen any of these. Every transport lattice makes gets `matrix.proxy` (`lattice_transport_configure_internal()`); one that cannot be used blocks connecting (fail closed); never "fall back" to a direct connection.
- Uploads go through `src/media/` (`media.strip_metadata`): an image that cannot be parsed is refused, never uploaded with its metadata.
- Logs never contain tokens, keys or message content, at any `logging.level`, including `debug` and `-DLATTICE_DEBUG` builds.

### Secure defaults

- The schema (`src/config/lattice-config-schema.c`) ships the strictest reasonable defaults: `security.share_keys_with: verified`, `security.accept_forwarded_keys: own_verified`, `security.verify_unencrypted: false`, `security.url_previews: false`, `matrix.allow_insecure_loopback: false`, `media.strip_metadata: true`, `notifications.show_content: false`, `security.dehydrated_device: false`. `test-config` (`/config/secure-defaults`) pins them.
- Every option that weakens a protection carries `LATTICE_CONFIG_FLAG_SECURITY`. A frontend that lets the user change such an option must ask for confirmation before loosening it (tightening needs no confirmation). The full list is `docs/security/secure-defaults.org`. Never loosen a default in the schema to make a feature easier.
- URL previews are never fetched in encrypted rooms, whatever the option says: the bridge does not ask, and matrix-glib refuses too. Preview text is cleaned to one bounded line (=LatticeUrlPreview=), images are =mxc://= only and drawn through authenticated media.
- The app lock (=security.app_lock=, =src/security/lattice-app-lock.c=) keeps only salted PBKDF2-HMAC-SHA512 verifiers (OpenSSL, =LATTICE_APP_LOCK_ITERATIONS= = 600000 rounds, =CRYPTO_memcmp=): the app-lock PIN's in the secret store, the start-up passphrase's in memory only. Never store a PIN, never lower the iteration floor, never log an attempt. While locked both frontends hide every room and the bridge strips notifications to "New message".

### Untrusted content

- Inbound HTML (`formatted_body`) is rendered only after the allowlist sanitizer (`src/render/lattice-html-sanitizer.c`, `docs/rendering/index.org`): known-safe tags and attributes, everything else dropped or escaped. Never a denylist, never "strip `<script>`". Frontends draw `LatticeTimelineItem:markup` or the `LatticeRichText` spans, never the raw `formatted_body`.
- Remote images are never fetched from `http(s)://` URLs found in content; only `mxc://` media, through matrix-glib's authenticated media path. No tracking pixels, no IP leaks to third parties.
- Untrusted text never reaches a markup parser unescaped (Pango markup, GTK CSS, terminal escape sequences). A label that cannot parse falls back to plain text; the TUI strips control characters before drawing.
- Media from strangers is size-bounded before decode and decoded at display size (`media.auto_download_max_mb`, `stickers.max_size_kb`).
- Animated images are decoded only by the library (`lattice_media_decode_animation()`, glycin's sandboxed loaders): input capped and sniffed, the source size checked from the header before any frame, every returned frame's format, size and length checked, at most `LATTICE_ANIMATION_MAX_FRAMES` frames and `LATTICE_ANIMATION_MAX_BYTES` decoded (refused whole, never cut short), delays floored. Never use gdk-pixbuf's (deprecated) animation API, never select glycin's unsandboxed loader, and never show glycin's error text. macOS has no glycin: there ImageIO decodes, only in the loader process of `lattice-animation-darwin.c`, which denies itself everything before it reads the image; never decode frames there without that sandbox, and frontends ask `lattice_app_can_animate_in_room()` first (`media.macos.animate_encrypted` is off and `SECURITY`). Frontends play frames only while one is on screen (`docs/media/animated-images.org`).
- HEIC (iPhone photos) is decoded only by glycin's sandboxed loader, Android's decoder or WebKit's process on iOS (`clients/ios/lattice-ios-heic.m`), never by a gdk-pixbuf loader in this process; without one it is refused in words the frontend shows (`docs/media/animated-images.org`, "HEIC photos").
- Text files are previewed only when the user opens one (`src/media/lattice-file-preview.c`, `docs/media/file-preview.org`): at most `LATTICE_FILE_PREVIEW_MAX_BYTES` (HTML: `_MAX_HTML_BYTES`), valid UTF-8 without NUL bytes, and always through the sanitizer; never draw a file's text another way, and never give `.html` to a browser engine.
- PDFs are read only by poppler's tools in the bubblewrap sandbox of `src/media/lattice-document-sandbox.c` or by Android's PdfRenderer; never link a PDF library, never run a tool without the sandbox, and check what it answers.
- Custom emoji (`<img data-mx-emoticon>`) survive the sanitizer only with an `mxc://` source; their height is bounded (256 px) and a width is never kept. Any other source falls back to the shortcode as text; every newly allowed attribute gets negative tests in `test-render-sanitizer` / `test-emotes`.
- Locations never load a map: coordinates are text, and the OpenStreetMap or `geo:` link opens only on the user's click. `geo:` URIs go through matrix-glib's parser before anything is drawn. The location portal is asked only on "Use my location" and is never auto-started.
- Room previews and space hierarchies are a stranger's data: names and topics are cleaned to one line, avatars are `mxc://` only, `via` lists hold server names only (at most `LATTICE_SPACE_MAX_VIA`), and a space can only pull rooms the account already holds into its room-list filter.
- Server ACL entries are validated in the library before anything is sent, and an ACL that would deny the own server is refused (matrix-glib) with nothing sent. Tombstone links (successor and predecessor) are shown only when matrix-glib validated both rooms. Report, knock and deactivation reasons are never logged.
- Notification decisions use the account's push rules evaluated by matrix-glib on the decrypted plaintext (never twice per event); keywords are validated in the library before a request is built.
- Uploads (attachments, stickers, avatars, published packs) are checked against the server's `m.upload.size` before anything is sent (`LATTICE_ERROR_TOO_LARGE`).

### The web frontend

- `lattice --backend web` (`clients/web/`, `docs/frontends/web.org`, `docs/security/web-frontend.org`) is an HTTP server in the process that holds decrypted messages; every rule here is pinned by `tests/test-web.c`. `web.listen` defaults to `127.0.0.1` and is `SECURITY`-flagged; an address that is not loopback (`lattice_net_address_is_loopback()`) is asked for on the terminal at every start, and refused without a terminal. Never weaken this.
- A per-launch access token (`htmx_secret_new_hex()`, kernel randomness, compared with `htmx_secret_equals()`) is printed to the terminal only, never put in a page, header or log; it is traded for a session id in an `HttpOnly`, `SameSite=Strict` cookie. Every route but `/login` and the static files needs the session; every POST needs the session's `HtmxCsrf` token and, when sent, a same-origin `Origin` / `Sec-Fetch-Site`; on loopback the listener serves under a per-run private name (`lattice_net_new_private_host()`, `<32 hex>.localhost`) and the `Host` must be exactly that (`lattice_net_host_is_name()`; never `127.0.0.1` or `localhost`, whose cookies every other port of the computer would receive), off loopback it must pass `lattice_net_host_is_allowed()` (IP literals or `localhost` with the exact port, never a name: DNS rebinding); bodies over `web.max_request_kb` or chunked are refused before they are read.
- Pages carry a strict CSP (`default-src 'none'; script-src 'self'; style-src 'self'; ...`): no inline script, no `style` attribute, nothing from another origin; htmx is served from the binary (`data/web/htmx.min.js`), never a CDN, configured with `allowEval: false` and no history cache. Message HTML is `lattice_rich_text_get_html()` only; every other string goes through htmx-glib's escaping. `Cache-Control: no-store` on every answer.
- The web backend is explicit-only (`lattice_backend_get_explicit_only()`): never the fallback for a missing display.

### The daemon

- The daemon (`src/ipc/`, `docs/architecture/daemon.org`) hands decrypted messages to its clients over a unix socket. The socket is `0600` in a `0700` directory in `$XDG_RUNTIME_DIR`, made with that mode, and `lattice_ipc_link_check_peer()` compares user ids on every connection, both ways. Never listen on TCP, never loosen a mode, never skip the check.
- No access token, room key or store key ever crosses the socket, and no method may ask for one. What the user has to see or type crosses once, to or from the one client it concerns: a password, the passphrase, the new recovery key, a QR sign-in's code. `secrets.*` serves only the owners `lattice-plugins` and `lattice-ai`. `/daemon/socket` in `tests/test-daemon.c` searches what a client receives; extend it with every new method that returns account data.
- A question one client's request causes (a password for recovery) is asked in that client only, and its Cancel cancels the request.
- The daemon decides, a client asks. The unverified-session gate runs again in the daemon (`trusted()` in `lattice-daemon-methods.c`) on every method that sends content: a new one that skips it is a hole. "Send anyway" names the sessions the user was shown.
- Only the process that holds `lattice_instance_lock()` opens the store: the daemon, or a `--standalone` frontend. A client never does, and never writes `accounts.yaml`.
- A new feature that uses the Matrix client works through the daemon in the same change: the public function asks (`lattice_remote_ask_internal()`), the daemon runs the same function, and its test runs both ways (`make test`, `make test-through-daemon`). What a client cannot do says so; it never reads as "signed out", "off" or "no results".
- What a client shows of a room may still be on its way: a dialog that writes settings back waits for `lattice_room_get_ready()`, or it saves blanks over them.
- With `security.app_lock` and a passphrase store a client starts locked, because the daemon may have been given the passphrase long ago; it opens with that passphrase.
- A call runs in the daemon and ends when no client shows it: a microphone is never open without a window or terminal that says so.

### The libregnum frontend

- `lattice --lrg` (`clients/lrg/`, `docs/frontends/lrg/`, `docs/security/lrg-frontend.org`) draws with a game engine that has a markup of its own. Nothing from a room ever reaches libregnum's BBCode, Markdown or animated-text parsers: messages, names and topics are drawn from `LatticeRichText` spans or as plain text through `LrgTextLayout`. `/lrgui/hostile-text` pins it.
- While locked, the panels are not laid out (nothing may blur through the glass), textures are dropped, no particle tells that something arrived, and keys reach only the lock's entry (`/lrgui/lock`).
- Scenes and shaders come only from the user's scenes folder: paths through `lattice_path_resolve_inside()`, sizes capped, never from a room, a plugin or the network. A shader from a file is compiled by itself (`lrg_paint_renderer_check_effect()`) before it joins the others.
- It tells the daemon who looks: `lattice_lrg_set_focused()` from every turn of the loop, `lattice_app_open_room()` with the room shown or `NULL`. Missing either swallows notifications (`/lrgui-live/looking`). A sign-in page covered by the lock or the passphrase question is parked, never dropped.
- Masked entries are emptied with `take_secret()`; a page answers from the main loop (`ask()` in `lattice-lrg-dialog.c`), never while the canvas still hands an event to a widget the answer removes.
- What acts on a message goes through `lattice_lrg_message_action()`, which asks `lattice_commands_message_actions()` first; menus, pickers and the viewer keep a message's key, never a row or an item, and `leave_room()` and the lock close them. Files wait on the chat controller of the conversation they were meant for. The microphone opens only in `lattice_lrg_voice_record()`, from a button or a command, and `lattice_lrg_voice_leave()` closes it with the room and the lock.
- Pages with rows are `LatticeLrgForm`s (`docs/frontends/lrg/architecture.org`): `fill()` shows what is, never what was wished for; an answer that comes later holds the page and looks at `form->closed` before it opens anything; what cannot be undone asks through `lattice_lrg_ask_full()`. Options are changed only with `lattice_lrg_change_setting()`, a plugin is granted something only after `lattice_plugin_describe_consent()` was shown, and a room's settings wait for `lattice_room_get_ready()`.
- A conversation is a `LatticeLrgPane`: `self->pane` is the focused one, an event belongs to `view->pane`, and an answer that comes later finds its pane by room or controller, never by a kept pointer. Only the focused pane marks read (`/lrgui-live/looking`). Text from a model is drawn as text, goes only into the draft it came from, and a query it wrote is shown, never run.
- An open microphone is always in sight: a new layout without panes, or a page over everything, keeps the strip, the rail's mark or the card (`/lrgui/call`). Cameras open from a button only. Pictures of a call, a video or a camera go through `lattice_lrg_media_frame()`, which checks their size, and are given back when nobody sees them.
- Input is polled once a frame: `EndDrawing()` polls, and a second poll throws away what came in between. Keys go through `feed_keys()` in the order they were typed. The script's input goes in after the window library, so what gets lost before shows only with real hands: the `hands-*` runs of `lrg-drive` (`tests/gi/real-input.py`).
- A notification is never "critical" (urgency 2), not even a mention or a ring: desktops and gowl show those through Do Not Disturb.
- The headless script (`LATTICE_GUI_SMOKE_KEYS`, `lattice-lrg-script.c`) does nothing without `LATTICE_SCREENSHOT`, and never prints what `USER` and `PASSWORD` type.

### Microphones, editors and other local hand-offs

- The microphone is opened only by an explicit user action (GTK's microphone button, the terminal's =/voice=) and closed when the recording stops; nothing records in the background. Recordings go to =lattice_voice_recording_path_new()= (a private =0700= directory) and are wiped by the library once read for the upload or discarded. Tests never open a real microphone: they run =lattice_voice_pipeline_description()= with =audiotestsrc=.
- The external editor (=composer.editor=, =src/util/lattice-editor.c=) gets the draft in a =0600= file inside a fresh =0700= directory; every file there is overwritten and removed afterwards, on every path. The command is split with =g_shell_parse_argv()= and never run through a shell.
- =logging.file= is created =0600= (its directory =0700=), never through a symbolic link; a file that cannot be opened closes the old one rather than keep writing there.

### Plugins and sticker packs

- Plugins are untrusted code (`src/plugin/`, details in `docs/plugins/index.org` and `docs/security/plugin-sandbox.org`). Lua plugins run on LuaJIT with `io`, `package`, `ffi`, `jit` and `debug` never opened, `os` reduced to `time`/`clock`/`date`, text-only `load` (never bytecode: LuaJIT does not verify it), the JIT off, an instruction budget (`plugins.lua_max_instructions`) and an allocator-enforced memory limit (`plugins.lua_max_memory_mb`). Tallow plugins run on suet (`TallowSuet` from `deps/tallow`) with `sandbox` and `restrict-gir` on and an empty GIR allowlist, a step budget (`plugins.tallow_max_steps`) and a memory limit (`plugins.tallow_max_memory_mb`); no Tallow capability (`fs`, `net`, `exec`, `env`, `ffi`, `gui`) is ever granted. Never open another Lua library or grant a Tallow capability to make a plugin feature easier: add a capability-gated host function instead.
- The host API is implemented once (`src/plugin/lattice-plugin-host.c`) for both runtimes; every function that reaches outside the sandbox checks the plugin's grants there first. Capabilities are deny-by-default: a plugin holds one only when its manifest requests it and `plugins.grants` lists `plugin-id:capability` (`read_messages`, `send_messages`, `notify`, `storage`, `network`, `commands`, `files`, `widgets`, `media`). Granting is consent: both frontends show what a capability allows (`lattice_plugin_capability_describe()`) and ask before writing the grant. `network` (`lattice.http_get()`) is https only, through `matrix.proxy` (a proxy that cannot be used means no network, never a direct connection), count- and size-capped; timers (`lattice.set_timer()`) are per plugin, bounded and dropped with the plugin. A refused call fails with `LATTICE_ERROR_DENIED` and leaves the plugin loaded; a crashing, over-budget or over-memory plugin fails with `LATTICE_ERROR_PLUGIN`, is unloaded for the session and never takes the client or other plugins down.
- A secret setting's value is put into requests by lattice only, to its `for` site only, where its `as` says (a header, `query:NAME`, or the `{key}` path segment); a `{key}` URL to any other site is refused unsent, and the URL carrying a value is never logged or handed to the plugin.
- Plugins never see tokens, keys, the store, other plugins' storage or the config file (`config_get` reads `ui.*` only). Message content reaches them only through hooks gated by `read_messages`. Logs name the plugin and hook, never the failure text (it may quote message content).
- Manifest and sticker paths go through `lattice_path_resolve_inside()`: relative only, no `..`, symlinks resolved and kept inside the directory. Sticker images are identified by magic bytes (PNG, JPEG, GIF, WebP), size-capped before reading and dimension-bounded before decoding; remote images are `mxc://` only; `.zip` imports accept regular files only, with per-entry, count and total caps, into a private staging directory.
- C functions called from Lua never hold `g_auto*` resources across a Lua error: `lua_error` unwinds with `longjmp` and skips cleanup attributes. Compute, free, then raise.

### Files and themes

- Config writes are atomic (`lattice_file_write_atomic()`: temp file, fsync, rename), mode `0600`, and create missing directories `0700`. `lattice_config_save()` refuses with `LATTICE_ERROR_CONFLICT` when the file changed on disk since it was loaded; never "fix" that by overwriting. `lattice_config_save_async()` reads the changed file again and puts only the options this process set on top; one that cannot be parsed is left alone. Every `LatticeApp` follows its file.
- A config found in a system directory (`$XDG_CONFIG_DIRS`, `/etc`) is read but saved to the user path; lattice never writes to `/etc`.
- Theme files are size-capped (256 KiB) and must be UTF-8 without NUL bytes. lattice's own colour table comes from `@define-color name #hex;` lines only; the rest of a `.css` theme is handed to GTK, but only after `lattice_theme_check_css_internal()` (`src/theme/lattice-theme-import.c`): CSS that could load another file (`@import`, `url()`, also written with escapes) or that is malformed (unclosed comments, strings or `url(`, a trailing escape: GTK's parser can loop on these) is reduced to its validated colours, from shipped, hand-placed and imported files alike. Invalid files are skipped with a warning.
- JSON themes (`src/theme/lattice-theme-json.c`) hold only a name, a variant and validated hex colours; lattice writes their CSS itself. Imports (`lattice_app_import_theme_async()`) refuse CSS that restyles more than colours with `LATTICE_ERROR_NEEDS_CONFIRMATION` until `LATTICE_THEME_IMPORT_ALLOW_STYLES`; the file name comes from `nick_from_label()` (`[a-z0-9-]` only) and never takes a built-in or shipped theme's nick, so an import never replaces one.
- `lattice_path_expand()` expands only `~` and `~/`: config values are data, not shell input. Nothing in lattice passes a config value to a shell.

### Build hardening

- The hardening flags in `config.mk` (`-fstack-protector-strong`, `-fstack-clash-protection`, `-D_FORTIFY_SOURCE=3` in release, full RELRO with `-z now`, `-z noexecstack`, `-pie` for the binary, `-fcf-protection=full` on x86_64, `-mbranch-protection=standard` on aarch64) are never removed or weakened, and never removed "temporarily" to silence something.
- yaml-glib is linked into liblattice privately (`--exclude-libs,libyaml-glib-1.0.a`) so nothing can interpose on it.

### Tests are hermetic

- Account and bridge tests run a real `MatrixClient` against matrix-glib's in-process mock homeserver on 127.0.0.1 (`tests/lattice-test-homeserver.h`, which includes `deps/matrix-glib/tests/mock-homeserver.c`); E2EE tests run several real accounts against `tests/lattice-test-e2ee.h`. Tests may include matrix-glib's public headers (`clients/` may not), never its private ones or `_internal` symbols. Never point a test at a real homeserver.
- The one exception is `make test-integration` (opt-in, never in `make tests`): `tools/lattice-integration.sh` starts a throwaway Synapse (the image pinned in `SYNAPSE_IMAGE` in the script) in a **rootless** podman container published on 127.0.0.1 only, on a podman-chosen port, with a generated `homeserver.yaml` (no federation, no open registration, a random shared secret per run), registers two users through the shared-secret admin API, runs `tests/integration/test-synapse.c` (public liblattice API only, memory-only secrets, private `HOME`/XDG) and removes its uniquely named container and scratch data on every exit path. Never touch other containers; never use docker; never weaken any of these. The test binary refuses any `HS_URL` that is not `http://127.0.0.1:<port>`. Agents do not pull the image or run it without the user's go-ahead (it downloads an image). Details: `docs/development/integration.org`.
- `make gui-smoke` (`LATTICE_GUI_SMOKE=1`) is the only path where the GTK frontend signs in by itself, and only to `tests/lattice-mock-hs` on 127.0.0.1, under `tools/lattice-headless.sh`, with memory-only secrets; the knobs do nothing without `LATTICE_SCREENSHOT`.

### End-to-end encryption

- Every E2EE decision is liblattice's (`src/security/`, the bridge): what is verified, what the shields say, whether a send needs confirmation, the policy. Frontends draw `LatticeSecurityCenter` / `LatticeVerificationSession` and never decide.
- Recovery keys and passphrases are never logged, stored or put in an error; they are wiped (`lattice_secret_free()`, `matrix_secure_free_string()`) as soon as they are used. The recovery key is shown once, with a copy action and an explicit "I saved it". Terminal input of secrets is masked and wiped from the line editor.
- A badge or shield never claims more than matrix-glib verified: unknown sessions count as unverified; only `MATRIX_EVENT_VERIFICATION_VERIFIED` is drawn as verified.
- The QR module bitmap carries a one-time secret: it is wiped on free and never written anywhere (screenshots use the demo's stand-in code). Scanned codes are decoded only by liblattice (`lattice_qr_decode_*()`: zbar with `ZBAR_CFG_BINARY` and only QR enabled, input size-bounded before decoding, payload length checked, wiped on free) or checked by `lattice_qr_payload_from_scanner()` (GStreamer's `zbar` element, `symbol-bytes` only, never the lossy text `symbol`); frontends never parse a payload.
- Sign in with QR (`LatticeQrLogin`, MSC4108): the payload and module bitmap are one-time secrets, wiped on free and never saved (screenshots use `lattice_qr_login_new_demo()`); the side showing the code acts on nothing before the check code is confirmed; it is offered only when the server supports next-gen auth device authorization.
- Dehydrated devices (`security.dehydrated_device`, MSC3814): the dehydration key lives in secret storage and never crosses lattice code; matrix-glib creates, rotates and rehydrates.
- Calls (`src/call/`, `docs/calls/index.org`): MatrixRTC, LiveKit signalling, media keys and frame encryption are matrix-glib's RTC library; lattice never handles a media key or an SFU token. A call in an encrypted room this session cannot encrypt for (its crypto state is not `READY`) is refused (`LATTICE_ERROR_DENIED`) unless `calls.allow_unencrypted` (a `SECURITY` option) is on, and then needs a per-call confirmation (`LATTICE_ERROR_NEEDS_CONFIRMATION`, `lattice_call_confirm_unencrypted()`); never loosen this gate. The camera never starts by itself (a voice call has no camera track; answering a ring turns it on only with `calls.default_camera_on`); frontends show a privacy notice when it turns on. An older-style call whose first member names another server's call service is joined through it only after a per-call `LATTICE_ERROR_NEEDS_CONFIRMATION` / `lattice_call_confirm_call_server()` (or on our own service with `lattice_call_use_own_call_server()`); never trust a room-proposed transport automatically, and never send the OpenID token to one. Participant names come from room members, never from the SFU (one with no call membership is an unknown, unverified participant); video frames reaching frontends are size-checked (`LATTICE_CALL_MAX_FRAME_SIDE`). Tests and the demo never open a real microphone or camera: tests join with `lattice_call_set_media_enabled(FALSE)` against mock SFU/JWT services on 127.0.0.1, the demo plays `videotestsrc`/`audiotestsrc`. The screen is never captured without asking: only the user's own action (the share button, `/screenshare`) starts a share, always through the desktop's XDG ScreenCast portal (`LatticeScreenCast`, `src/call/lattice-screen-cast.c`) with `persist_mode` 0 and never a `restore_token`, so the desktop's picker shows every time; never add a remembered or automatic share. Tests never touch a real portal, screen or PipeWire (`test-screen-cast` runs a fake portal on a private `GTestDBus` bus); the demo and screenshots share `videotestsrc` patterns.
- Deactivation is gated in the library by the typed user id (`lattice_account_deactivation_confirmed()`); frontends cannot skip it. Passwords for UIA and password changes are wiped after use.
- Chat export (`src/export/`) is plaintext: an end-to-end encrypted room is refused with `LATTICE_ERROR_NEEDS_CONFIRMATION` until the frontend has asked and set `LatticeExportOptions:confirmed`; files are written atomically, mode `0600`, media into a `0700` sibling directory under names lattice chooses. Bodies go into org example blocks with comma escaping and one-line values get org's zero-width-space escape; HTML goes through the sanitizer and a CSP without remote resources. Never weaken the gate or the escaping; extend `tests/test-export.c` with every new hostile case.
- `make tests` runs every test binary under `env -i` with a private `HOME`, `XDG_CONFIG_HOME`, `XDG_DATA_HOME`, `XDG_CACHE_HOME`, `XDG_CONFIG_DIRS`, `XDG_RUNTIME_DIR` and `TMPDIR` per binary, no `DISPLAY`, no `WAYLAND_DISPLAY`, no session bus, and `G_DEBUG=fatal-criticals`. A test must never touch the developer's real config, keyring, display or network. Backends in tests are fakes.
- Changes to config parsing, theme parsing, the sanitizer, plugin sandboxing or anything else that reads untrusted input need negative tests (malformed, oversized, binary, wrong-type, out-of-range input), not only happy paths.

### GUI runs never touch the developer's live display

- Every GUI test, screenshot or smoke run goes through `tools/lattice-headless.sh` or `make screenshots`. Never run `build/release/lattice` (or `make run`) on the developer's real display from an agent; `make run` is for the human at the keyboard only.
- `tools/lattice-headless.sh` runs the command through `xvfb-run`: the headless-mutter one from the maintainer's dotfiles (`~/bin/scripts/xvfb-run` on `PATH`, else the copy `tools/xvfb-run`; `$LATTICE_XVFB_RUN` names another). It gives a private `0700` `XDG_RUNTIME_DIR`, a headless mutter (no output, no Xwayland) on a private Wayland socket, and a private session bus with **no service directories**, so no portal, gvfs, dconf or a11y service can be activated: a stray `xdg-document-portal` would unmount the real `/run/user/<uid>/doc` and break every flatpak. `DISPLAY`, `WAYLAND_DISPLAY` and `DBUS_SESSION_BUS_ADDRESS` are stripped for the child only; nothing is exported to systemd or D-Bus activation environments. Never start `dbus-run-session`, `dbus-daemon` or `mutter` yourself, and do not weaken any of this. Details: `docs/security/headless-testing.org`.

### Reporting vulnerabilities

Report suspected vulnerabilities privately to the maintainer (Zach Podbielniak). Do not open a public issue, merge request or commit message describing an unfixed vulnerability.

## Library first

- Nearly all functionality lives in `liblattice-1.0.so` (GIR namespace `Lattice-1.0`, pkg-config `lattice-1.0`, umbrella header `<lattice.h>`): configuration, themes, backend selection, and as they land accounts, sync, room and timeline models, commands, plugins and stickers.
- The `lattice` binary is presentation only. `clients/main.c` parses options and calls liblattice; `clients/gtk/`, `clients/tui/`, `clients/web/` and `clients/lrg/` draw and route input. If a frontend needs a decision (what to show, what an action does, which backend runs, whether a value is valid), the decision is a liblattice function both frontends call.
- `clients/` includes only `<lattice.h>` plus its toolkit. It never includes a matrix-glib header, never calls `matrix_*`, never defines `LATTICE_COMPILATION`.
- `src/` never includes a toolkit header (`gtk`, `adwaita`, `ncurses`, `curses`) nor an htmx-glib header; htmx-glib is the web frontend's toolkit and is linked into the binary only. The same holds for libregnum and graylib, which only `clients/lrg/` may include; its `*-model.[ch]` may not, so they are tested in every build.
- `make layering-check` enforces these rules by grep and is part of the release gate. A `make GTK=0 TUI=0 clean lib` build must produce a toolkit-free liblattice; it is part of the release gate too.
- New features land in `src/` first, with headless tests against the library API, and only then get a GTK and a TUI presentation.
- Frontends are `LatticeBackend` subclasses registered in the app's `LatticeBackendRegistry`. The binary registers `gtk4` (alias `gtk`), `tui`, `web` (alias `htmx`, explicit-only) and, with `LRG_BACKEND=1`, `libregnum` (alias `lrg`, explicit-only); downstream tools (or future plugins) may register their own, but may not take a name or alias already registered.

## Build and test

All builds use GNU make (4.3 or newer) and gcc; there is no meson. macOS builds with clang and Homebrew with the same commands (`make install-deps`, `make`; an old make hands the run to Homebrew's `gmake`; `Formula/lattice.rb`, `docs/development/macos.org`): `DARWIN` in `config.mk` (from `uname`, never passed) holds the differences, `src/compat/lattice-darwin.h` the missing libc calls; never an `#ifdef __APPLE__` in a submodule. Android is asked for (`ANDROID=1`, `docs/development/android.org`): `android.mk` hands this tree to libredroid, whose make runs the ordinary Makefile again with `ANDROID_STAGE=program`; GTK only, `git add` new files first. Windows is asked for too (`WINDOWS=1`, `docs/development/windows.org`): GTK only, cross-built in `ci/windows/Containerfile` against MSYS2's libraries, no daemon; the missing POSIX calls are in `src/compat/lattice-windows.[ch]`, never an `#ifdef _WIN32` in a submodule, and no path on Windows may be a fixed `/etc` or `/usr` (any user can make `C:\etc`). `make help` lists every target with its description (generated from the `.PHONY: target ## description` lines, so it cannot drift).

```sh
git submodule update --init --recursive  # deps/matrix-glib, deps/tallow, deps/yaml-glib, deps/orm-glib, deps/htmx-glib, deps/luajit (Android only)
make                                     # deps, liblattice (.a, .so, .pc, GIR/typelib) and the lattice binary
make lib                                 # liblattice only
make tests                               # build and run the hermetic suite (`make test` is an alias)
make DEBUG=1 ASAN=1 UBSAN=1 tests        # debug + AddressSanitizer + UBSan (GIR off automatically)
make valgrind [T="account plugin-*"]     # test programs under Valgrind, for what a change touches (opt-in, slow); docs/development/valgrind.org
make gir                                 # build/release/Lattice-1.0.gir and .typelib
make gi-check                            # exercise the typelib from python3-gobject (scratch HOME, no display)
make ANDROID=1 [ANDROID_ARCH=x86_64] LIBREDROID_DIR=/path all  # the GTK frontend as an APK, build/release-android-aarch64/
make WINDOWS=1 all | windows-package     # lattice.exe (build/release-win-x86_64/), + zip and installer; docs/development/windows.org
make WINDOWS=1 windows-check             # its test programs under Wine, in a prefix of their own (no display, no session bus)
make appimage | appimage-check          # one file for other distributions (build/appimage/dist/), + the GUI smoke test with it; docs/development/appimage.org
make deps                                # build the vendored yaml-glib, matrix-glib and (SUET=1) tallow
make config-files                        # regenerate data/default-config.yaml and docs/configuration/options.org
make layering-check                      # library-first rules (see above)
make docs-check                          # every public header is mentioned under docs/
make screenshots                         # render docs/screenshots/*.png on a private headless display (+ TUI text capture)
make tui-smoke                           # drive `lattice --demo --backend tui` in a private tmux (opt-in)
make gui-smoke                           # GTK signs in to a mock homeserver on a headless display (opt-in)
make gui-drive                           # GTK demo clicked through over AT-SPI on a headless display (opt-in)
make web-smoke                           # `--demo --backend web` over HTTP with curl, + a headless WebKitGTK screenshot (opt-in)
make LRG_BACKEND=1 [LRG_DIR=/path]       # also the libregnum frontend (`lattice --lrg`), from ../libregnum by default
make lrg-cli-check                       # every way to ask for it, on a build with or without it
make LRG_BACKEND=1 lrg-smoke lrg-drive   # sign-in and an encrypted message; the demo by mouse and keys; headless (opt-in)
make LRG_BACKEND=1 lrg-screenshots       # docs/screenshots/lrg-*.png, headless
make test-integration                    # E2EE against a real Synapse in rootless podman (opt-in; pulls an image)
make integration-bin                     # build that test binary only (no container, no network)
make check-submodules                    # warn when a submodule is not at the recorded commit
make version                             # print VERSION from config.mk
make install PREFIX=/usr/local           # binary, library, headers, .pc, GIR, default config
make uninstall PREFIX=/usr/local
make install-local                       # ~/bin/lattice (LOCAL_BINDIR=), desktop entry + icon in ~/.local/share (LOCAL_DATADIR=), + install-plugins
make uninstall-local
ci/lattice-ci.sh <job>                   # a CI job by hand (build-tests, sanitizers, no-toolkit, checks, screenshots, ...)
make list-deps [DISTRO=fedora|debian|arch|macos]     # print the distro build packages
make install-deps [DISTRO=fedora|debian|arch|macos]  # install them; refuses on ostree/bootc hosts
make run ARGS="--backend tui"            # interactive use only, on YOUR display; never from an agent
                                         # (`--demo` opens the offline demo account)
make help
```

- Options: `GTK=0|1`, `TUI=0|1` (auto-detected from pkg-config), `WEB=0|1` (the browser frontend: builds `deps/htmx-glib` as a static archive linked into the binary only and compiles `data/web/` into a GResource; needs nothing beyond liblattice's libsoup-3.0 and json-glib-1.0 plus `glib-compile-resources`; auto when the submodule is checked out; `WEBKIT=0|1` builds `tools/lattice-web-shot.c` against webkitgtk-6.0 for `make web-smoke`'s screenshot, a build tool only, Fedora `webkitgtk6.0-devel`), `LRG_BACKEND=0|1` (the libregnum frontend; 0 and never auto-detected; `LRG_DIR=/path` names the libregnum checkout, default `../libregnum`, at least 0.38.1; not a submodule and never to become one; a missing checkout is an error; the archive is built in place by `tools/lattice-lrg-lib.sh` with libregnum's own defaults, linked into the binary only with hidden symbols, and brings the binary's one yaml-glib, which `lrg-yaml-check` requires to contain ours), `GIR=0|1` (auto-detected; forced off under sanitizers), `SPELL=0|1` (spell checking: enchant-2 in liblattice for the terminal composer, and libspelling-1 on a GtkSourceView in the GTK composer when it is installed; auto), `PIXBUF=0|1` (gdk-pixbuf image decoding: uploads (BlurHash, compression) and display (`lattice_media_decode_image()`); auto), `GLYCIN=0|1` (animated images: every frame of a GIF, WebP or APNG through glycin-2's sandboxed loaders, `lattice_media_decode_animation()`; without it they show their first frame; Fedora `glycin-devel`, runtime `glycin-loaders`; auto), `QRENCODE=0|1` (libqrencode QR codes for verification; without it emoji only; auto), `ZBAR=0|1` (zbar QR decoding in binary mode for scanning the other side's code; without it no scanning; auto), `GST=0|1` (GStreamer in the binary: camera scanning in GTK and voice messages in both frontends (recording, and `playbin` playback in the terminal); needs `GTK=1` or `TUI=1`; auto), `LUA=0|1` (LuaJIT plugins, auto), `SUET=0|1` (Tallow plugins on suet: builds `deps/tallow`, needs libffi, gmodule-2.0, girepository-2.0; auto), `ARCHIVE=0|1` (`.zip` sticker import through libarchive, auto), `CALLS=0|1` (MatrixRTC calls: builds `deps/matrix-glib` with `RTC=1`, links `libmatrix-glib-rtc-1.0` (copied beside our outputs like `libmatrix-glib-1.0`) and GStreamer into liblattice, `-DLATTICE_HAVE_CALLS`; auto from pkg-config `gstreamer-webrtc-1.0` and friends; without it the `LatticeCall` API stays and refuses with `LATTICE_ERROR_NOT_SUPPORTED`; Fedora packages `gstreamer1-plugins-bad-free-devel` to build, `gstreamer1-plugins-good`, `gstreamer1-plugins-bad-free`, `libnice-gstreamer1` to run a call's media), `VTE=0|1` (terminal PNG screenshots: `make tui-screenshots` builds `tools/lattice-tui-shot.c` against vte-2.91-gtk4 and renders the TUI in a VTE widget on the private headless display; build-tool only, never linked into lattice; Fedora `vte291-gtk4-devel`; auto), `DEBUG=1`, `ASAN=1`, `UBSAN=1`, `PREFIX=/path`. A build without a runtime keeps the API and refuses such plugins with `LATTICE_ERROR_NOT_SUPPORTED`; tests skip what is compiled out.
- Output goes to `build/release/` or `build/debug/`. Objects rebuild when flags change (`.build-flags` stamp), so switching `ASAN`, `GTK` or `TUI` is safe.
- Dependencies under `deps/` are always built release with sanitizers off.
- `install-deps` and `list-deps` are dispatched before `config.mk` runs `pkg-config`, so they work on a machine with nothing installed. On an immutable host (Silverblue, Immutablue, Hyacinth Macaw) use `make list-deps` and add the packages to the image build; a transient `bootc usr-overlay` is only ever run with the user's explicit consent.

## Layout and architecture

```
src/lattice.h                umbrella header (the only one consumers include)
src/core/                    LatticeApp (composition root), lattice-error, lattice-version, lattice-types, lattice-log
                             (logging.level, logging.file)
src/compat/                  lattice-darwin.h, lattice-android.h, lattice-windows.[ch] (and windows/): libc calls macOS, Android
                             and Windows lack, force-included by config.mk there only
src/config/                  lattice-config-schema.c (every option: the single source of truth), LatticeConfig
src/theme/                   LatticeTheme: palettes shared by the frontends; LatticeScene: scene files of the libregnum frontend
src/backend/                 LatticeBackend (abstract frontend), LatticeBackendRegistry (selection rules)
src/ipc/                     the daemon: LatticeDaemon (server, watches, methods, notifications), LatticeDaemonClient, the JSON-RPC
                             link and codec, lattice-remote (a client's LatticeAccount, fed by the daemon as the bridge feeds one)
src/util/                    lattice-file: atomic writes, SHA-256, ~ expansion, paths confined to a directory, private
                             scratch directories; lattice-editor: the external editor (composer.editor); lattice-net:
                             loopback and Host checks for local listeners (the web frontend)
src/plugin/                  LatticePlugin, LatticePluginRuntime (Lua, suet), LatticePluginManager, the host API, lattice-tallow-host.tlw,
                             LatticeMediaPicker (a plugin's wall of pictures; lattice fetches, checks and sends)
src/sticker/                 LatticeSticker, LatticeStickerPack (local, MSC2545; source: local, user or room pack),
                             LatticeStickerStore (import, search)
src/util/                    lattice-file: atomic writes, SHA-256, ~ expansion
src/render/                  LatticeRichText, HTML sanitizer, Markdown and org out (one cmark walk; pills, m.mentions), text helpers, BlurHash, emoji
                             (table generated), LatticeSpellChecker (enchant-2),
                             LatticeLocation (geo: URIs, coordinates, map links; never a fetched map)
src/model/                   timeline and room list models, runs, LatticeFollow, completion, LatticeDraftStore,
                             LatticeChatController (what Send does; lattice-chat-actions.c: polls and locations),
                             LatticeMember, LatticeThread, LatticePoll, LatticeUrlPreview, LatticeDemoSource (offline demo, with
                             lattice-demo-threads.c and lattice-demo-polls.c)
src/media/                   lattice-media: type sniffing, EXIF/GPS stripping, upload preparation (gdk-pixbuf optional);
                             lattice-animation: LatticeAnimation (GIF/WebP/APNG frames through glycin, bounded),
                             ui.gif_autoplay (lattice_media_gif_autoplay_effective());
                             lattice-file-preview: a text file somebody sent, as sanitized LatticeRichText;
                             lattice-document: the pages of a PDF, read in a sandbox (Linux) or by Android;
                             lattice-voice: waveforms, the recording pipeline description, recording paths
src/account/                 LatticeAccount, LatticeAccountManager, LatticeRoom, LatticeHomeserver, LatticeNotifier,
                             LatticeSecretPrompt, the SSO/OIDC loopback listener (lattice-loopback.c, private);
                             account administration (lattice-account-admin), LatticeQrLogin (sign in with QR),
                             LatticeNotificationSettings (push rules), threads (lattice-account-threads), emote
                             packs and the upload limit (lattice-account-emotes), spaces (LatticeSpaceChild),
                             LatticeRoomPreview, moderation (reports, server ACLs, restricted joins, upgrades, ignore),
                             LatticePusher (push gateways)
src/bridge/                  LatticeMatrixBridge (private): MatrixRoomList/MatrixTimeline -> lattice models, outgoing
                             -> matrix-glib; lattice-event-convert.c: MatrixEvent -> LatticeEventData; shields,
                             identity-reset rows, the unverified-session gate, push-rule notification decisions;
                             lattice-bridge-threads.c (MatrixThread -> LatticeThread and thread timelines),
                             lattice-bridge-polls.c (MatrixPollTally -> LatticePoll, live locations)
src/security/                LatticeSecurityCenter (per account, over MatrixCryptoMachine), LatticeVerificationSession,
                             LatticeDevice, lattice-qr (libqrencode to show, zbar to scan), LatticeAppLock
src/export/                  lattice_room_export_async(): org, JSON, HTML; the plaintext gate
src/game/                    games over room events: LatticeGame (lattice-game.c: the log, the replay, duties, worker
                             computations), the engines (lattice-game-chess.c, -battleship.c, -cards.c over the
                             mental-poker deck in -deck.c), LatticeChessPosition (lattice-chess.c), card helpers
                             (lattice-cards.c); the bridge's side is src/bridge/lattice-bridge-games.c, the demo's
                             src/model/lattice-demo-games.c
src/call/                    LatticeCall (per room), LatticeCallParticipant, LatticeCallDevice; lattice-call-rtc.c is the
                             only file that includes matrix-glib-rtc.h (CALLS=1); lattice-call-demo.c the demo's call
clients/main.c               the `lattice` entry point: options (--demo), config load, logging, backend registration
clients/lattice-daemon-main.c `lattice daemon run|start|stop|restart|status`: the daemon's main loop, its tray icon
clients/lattice-voice-client.c  GStreamer recording and playback of voice messages, shared by the frontends (GST=1)
clients/lattice-video-client.c  playing video, clients/lattice-scan-client.c a QR code by the camera: shared by GTK and libregnum (GST=1)
clients/lattice-locate-client.c  "Use my location" from the location portal: shared by GTK and libregnum
clients/gtk/                 LatticeGtkBackend (GTK4 + libadwaita): lattice-gtk-{backend,sidebar,chat,timeline,composer,
                             accounts,account-admin,login,room-settings,directory,prefs,security,media,animation,export,scan,
                             notifications,threads,poll,game,spaces,moderation,emote,lock,voice,plugins,pushers,composer-emoji,file-preview,
                             call,media-picker,stickers,people,room-addresses,code}.c
clients/web/                 LatticeWebBackend (htmx-glib): lattice-web-{backend (server, guard, sessions, SSE),render,routes,picker}.c
clients/lrg/                 LatticeLrgBackend (libregnum, LRG_BACKEND=1): lattice-lrg-{backend,surface (window, frame loop),scene,shaders,view,
                             shell,sidebar,timeline,composer,actions,cards,attach,choose,add,spell,voice,picker,viewer,media,keys,dialog,accounts,form,
                             settings,security,profile,room,info,find,groups,notify,plugins,export,tray,script,pane,query,chart,dashboard,widget,gif,ai,call,
                             video,game,scan,frame}.c;
                             *-model.c without libregnum
clients/tui/                 LatticeTuiBackend (ncursesw): lattice-tui-{backend,text,rooms,timeline,composer,images,
                             account,overlay,security,export,qr-login,notifications,threads,poll,spaces,stickers,
                             lock,voice,plugins,pushers,moderation,call,media-picker}.c
tools/lattice-genconfig.c    renders the schema into data/default-config.yaml and docs/configuration/options.org
tools/lattice-headless.sh    runs a command on a private headless Wayland display (through xvfb-run)
tools/xvfb-run               copy of the dotfiles' headless-mutter xvfb-run (PATH's one wins)
tools/lattice-tui-capture.sh runs a terminal program in a private tmux server (-L) and captures the pane
tools/lattice-daemon-smoke.sh make daemon-smoke: the daemon, two terminals, a window and tools/lattice-daemon-ask.py at once, headless
tools/lattice-gui-smoke.sh   make gui-smoke: lattice-mock-hs + lattice under lattice-headless.sh, password sign-in
tools/lattice-gui-drive.sh   make gui-drive: the GTK demo driven over AT-SPI (tests/gi/gui-drive.py) under lattice-headless.sh
tools/lattice-web-smoke.sh   make web-smoke: lattice --demo --backend web driven with curl; lattice-web-shot.c (WebKitGTK) screenshot headless
tools/lattice-lrg-*.sh       lib (build LRG_DIR's archive), smoke, drive, cli-check, screenshots: the libregnum frontend's targets
tools/lattice-embed-scenes.sh  data/scenes/*.yaml into the library; lattice-embed-emoji.sh data/emoji/builtin/, lattice-upload-emoji.sh puts those on a server (once)
tools/lattice-integration.sh make test-integration: throwaway Synapse (rootless podman, 127.0.0.1) + test-synapse
tools/lattice-gen-emoji-table.sh  generates src/render/lattice-emoji-table.c from data/emoji/ (make emoji-table)
tools/lattice-install-deps.sh distro package lists / installer
android.mk, data/android/    make ANDROID=1: libredroid's configuration and the APK (docs/development/android.org)
ci/windows/, data/windows/   make WINDOWS=1: the toolchain image, its packages, MSYS2's signing keys; icon, manifest, installer (docs/development/windows.org)
ci/appimage/, data/appimage/ make appimage: the image it is built in, its packages; the bwrap that shows the image loaders our files
Formula/lattice.rb           the Homebrew formula: this repository is its own tap (docs/development/macos.org)
ci/                          Containerfile (the Fedora CI image) and lattice-ci.sh (every GitLab CI job); ci/android/: the image and release step of the Android job
.forgejo/workflows/android.yml  Forgejo Actions: the APK of a version tag;  .forgejo/workflows/windows.yml: the Windows installer of one;  .forgejo/workflows/appimage.yml: the AppImage of one;  .gitlab-ci.yml: GitLab CI (the test jobs)
data/default-config.yaml     GENERATED: the commented default config of every system (the library renders this system's)
data/org.lattice.Client.desktop.in  the desktop entry (@BIN@ filled in by make install / install-local); .lrg2d.desktop.in: "Lattice (lrg2d)", with LRG_BACKEND=1
data/logo.png                the logo (1024x1024, transparent); data/logo-256x256.png is the desktop icon
data/themes/                 shipped themes (Dracula, Solarized Dark/Light, Tokyo Night, Christmas Dark/Light), installed to $(DATADIR)/lattice/themes
data/scenes/                 the libregnum frontend's four scenes, commented as templates, compiled into the library
data/web/                    the web frontend's static files (htmx.min.js 2.0.4, lattice.js, lattice.css; PROVENANCE.org), compiled in
data/plugins/builtin/        built-in plugins (installed, all off until turned on): the issue lookups, org-capture, reminder, keyword-alert, shout, gif-search, jellyseerr, axis; hello-lua and hello-tallow check that plugins work
data/stickers/examples/      an example local sticker pack
data/emoji/                  Unicode emoji-test.txt and gemoji.json with licences and PROVENANCE.org; builtin/: the custom emoji compiled in (docs/stickers/index.org), whose addresses never change once released
tests/test-*.c               GTest suites (picked up automatically)
tests/lattice-test-homeserver.h  the scripted mock homeserver (on matrix-glib's tests/mock-homeserver.c)
tests/lattice-test-e2ee.h    a multi-device E2EE homeserver on ThServer (ported from matrix-glib's mock-e2ee.c), real /sync,
                             dehydrated devices (MSC3814); test-qr-login.c adds an MSC4108 rendezvous on top
tests/lattice-test-ai.h      the AI tests' FakeBackend, FakeNotifier and fixture (test-ai-{gating,providers,features,transcribe,run}.c)
tests/lattice-mock-hs.c      that homeserver as a standalone program on 127.0.0.1 (gui-smoke; not a test)
tests/integration/           test-synapse.c: the opt-in real-homeserver E2EE test (not in `make tests`)
tests/fixtures/              sync fixtures for the bridge, spaces and emote tests
docs/                        org-mode documentation
deps/                        git submodules: matrix-glib, tallow, yaml-glib, orm-glib, htmx-glib
```

- **LatticeApp** owns the `LatticeConfig`, the `LatticeBackendRegistry`, the active `LatticeTheme`, the `LatticePluginManager` and the `LatticeStickerStore` (both lazy), one `LatticeChatController` per account and room, the `LatticeDraftStore` and the `LatticeAccountManager` (accounts, the active one, the secret store, `accounts.yaml`); `lattice_app_activate_demo()` (`--demo`, `LATTICE_DEMO=1`) installs the offline demo account instead. Frontends send only through `LatticeChatController`; its `::outgoing`, `::discard` and `::room-command` go to the active account's `LatticeMatrixBridge` (`src/bridge/`), which also feeds the models from matrix-glib. A frontend receives one `LatticeApp` in `run()`, never constructs these itself, implements `LatticeNotifier` and `LatticeSecretPrompt`, calls `lattice_account_manager_load_async()` once up, and rebinds its room list on `LatticeApp::rooms-changed`. Plugin effects leave through `LatticeApp::plugin-send-message` (sent from the account that has the room) and `::plugin-notification`. Details: `docs/accounts/index.org`, `docs/bridge/index.org`.
- **matrix-glib** is built from `deps/matrix-glib` with `ORM_GLIB_DIR` pointing at `deps/orm-glib`, so the process has exactly one orm-glib. It stays a shared library (`libmatrix-glib-1.0.so.0`, copied beside our outputs and found through `$ORIGIN`) so the Matrix GTypes are registered once per process even when a consumer of liblattice also uses matrix-glib.
- **The `lattice` binary is self-contained**: it links liblattice and every deps/ library from their static archives (one `--start-group`), only system libraries shared, no rpath. A copy in `~/bin` must run with nothing beside it; never link the binary against `liblattice-1.0.so` or `libmatrix-glib-1.0.so` again. Keep sqlcipher first among the system libraries and `--export-dynamic` with SUET=1 (`config.mk`, "The binary is self-contained").
- **yaml-glib** is linked statically and privately (`-Wl,--exclude-libs,libyaml-glib-1.0.a`): it is an implementation detail of config parsing and never clashes with a consumer's own copy.
- **tallow** (`SUET=1`) is built as two static archives: the suet VM, and the Tallow runtime linked `--whole-archive` and exported (never `--exclude-libs`), because suet resolves runtime functions through `g_module_open(NULL)` and a process must hold exactly one runtime. Its standard library is read at run time from `$(DATADIR)/lattice/tallow-std` (installed) or `deps/tallow/std`; on Android from the APK's unpacked assets (`lattice_plugin_data_dir_internal()`).
- Details, data flow and the dependency graph: `docs/architecture/index.org`.

## Configuration rules

- Adding an option is adding one row to `src/config/lattice-config-schema.c`, then running `make config-files`. That regenerates `data/default-config.yaml` (`lattice --generate-yaml-config` prints it without other systems' options) and `docs/configuration/options.org`.
- Never hand-edit `data/default-config.yaml` or `docs/configuration/options.org`. `test-config-schema` (`/schema/no-drift`) fails when either differs from what the schema renders.
- Every option appears in the default config. Optional ones carry `LATTICE_CONFIG_FLAG_COMMENTED` and are rendered commented out with an example value; the schema default applies while they stay commented.
- Rows are ordered as they render: a section row precedes its children, and children are contiguous (`/schema/sections-order`).
- Reads never fail: an invalid or wrong-typed value yields the schema default plus a warning in `lattice_config_get_warnings()`. Writes validate against the schema and are refused with `LATTICE_ERROR_CONFIG`.
- Unknown keys are warned about and preserved verbatim on write: they may belong to a newer lattice, and deleting a user's settings is never acceptable. Comments, blank lines and layout survive every write.
- An option only one system reads carries that system's flag (`LATTICE_CONFIG_FLAG_MACOS`). Whatever lists options for a person (a frontend's settings, the daemon's `config.list`, a new config file) leaves out those `lattice_config_option_is_for_this_system()` says no to; the reference in `docs/` has all.
- Secrets are never options. An option that weakens a protection gets `LATTICE_CONFIG_FLAG_SECURITY`; one that needs a restart gets `LATTICE_CONFIG_FLAG_RESTART`.

## Code style

- C: `gnu89`, compiled with `gcc` (on macOS `clang`, as gnu11; gcc is what holds the code to gnu89). Declarations at the top of a block.
- Indent with **TAB**, displayed 4 wide. Never spaces for indentation.
- Function definitions:

  ```c
  LatticeBackend *
  lattice_app_select_backend(
  	LatticeApp   *self,
  	const gchar  *cli_choice,
  	gchar       **notice,
  	GError      **error
  ){
  	g_autofree gchar *configured = NULL;

  	/* logic */
  }
  ```

  Return type on its own line, name on the next, one parameter per line, `){` closing the parameter list.
- Comments are `/* ... */` only, never `//`. Explain the logic; for longer functions, comment each logical chunk.
- Every public symbol carries a GObject-Introspection doc comment with full annotations (`(transfer ...)`, `(nullable)`, `(out)`, `(optional)`, `(array ...)`, `(element-type ...)`). `g-ir-scanner` runs with `--warn-all --warn-error`, so a missing annotation fails the build. A wrong annotation does not: run `make gi-check` after changing any public signature, since ownership bugs in returned containers only show up from a binding. New public lists of objects are returned as `GListModel` (as `lattice_theme_list()` and `lattice_app_list_themes()` do).
- Every file starts with an SPDX header: the copyright line plus `SPDX-License-Identifier: AGPL-3.0-or-later`.
- Prefix: every exported symbol is `lattice_*`, every type `Lattice*`, every macro `LATTICE_*`. No camelCase.
- Headers: one umbrella header `lattice.h`. Every other public header starts with `#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)` / `#error "Only <lattice.h> can be included directly."`. A new public header is added to `lattice.h`, to `PUBLIC_HEADERS` in the `Makefile`, and mentioned under `docs/` (`make docs-check`; the API table in `docs/architecture/api.org` is the place).
- Prefer `g_autoptr()` / `g_autofree` and `g_steal_pointer()` for ownership.
- **Zero warnings**: `make clean all`, `make tests` and the sanitizer build are warning-free. Fix the code; never silence a warning with `-Wno-*`, a pragma or a cast that hides a real type mismatch. (`-Wno-unused-parameter` in `config.mk` is the one standing exception and is not to be extended.)
- **Enums are append-only**: `LatticeError` (`LATTICE_ERROR_TOO_LARGE` is the newest), `LatticeConfigType`, `LatticeConfigFlags`, `LatticeThemeVariant`, `LatticePluginState`, `LatticePluginHook`, `LatticeStickerUsage`, `LatticeTimelineItemKind`, `LatticeRoomPermission`, `LatticePollKind`, `LatticeDehydratedState`, `LatticeQrLoginState`, `LatticeNotificationToggle`, `LatticeRoomNotificationLevel`, `LatticeRoomFlags`, `LatticeCallState`, `LatticeCallIntent` `LatticeCallDeviceKind`, `LatticeAppLockMethod`, `LatticeGifAutoplay`, `LatticeGameKind`, `LatticeGameStatus`, `LatticeBattleshipCell`, `LatticeCardAction`, `LatticeChessColor`, `LatticeChessStatus`, `LatticePokerHand`, `LatticeThemeImportFlags`, `LatticeSearchReachState`, `LatticeExportFormat`, `LatticeCandidateKind`, `LatticePickerAction`, `LatticeSceneKeyType`, `LatticeKeymapProfile` and `LatticeCodeStyle` values are never reordered, renumbered or removed.
- **Abstract wrappers never report success for a missing vfunc.** `lattice_backend_run()` with no `run` is a `g_critical()` and exit status 1. Optional vfuncs have documented defaults (`is_available` defaults to available, `get_aliases` to none, `get_description` to empty); required ones (`get_name`, `run`) never silently succeed. New `GError`-returning wrappers report a missing vfunc as `LATTICE_ERROR_NOT_SUPPORTED`.
- `g_return_if_fail()` / `g_return_val_if_fail()` are for programmer errors only, never for untrusted data (under `G_DEBUG=fatal-criticals` they abort the test run).
- New public functions take `GError **error` as the last argument whenever they can fail on input.

## Versioning and git tags

The version lives in `config.mk` (`VERSION_MAJOR`, `VERSION_MINOR`, `VERSION_MICRO`); `make version` prints it, and the build generates `lattice-version-generated.h` from it (`LATTICE_*_VERSION`, `lattice_get_version()`). Every release on master carries an annotated tag `v<MAJOR>.<MINOR>.<MICRO>` on the commit that sets it. `v0.0.1` is the baseline: the scaffold as it stood when this section was written (config, themes, backends, GTK and TUI shells).

- **Micro** (+1): every change landing on master that changes what is built: bug fixes, patches, small features, new options, polish (`fix`, `perf`, small `feat`, `refactor`, `build`). Changes that touch only docs, tests or tooling (`docs`, `test`, `ci`, `chore`) do not bump; they ride along with the next release.
- **Minor** (+1, micro back to 0): a major feature (accounts and sync, the E2EE UX, chat buffers, plugins, a new backend), or anything that breaks compatibility: the C API or ABI of liblattice, the GIR API, `LatticeError` codes or meanings, config keys (renamed, removed, changed type or meaning), CLI options or output, the plugin API or manifest, or the theme file format.
- **Major**: never bumped without asking the user first.
- `API_VERSION` (`1.0`), the soname (`liblattice-1.0.so.<MAJOR>`), the pkg-config name `lattice-1.0` and the GIR namespace `Lattice-1.0` are separate from the release version and change only with an incompatible API generation.

One bump per landing, the highest kind it contains: a run of commits that lands together bumps once (minor if any is a major feature or a break, else micro).

- **Every landing that changes the build is released at once**: bumped, tagged and pushed with its tag; nothing that changes the build waits on master untagged.
- **Release gate** before tagging, all with zero warnings:

  ```sh
  make release-check                 # everything below and more, of the last commit, in copies (docs/development/release.org)
  make LRG_BACKEND=1 clean all tests lrg-cli-check lrg-smoke lrg-drive   # when clients/lrg/, a scene or the library changed; and the ASan/UBSan build of it
  ```

  A fix a later run needs lands as its own micro.
- **Merging a worktree branch** (the usual case): bump `config.mk` in the merge commit itself (`git merge --no-ff --no-commit`, edit, commit), so the tag marks the merge and the branch never carries a version. Working directly on master: bump in the change's own commit (or the last of a run), then tag that commit.

  ```sh
  $EDITOR config.mk                    # bump VERSION_MINOR or VERSION_MICRO
  # run the release gate above
  git commit                           # the message names the new version
  git tag -a v0.0.2 -m 'v0.0.2'
  git push origin master v0.0.2
  ```

- Tag only a commit whose `config.mk` matches the tag, after its build and tests pass. **Never move or delete a pushed tag**; a broken release is fixed by the next micro.
- **Submodules are pinned to tags** and bumped deliberately, one dependency per commit, as `build(deps): matrix-glib vX.Y.Z -- why`, with the full release gate run against the new pin before it lands. Current pins: `deps/matrix-glib` `v0.28.1`, `deps/orm-glib` `v0.6.0`, `deps/tallow` `v0.49.1`, `deps/libre-query-language` `v0.40.0`, `deps/ai-glib` `v0.31.0`, `deps/yaml-glib` `v1.0.6`, `deps/htmx-glib` `v1.3.0`. `make check-submodules` warns when a checkout drifts from the recorded commit.
- **Upstream first.** A change lattice needs in matrix-glib (or tallow, yaml-glib, orm-glib) lands there first, following that project's rules, is tagged there, and is then pinned here. Never patch a submodule in place.
- A version bump is always pushed together with its tag. Anything else still waits for the user to ask.

The step-by-step procedure is `docs/development/release.org`.

## Workflow

- Feature and bugfix work happens in git worktrees under `./trees/` (ignored by `.gitignore`), not in the main checkout: `git worktree add trees/<topic> -b <type>/<topic>`.
- Commits follow Conventional Commits: `<type>[optional scope]: <description>`, `!` after the type for breaking changes. Types: `feat`, `fix`, `docs`, `style`, `refactor`, `perf`, `test`, `chore`, `ci`, `build`. Scopes in use: `config`, `theme`, `backend`, `app`, `plugin`, `sticker`, `gtk`, `tui`, `web`, `lrg`, `build`, `deps`, `docs`, `tests`.
- Documentation is updated in the same change as the code, never later. New public headers must appear under `docs/` (`make docs-check`); new options regenerate `docs/configuration/options.org` (`make config-files`); new security-flagged options are added to `docs/security/secure-defaults.org`; finished features flip their entry in `roadmap.org`.
- A new file in `clients/gtk/` gets a row in the table of `docs/frontends/lrg/index.org` (`make docs-check` looks): what the libregnum frontend does in its place. A new key of a scene file is a row in `src/theme/lattice-scene.c`, a value in `data/scenes/deep-space.yaml` and a row in `docs/frontends/lrg/scenes.org` (`/scene/documented` prints it).
- Documentation is org-mode under `docs/` (this file is the one markdown exception). One paragraph per line; no hard wrapping.
- Never commit secrets, `build/` or `trees/`.
- CI (`docs/development/ci.org`): Forgejo and GitLab both call `ci/lattice-ci.sh <job>`; change a job there, never in only one forge's YAML. Validate YAML with `yq` and the script with ShellCheck. The CI build jobs fail on any compiler `warning:`.

## GTK4 and libadwaita

The GTK frontend is `clients/gtk/` (`lattice-gtk-private.h` lists its files; details in `docs/frontends/gtk.org`). The transcript and the room list are `GtkListView`s bound to the library's models; keep them list views (never a `GtkListBox` of every row) so long histories stay cheap. These are the pitfalls that have already cost time in the sibling GTK clients; they apply here unchanged.

### Theming in lattice

- **Three display-wide CSS providers, each created once and reloaded in place** (`gtk_css_provider_load_from_string()` on the existing provider): `structure` (`lattice_theme_get_structure_css()`, `GTK_STYLE_PROVIDER_PRIORITY_APPLICATION`), `palette` (the active theme's `@define-color` lines, `PRIORITY_APPLICATION + 1`) and `user` (`~/.config/lattice/style.css` if present, `PRIORITY_USER`). `gtk_style_context_add_provider_for_display()` adds rather than replaces and the oldest provider wins ties, so never add a fresh provider per theme change: styles will appear stuck after the first switch.
- The colour scheme follows the theme's variant through `AdwStyleManager`: `system` -> `ADW_COLOR_SCHEME_DEFAULT`, `light` -> `FORCE_LIGHT`, `dark` -> `FORCE_DARK`. The `system` theme emits no palette CSS at all so libadwaita's own colours apply.
- The structural CSS references named colours only (`/theme/structure-css` checks this), so every palette, built-in or user, applies to lattice's own widgets.
- `LATTICE_SCREENSHOT=/path.png` renders the main window to a PNG once it is drawn and quits; `LATTICE_SCREENSHOT_PREFS=1` opens the preferences dialog first; `LATTICE_SCREENSHOT_SIZE=WxH` sets the window size. Use them only under `tools/lattice-headless.sh` (`make screenshots` does).
- The terminal frontend is tested the same way it is screenshotted: in a private tmux server (`tmux -L <own socket> -f /dev/null`, killed afterwards), never in the developer's tmux (`tools/lattice-tui-capture.sh`, `make tui-smoke`).

### Widgets that do not do what they look like they do

- **`AdwActionRow` is not activatable.** libadwaita clears `GtkListBoxRow:activatable` unless an `activatable-widget` is set, so `::row-activated` never fires. Drive a list from `::row-selected`, which also covers arrow keys. The activatable widget must be a **different** widget: `set_activatable_widget(row, row)` recurses to a segfault.
- `AdwSwitchRow`, `AdwSpinRow` and `AdwComboRow` derive from `AdwActionRow`; `AdwEntryRow` and `AdwExpanderRow` do **not**, so `adw_action_row_set_subtitle()` on one is a runtime assertion.
- `AdwPreferencesGroup` cannot enumerate its own rows; it wraps each one. Keep your own `GPtrArray`.
- `GtkListBox` keeps its own record of its rows; remove through `gtk_list_box_remove()`.
- A **`GtkListBox` in a popover fires `::row-selected` the moment it opens**, because a popover takes focus. Context menus are plain `GtkButton`s.
- A popover parented to a leaf widget is one of that widget's children: to a `GtkListBox` it makes a remove-loop spin for ever; to a `GtkEntry` the window **never maps at all**, with no log line. Unparent it from `::destroy` (dispose), never from a `g_object_set_data_full()` notify, which runs after `gtk_widget_finalize()` has already complained. Hold such a pointer with `g_object_add_weak_pointer()`.
- **A `GtkScrolledWindow` scrolls whatever takes keyboard focus into view, and a list is a focusable widget whose origin is its first row.** Anything that hands focus to the list rather than a row (a popover parented to the list closing, a rebuild destroying the focused row) scrolls the room list or timeline to the top, silently. Parent such popovers to the scroller and translate coordinates with `gtk_widget_compute_point()`; across a rebuild, park focus on the scroller and give it back only to a row that was on screen.
- `GtkPopoverMenu` follows a submenu model filled **after** it was built, so a menu can be refilled per right-click. A stateful `GSimpleAction` with a string parameter renders its items as radios and passes the *target*: build menus from ids, show names as labels.
- A `GtkDropTarget` on a row still fires when a button fills the row (drop targets are BUBBLE phase). Use `gtk_list_box_drag_highlight_row()` for feedback and unhighlight on the **drop** as well as on leave.

### Layout and drawing

- **The GTK window, its dialogs and menus must fit 344 px** (a folding phone's cover screen, `ANDROID=1`). A new dialog gets a line in `STEPS` of `clients/gtk/lattice-gtk-fit.c`, which `make gui-smoke` opens at that size; `lattice_gtk_wrap_row_new()`, `lattice_gtk_dialog_scroller_new()` and `lattice_gtk_dialog_allow_narrow()` are for them. A `GtkStack` asks for its widest page and a closed sliding `GtkRevealer` for its child's width even when neither is shown: `gtk_stack_set_hhomogeneous(…, FALSE)` and `lattice_gtk_revealer_hide_closed()`. Rows of buttons go in an `AdwWrapBox`.
- **A finger is not a mouse** (`clients/gtk/lattice-gtk-touch.c`, "Fingers" in `docs/frontends/gtk.org`). Labels, fields and buttons need nothing of their own. What does: a drag source returns nothing for `lattice_gtk_gesture_is_touch()`; a right-click menu gets a touch-only `GtkGestureLongPress` beside it and its child through `lattice_gtk_touch_menu_child()`; nothing may be reachable by hovering or by a key alone; what differs on a phone asks `lattice_gtk_is_touch()`, never `__ANDROID__`, unless it is about Android itself. Files are chosen with `lattice-gtk-files.c`, never with `GtkFileDialog` directly: on Android there is no path. A button that runs a command uses `lattice_gtk_run_command()`, which names the room on show.
- **A wrapping `GtkLabel` still reports the unwrapped string as its natural width**, and a `GtkScrolledWindow` left at `GTK_POLICY_AUTOMATIC` gives its child exactly that: one long message makes the whole timeline scroll sideways. Use `GTK_POLICY_NEVER` horizontally so the wrap actually happens; `ui.chat_width` is applied with an `AdwClamp`, not a size request.
- **A `GtkListBox` in a `GtkScrolledWindow` fills the viewport** unless its alignment says otherwise. Use `GTK_ALIGN_START`.
- **A size request is a floor, not a cap**, so a child in a box sets the box's width. Use an *overlay* child for something that must cost no width (timestamps in a gutter).
- `GtkPicture:can-shrink` defaults to TRUE, making its minimum width zero, and **GTK has no maximum size**: `GtkPicture` takes its natural size from its paintable. Decode thumbnails at thumbnail size (`gdk_pixbuf_new_from_file_at_scale()` then `gdk_memory_texture_new()`); never decode a stranger's 20000x20000 image at full size. Use `SCALE_DOWN`, not `CONTAIN`, in a viewer.
- **GTK4 lays out from the frame clock**, not the idle queue. An idle reads the adjustment before layout, so "jump to latest" follows `notify::upper` and `notify::page-size` instead. A window nobody presents never lays out at all while `mapped` stays TRUE. A `GtkWidgetPaintable` must exist **before** the frame that fills it (the screenshot path waits on a timeout for this reason).
- **An animated paintable keeps running when nobody sees it** unless told otherwise: GTK still fires a paintable's timeout for a picture that is unmapped, and a `GtkListView` keeps rows outside the viewport mapped. `LatticeGtkAnimation` plays only while a watch votes for it (mapped, inside its scrolled window's viewport via the vadjustment, and the mode says so); give any new animated paintable the same treatment, and keep the vote balanced when a watch is replaced or its picture finalized.

### Styling

- Pango's `<tt>` is not reachable from GTK CSS; it resolves through fontconfig's monospace alias. Name the family (`ui.monospace_font`) in a `<span>`.
- **Remote content never reaches a markup parser unescaped.** Emit markup only for structure the sanitizer or Markdown/org renderer produced and escape every literal. Tags must stay balanced: Pango refuses unbalanced markup and a `GtkLabel` that cannot parse renders *nothing*, so validate with `pango_parse_markup()` and fall back to plain text.
- A palette is a list, so check what is **not** on it. libadwaita defines more colour tokens than lattice's `required_colors[]`; every omitted name keeps stock libadwaita's value. `required_colors[]` and `/theme/builtins-complete` cover the built-in palettes; a partial user palette is supported and deliberately not warned about. Find new tokens with `gresource extract /usr/lib64/libadwaita-1.so.0 /org/gnome/Adwaita/styles/gtk.css` and grep its `var(--*)`.
- `--active-toggle-bg-color` has no `@define-color` behind it at all, so redefining named colours cannot reach it.
- libadwaita styles panes by **position in the widget tree**: a `.sidebar-pane` inside a `.content-pane` is painted as a nested sidebar. `.isolated` says that a layout decision is not hierarchy.
- The `GtkSettings:gtk-application-prefer-dark-theme` warning comes from the user's `settings.ini`, not from lattice.
- **A coloured caption at badge size loses its horizontal strokes** under grayscale antialiasing in a pale accent on a dark row; it depends on the monitor, not the software. `.lattice-unread-badge` is bold for this reason; keep new badges bold.
- Emit **no CSS rule at all** for an appearance option left empty (`ui.font`, `ui.monospace_font`). "Follow the desktop" and naming the desktop's current font look identical and diverge for ever; an empty family emits `font-family: ;`, which is invalid, and GTK drops the whole block.
