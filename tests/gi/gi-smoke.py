# gi-smoke.py - Lattice-1.0 typelib smoke test (make gi-check)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Exercises the introspected API the way a binding consumer does; it
# caught a double-unref in a GPtrArray return that C tests could not.
# No display is used.

import gi
import os
gi.require_version("Lattice","1.0")
from gi.repository import Lattice
c = Lattice.Config.new()
print("version", Lattice.get_version())
print("ui.theme =", c.get_string("ui.theme"), "| chat_width =", c.get_int("ui.chat_width"))
themes = Lattice.Theme.list(None)
print("themes:", [t.props.label for t in themes])
try:
    c.set_int("ui.chat_width", 5)
except Exception as e:
    print("refused:", e.message)
app = Lattice.App.new(c)
print("active theme:", app.get_theme().props.nick)

# the web frontend's library helpers: the palette as CSS, address checks
css = app.get_theme().get_web_css(None, None)
assert "--window-bg-color" in css, css
assert Lattice.net_address_is_loopback("127.0.0.1")
assert not Lattice.net_host_is_allowed("evil.example:8765", "127.0.0.1", 8765)
assert Lattice.net_format_origin("::1", 8765) == "http://[::1]:8765"
print("web css bytes:", len(css))

# M4: the plugin manager and sticker store through the typelib (GListModel
# returns, out strings, enums); no plugin is on the scratch search path.
plugins = app.get_plugins()
plugins.set_search_path([])
plugins.load_all()
print("plugins:", plugins.get_plugins().get_n_items(), "| lua:", Lattice.PluginRuntime.is_supported("lua"),
      "| tallow:", Lattice.PluginRuntime.is_supported("tallow"))
ok, text, reason = plugins.run_before_send("!r:example.org", "hi")
print("before_send:", ok, text, reason)
pack = Lattice.StickerPack.new_from_msc2545_json("room",
    '{"pack":{"display_name":"P"},"images":{"wave":{"url":"mxc://h/w1"},"bad":{"url":"https://x/y"}}}')
print("pack:", pack.get_display_name(), [s.get_shortcode() for s in pack.get_stickers()],
      "| warnings:", len(pack.get_warnings()))
store = app.get_stickers()
store.add_pack(pack)
hits = store.search("wa", Lattice.StickerUsage.NONE, 0)
print("search:", [s.get_shortcode() for s in hits])
print("json:", pack.to_msc2545_json())

# the built-in plugins, loaded and run from a binding
# Plugins are opt-in: discovered, off, until approved (what the consent
# dialog does), which turns them on and grants what they ask for.
c2 = Lattice.Config.new()
m = Lattice.PluginManager.new(c2)
m.set_search_path(["data/plugins/builtin"])
m.load_all()
assert all(p.get_state().value_nick == "disabled" for p in m.get_plugins())
gl = m.lookup("glab-issue")
assert gl.get_setting_keys() == ["host", "token", "detail", "labels"]
assert gl.get_setting_type("detail").value_nick == "choice"
# the access token is a secret setting: the plugin only ever sees "saved"
assert gl.get_setting_type("token").value_nick == "secret"
assert m.set_setting("glab-issue", "host", "https://gitlab.com")
assert gl.get_capability_scope("network") == ["https://gitlab.com"]
assert m.get_unapproved(m.lookup("hello-lua")) == ["commands"]
for pid in ("hello-lua", "hello-tallow"):
    assert m.approve(m.lookup(pid))
m.reload()
assert m.is_enabled("hello-lua") and not m.is_enabled("shout")
print("built-in:", [(p.get_id(), p.get_state().value_nick) for p in m.get_plugins()])
print("commands:", m.list_commands(), "->", m.run_command("!r:example.org", "/hello gi"))
# M3 rendering and view-models through the typelib: returned GListModels
# and transfer annotations are exactly what a binding would trip over.
rt = Lattice.html_sanitize('<b>hi</b><script>x</script><a href="javascript:1">j</a>', -1, None)
print("sanitized:", rt.get_html(), "|", rt.get_text())
assert "<script" not in rt.get_html()
spans = rt.get_spans()
print("spans:", [(s.get_start(), s.get_end(), int(s.get_style())) for s in spans])
ok, body, html = Lattice.markdown_render("**bold** @alice:example.org")
print("markdown:", ok, body, html)
print("links:", [s.get_link() for s in Lattice.text_find_links("see https://example.org now")])
print("typing:", Lattice.text_typing_summary(["Alice", "Bob"]))
px = Lattice.blurhash_decode("LEHV6nWB2yk8pyo0adR*.7kCMdnj", 8, 8, 1.0)
print("blurhash bytes:", px.get_size())
print("emoji:", Lattice.emoji_lookup("thumbs_up"), [i.get_label() for i in Lattice.emoji_search("tad", 3)])
tl = Lattice.TimelineModel.new("@me:example.org")
ev = Lattice.EventData.new("$1", "@alice:example.org", 1765100000000, Lattice.TimelineItemKind.TEXT)
ev.set_body("hello", None)
tl.append_event(ev)
re = Lattice.EventData.new("$r", "@me:example.org", 1765100001000, Lattice.TimelineItemKind.TEXT)
re.set_relation(Lattice.EventRelation.ANNOTATION, "$1", "+")
tl.append_event(re)
items = list(tl)
print("timeline:", [(int(i.get_kind()), i.get_body()) for i in items],
      [(r.get_key(), r.get_count(), r.get_mine()) for r in items[1].get_reactions()], items[1].get_read_by())
rooms = Lattice.RoomListModel.new()
rd = Lattice.RoomData.new("!a:example.org", "Room A")
rd.set_alias("#a:example.org")
rooms.update_room(rd)
comp = Lattice.ComposerCompletion.new()
comp.set_rooms(rooms)
cands = comp.complete("see #a", -1, 0)
print("completion:", [c.get_replacement() for c in cands])
print("applied:", Lattice.ComposerCompletion.apply("see #a", -1, cands.get_item(0)))
store = Lattice.DraftStore.new(None)
store.set("@me:example.org", "!a:example.org", "draft")
assert store.get("@me:example.org", "!a:example.org") == "draft"
assert store.get("@other:example.org", "!a:example.org") is None
print("drafts:", store.list_rooms())
# M3 frontends' library half: the chat controller, members and the demo
# account, as a binding would drive them (out strings, the outgoing signal).
demo = Lattice.DemoSource.new(0)
demo_rooms = demo.get_rooms()
print("demo rooms:", [r.get_name() for r in demo_rooms])
demo_tl = demo.get_timeline(Lattice.DEMO_ROOM_ID)
ctl = Lattice.ChatController.new(Lattice.DEMO_ROOM_ID, demo_tl, None, None)
outgoing = []
ctl.connect("outgoing", lambda c, data, path: outgoing.append((data.body, data.txn_id is not None)))
ok, feedback = ctl.send_text("hello *from* python")
print("sent:", ok, feedback, outgoing)
assert outgoing and outgoing[0][0] == "hello *from* python"
ok, feedback = ctl.send_text("/md-off")
print("command:", ok, feedback, ctl.get_markdown())
# org composer syntax: the command, the enum, the property and the renderer
ok, feedback = ctl.send_text("/org-on")
assert ok and ctl.get_syntax() == Lattice.ComposerSyntax.ORG and ctl.get_markdown()
assert ctl.get_property("syntax") == Lattice.ComposerSyntax.ORG
ctl.set_syntax(Lattice.ComposerSyntax.MARKDOWN)
assert ctl.get_syntax() == Lattice.ComposerSyntax.MARKDOWN
assert Lattice.composer_syntax_from_string("org") == Lattice.ComposerSyntax.ORG
assert Lattice.composer_syntax_to_string(Lattice.ComposerSyntax.ORG) == "org"
formatted, body, html = Lattice.org_render("*bold* [[https://example.org][docs]]")
assert formatted and html == '<strong>bold</strong> <a href="https://example.org">docs</a>', html
assert Lattice.org_to_html("plain") is None
print("org:", feedback, html)
print("members:", [m.get_display_name() for m in demo.get_members(Lattice.DEMO_ROOM_ID)])
print("hue:", Lattice.text_sender_hue("@alice:example.org"), repr(Lattice.text_activity_label(0, 0, Lattice.TimeFormat(0))))
app2 = Lattice.App.new(None)
app2.activate_demo()
print("app demo:", app2.get_demo(), app2.get_sync_state().value_nick, app2.get_account_label(),
      app2.get_chat_controller(Lattice.DEMO_ROOM_ID).get_room_id())
# M1: accounts as a binding sees them (no network: an empty manager with
# in-memory secrets), the offline room of the demo, room commands, the
# schema helpers settings pages use, and metadata stripping on bytes.
from gi.repository import GLib
mgr = app2.get_accounts()
mgr.use_memory_secrets()
print("accounts:", mgr.get_accounts().get_n_items(), mgr.get_active(), mgr.get_data_dir() is not None)
assert mgr.get_secret_store() is not None
try:
    mgr.new_account("http://example.org")
    raise AssertionError("plain http to a remote host must be refused")
except GLib.Error as e:
    print("refused:", e.domain)
acct = mgr.new_account("https://matrix.example.org")
print("new account:", acct.get_homeserver(), acct.get_signed_in(), acct.get_sync_state().value_nick,
      acct.get_rooms().get_n_items())
droom = app2.get_room(Lattice.DEMO_ROOM_ID)
print("demo room:", droom.get_display_name(), droom.get_join_rule().value_nick, droom.get_encrypted(),
      droom.can(Lattice.RoomPermission.KICK), droom.get_members().get_n_items())
seen = []
ctl.connect("room-command", lambda c, cmd, arg: seen.append((cmd, arg)) or True)
ok, feedback = ctl.send_text("/topic hello there")
print("room command:", ok, seen)
assert seen == [("topic", "hello there")]
opt = Lattice.Config.schema_lookup("security.send_read_receipts")
print("schema:", opt.get_title(), opt.get_section(), Lattice.Config.schema_lookup("ui.time_format").get_choices())
assert opt.get_title() == "Send read receipts" and opt.get_section() == "security"
png = (b"\x89PNG\r\n\x1a\n" + b"\x00\x00\x00\x0dIHDR" + b"\x00\x00\x00\x01\x00\x00\x00\x01\x08\x02\x00\x00\x00" + b"\x00" * 4
       + b"\x00\x00\x00\x07tEXtGPS 52N" + b"\x00" * 4 + b"\x00\x00\x00\x00IEND\xaeB`\x82")
clean, changed = Lattice.media_strip_metadata(GLib.Bytes.new(png), None)
print("strip:", changed, b"GPS" in clean.get_data(), Lattice.media_sniff_mimetype(clean, "x.txt"))
assert changed and b"GPS" not in clean.get_data()
# end-to-end encryption: the demo's security center and a verification
app.activate_demo()
sec = app.get_security()
assert sec is not None and sec.get_crypto_state() == Lattice.CryptoState.READY
devs = sec.get_devices(None)
print("security:", sec.dup_summary(), [d.get_device_id() for d in devs])
session = sec.verify_device("@alice:lattice.demo", "ALICEPHONE")
emoji = session.get_emoji()
names = session.get_emoji_names()
ok, a, b, c = session.get_decimals()
print("verification:", session.get_title(), len(emoji), names[0], ok, a)
assert len(emoji) == 7 and len(names) == 7 and ok
assert session.confirm() and session.get_state() == Lattice.VerificationState.DONE
if Lattice.qr_is_supported():
    modules, width = Lattice.qr_encode(GLib.Bytes.new(b"MATRIX qr from gi"))
    print("qr:", width, modules.get_size())
    assert modules.get_size() == width * width
    if Lattice.qr_can_decode():
        # draw the modules as a PGM (4 px each, 4-module quiet zone) and read it back
        m = modules.get_data()
        side = (width + 8) * 4
        rows = bytearray()
        for y in range(side):
            for x in range(side):
                mx, my = x // 4 - 4, y // 4 - 4
                dark = 0 <= mx < width and 0 <= my < width and m[my * width + mx] == 1
                rows.append(0 if dark else 255)
        pgm = b"P5\n%d %d\n255\n" % (side, side) + bytes(rows)
        payload = Lattice.qr_decode_image(pgm)
        print("qr-decode:", payload.get_data())
        assert payload.get_data() == b"MATRIX qr from gi"
        got = Lattice.qr_payload_from_scanner("QR-Code", GLib.Bytes.new(b"MATRIX x"))
        assert got.get_data() == b"MATRIX x"
# chat export: options, argument parsing, the plaintext gate (an encrypted demo room)
opts = Lattice.ExportOptions.new()
opts.set_include_media(True)
assert opts.get_include_media() and opts.get_include_state() and not opts.get_confirmed()
parsed, fmt, path = Lattice.export_parse_arguments("json ~/out.json --no-state")
assert fmt == Lattice.ExportFormat.JSON and path == "~/out.json" and not parsed.get_include_state()
room = app.get_room("!dm-alice:lattice.demo")
assert room.export_needs_confirmation()
print("export:", Lattice.export_format_get_extension(fmt), room.export_suggest_filename(Lattice.ExportFormat.ORG)[:10])
loop = GLib.MainLoop()
outcome = {}
def on_exported(src, res):
    try:
        src.export_finish(res)
        outcome["ok"] = True
    except GLib.Error as e:
        outcome["code"] = e.code
    loop.quit()
room.export_async(Lattice.ExportFormat.ORG, os.path.join(os.environ["HOME"], "x.org"), None, None, on_exported)
loop.run()
assert outcome.get("code") == Lattice.Error.NEEDS_CONFIRMATION, outcome
idps = Lattice.identity_providers_parse('{"flows":[{"type":"m.login.sso","identity_providers":[{"id":"gl","name":"GitLab"}]}]}')
print("idps:", [(i.get_id(), i.get_name()) for i in idps])
assert idps.get_n_items() == 1
# notification settings: the demo's in-memory push rules, keywords as a string array
notif = app.get_notification_settings()
assert notif is not None and not notif.get_server_default()
kw = notif.get_keywords()
assert "lattice" in kw, kw
ok, level = Lattice.room_notification_level_from_string("mute")
assert ok and level == Lattice.RoomNotificationLevel.MUTE
print("notifications:", Lattice.notification_toggle_get_label(Lattice.NotificationToggle.DIRECT), sorted(kw))
# sign in with QR: the demo's stand-in, the half-block rendering (a string array)
qr = Lattice.QrLogin.new_demo(True)
assert qr.get_is_new_device() and qr.get_check_code() == 42
assert qr.get_state() == Lattice.QrLoginState.SHOWING
lines = Lattice.QrLogin.render_text(GLib.Bytes.new(bytes([1, 0, 0, 1])), 2)
assert len(lines) == 3 and len(lines[0]) == 6, lines
# dehydrated devices: the demo keeps one
assert app.get_security().get_dehydrated_state() == Lattice.DehydratedState.ACTIVE
print("qr-login:", qr.get_status_text(), len(lines))
# threads: the demo room's thread list (a GListModel), a thread view and its summary
threads = app.get_threads(Lattice.DEMO_ROOM_ID)
assert threads is not None and threads.get_n_items() == 2
first = threads.get_item(0)
assert first.get_reply_count() == 2 and "replies" in first.describe()
view = app.get_thread_timeline(Lattice.DEMO_ROOM_ID, first.get_root_id())
assert view.get_n_events() == 3
ctl = app.get_thread_controller(Lattice.DEMO_ROOM_ID, first.get_root_id())
assert ctl.get_thread_root() == first.get_root_id()
print("threads:", first.get_root_id(), first.describe()[:9])
# image packs: the demo's pack for a picker (a GListModel), outgoing custom emoji, the upload-limit check
packs = app.get_sticker_packs(Lattice.DEMO_ROOM_ID, Lattice.StickerUsage.EMOTICON)
assert packs.get_n_items() >= 1 and packs.get_item(packs.get_n_items() - 1).get_source() == Lattice.StickerPackSource.USER
html = Lattice.Sticker.packs_render_emoticons(packs, "yay :party:", None)
assert html is not None and "data-mx-emoticon" in html, html
assert Lattice.media_check_upload_size(10, 0)
try:
    Lattice.media_check_upload_size(11, 10)
    raise AssertionError("over the limit")
except GLib.Error as e:
    assert e.matches(Lattice.error_quark(), Lattice.Error.TOO_LARGE), e
print("emotes:", packs.get_n_items(), len(html))
# spaces: the room list's spaces (GListModels), nested filtering, the hierarchy parser
rooms = app.get_rooms()
spaces = rooms.list_spaces()
assert spaces.get_n_items() == 3
assert rooms.room_in_space("!hq:matrix.org", Lattice.DEMO_SPACE_PROJECT)
children, nxt = Lattice.space_hierarchy_parse(
    '{"rooms":[{"room_id":"!s:x.test","children_state":[{"type":"m.space.child","state_key":"!a:x.test",'
    '"content":{"via":["x.test"]}}]},{"room_id":"!a:x.test","name":"A"}],"next_batch":"n"}', "!s:x.test")
assert children.get_n_items() == 1 and nxt == "n" and list(children.get_item(0).get_via()) == ["x.test"]
assert Lattice.server_acl_check_entry("*.example.org")
try:
    Lattice.server_acl_parse_list("good.test bad/one")
    raise AssertionError("a bad ACL entry")
except GLib.Error as e:
    assert e.matches(Lattice.error_quark(), Lattice.Error.INVALID), e
preview = Lattice.RoomPreview.new("!r:x.test", "Room\nname", None, 3, Lattice.JoinRule.KNOCK)
assert preview.get_can_knock() and "\n" not in preview.get_name()
print("spaces:", spaces.get_n_items(), children.get_item(0).get_name())
# polls and locations: the demo's live poll on its row, the vote a click makes (a new strv), typed coordinates
timeline = app.get_timeline(Lattice.DEMO_ROOM_ID)
poll = timeline.lookup_poll("$dev-poll")
assert poll is not None and poll.get_answers().get_n_items() == 3
assert list(poll.toggle_selection("a2")) == ["a2"] and list(poll.dup_own_selections()) == ["a1"]
loc = Lattice.Location.parse_coordinates("52.52, 13.405", "Berlin")
assert loc.dup_map_url().startswith("https://www.openstreetmap.org/") and loc.get_description() == "Berlin"
try:
    Lattice.Location.parse_coordinates("91, 0", None)
    raise AssertionError("out of range")
except GLib.Error as e:
    assert e.matches(Lattice.error_quark(), Lattice.Error.INVALID), e
live = app.get_live_locations(Lattice.DEMO_ROOM_ID)
assert live.get_n_items() >= 1 and live.get_item(0).get_location() is not None
print("polls:", poll.dup_summary(), loc.format_coordinates())

# calls: the demo's call room (no media, no device), the summary and
# participants, device lists (GListModels), the encryption gate and commands
call = app.get_call(Lattice.DEMO_CALL_ROOM_ID)
assert call is not None and call.get_ongoing() and call.get_available()
assert call.get_participants().get_n_items() == 3
assert call.get_participants().get_item(0).get_display_name() == "Alice Chen"
assert call.get_microphones().get_n_items() == 2 and call.get_cameras().get_item(0).get_selected()
assert call.check_join()
assert Lattice.Call.is_command("hangup") and not Lattice.Call.is_command("leave")
assert app.get_call("!gtk:lattice.demo") is None
assert app.demo_ring("!dm-alice:lattice.demo") and app.get_call("!dm-alice:lattice.demo").get_ringing()
assert app.get_call("!dm-alice:lattice.demo").decline()
print("calls:", call.dup_summary(), "|", call.get_encryption_label(), "| supported:", Lattice.Call.is_supported())

# animated images: the demo's GIF decoded into frames (GLYCIN=1), the
# frames' bytes (transfer none) readable after the call, delays, and the
# ui.gif_autoplay decision from a config
gif = demo.get_media("mxc://lattice.demo/lattice-drift")
assert gif.get_data()[:6] == b"GIF89a"
assert Lattice.media_is_animatable_mime("image/gif") and not Lattice.media_is_animatable_mime("image/png")
if Lattice.media_can_decode_animation():
    anim = Lattice.media_decode_animation(gif, 120, 120)
    assert anim.get_n_frames() == 12 and anim.is_animated()
    assert anim.get_width() == 120 and anim.get_height() == 75
    frame = anim.get_frame(3)
    assert frame.get_size() == 120 * 75 * 4
    assert anim.get_frame(12) is None
    assert anim.get_delay_ms(0) == 80 and anim.get_duration_ms() == 960
    try:
        Lattice.media_decode_animation(GLib.Bytes.new(b"<svg/>"), 64, 64)
        raise AssertionError("an SVG decoded")
    except GLib.Error as e:
        assert e.matches(Lattice.error_quark(), Lattice.Error.INVALID), e
gc = Lattice.Config.new()
assert Lattice.media_gif_autoplay_effective(gc, True) == Lattice.GifAutoplay.ALWAYS
assert Lattice.media_gif_autoplay_effective(gc, False) == Lattice.GifAutoplay.CLICK
gc.set_string("ui.gif_autoplay", "never")
assert Lattice.media_gif_autoplay_effective(gc, True) == Lattice.GifAutoplay.NEVER
print("animation:", Lattice.media_can_decode_animation(), Lattice.GifAutoplay.HOVER.value_nick)

# media pickers: the demo's (no network): groups, items (a GListModel),
# a preview's bytes (transfer full) and the sniffed type (out)
picker = Lattice.MediaPicker.new_demo()
assert list(picker.dup_groups()) == ["GifSnap", "GifJif"]
items = picker.get_items("GifSnap")
assert items.get_n_items() == 7 and items.get_item(0).get_title() == "Lattice drift"
assert picker.lookup("GifSnap", 0).get_width() == 240 and picker.get_room_id() == Lattice.DEMO_ROOM_ID
loop = GLib.MainLoop()
got = {}


def on_preview(source, result):
    got["bytes"], got["mime"] = source.load_preview_finish(result)
    loop.quit()


picker.load_preview_async(picker.lookup("GifSnap", 1), None, on_preview)
loop.run()
assert got["mime"] == "image/gif" and got["bytes"].get_data()[:6] == b"GIF89a"
picker.close()
assert picker.get_closed()
print("picker:", picker.get_title(), len(got["bytes"].get_data()), "bytes")

# a theme imported and removed through the typelib (a scratch XDG_CONFIG_HOME)
from gi.repository import Gio  # noqa: E402
theme_path = os.path.join(GLib.get_user_config_dir(), "chosen.json")
with open(theme_path, "w", encoding="utf-8") as f:
    f.write('{"name": "Plum Night", "variant": "dark", "colors": {"window_bg_color": "#1b1030"}}')


def on_theme(source, result):
    got["theme"] = source.import_theme_finish(result)
    loop.quit()


def on_theme_gone(source, result):
    got["removed"] = source.remove_theme_finish(result)
    loop.quit()


app.import_theme_async(Gio.File.new_for_path(theme_path), Lattice.ThemeImportFlags.NONE, None, on_theme)
loop.run()
assert got["theme"] == "plum-night" and app.get_theme().props.label == "Plum Night"
assert app.get_theme().is_user_theme()
app.remove_theme_async(got["theme"], None, on_theme_gone)
loop.run()
assert got["removed"] and app.get_theme().props.nick == "system"
print("theme import:", got["theme"])

# the tray icon and one window per account store: what comes back owned
assert [Lattice.Tray.format_count(n) for n in (0, 7, 99, 100)] == ["", "7", "99", "99+"]
pixel = Lattice.Tray.make_pixmap(bytes(range(16)), 2, 2, 8)
assert pixel.get_type_string() == "(iiay)" and pixel.unpack()[:2] == (2, 2)
instance = Lattice.Instance.new(os.path.join(os.environ.get("TMPDIR", "/tmp"), "gi-store"))
name = instance.get_bus_name()
assert name.startswith("org.lattice.Client.Copy.x") and len(name) == len("org.lattice.Client.Copy.x") + 32, name
assert Lattice.Instance.result_describe(Lattice.InstanceResult.ALONE) is None
print("tray:", Lattice.Tray.format_count(1234), "| instance:", name[:28] + "...",
      Lattice.Instance.result_describe(Lattice.InstanceResult.SHOWN))
