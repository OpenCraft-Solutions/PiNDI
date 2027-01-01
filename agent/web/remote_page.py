"""The remote control page (/remote/<n>): a phone remote for one screen. Its buttons are the TV remote's, sent to the
player as if they came from the TV (RUN_DIR/out<n>.keys): a button mapped under Remote buttons acts on this
device, the others go to the device the picture comes from (its Bluetooth remote or USB-CEC adapter). The TV's
own buttons (on, off, volume, mute) go to the TV over HDMI-CEC. Its script is static/remote.js."""
import json
import socket

from .cec import CEC_ACTIONS, read_cec_remote
from .config import RUN_DIR
from .hostname import device_name
from .outputs import outputs
from .pages import prefix
from .switches import set_power
from .util import esc, read_kv

# The TV remote's buttons on the page: name: (CEC UI command, label, accessible name).
KEYS = {
    "up": (0x01, "&#9650;", "Up"), "down": (0x02, "&#9660;", "Down"), "left": (0x03, "&#9664;", "Left"),
    "right": (0x04, "&#9654;", "Right"), "ok": (0x00, "OK", "OK"), "back": (0x0D, "&#8617;", "Back"),
    "home": (0x09, "&#8962;", "Home"), "menu": (0x0B, "&#9776;", "Menu"), "play": (0x44, "&#9199;&#xFE0E;", "Play / pause"),
    "rewind": (0x48, "&#9194;&#xFE0E;", "Rewind"), "forward": (0x49, "&#9193;&#xFE0E;", "Fast forward"),
    "chup": (0x30, "+", "Channel up"), "chdown": (0x31, "&minus;", "Channel down"),
    "red": (0x72, "", "Red"), "green": (0x73, "", "Green"), "yellow": (0x74, "", "Yellow"), "blue": (0x71, "", "Blue"),
    **{str(d): (0x20 + d, str(d), str(d)) for d in range(10)},
}
TV_CMDS = {"vol-up": 0x41, "vol-down": 0x42, "mute": 0x43}


def remote_output(n):
    return next((o for o in outputs() if o["n"] == n and o["enabled"]), None)


def remote_state(n):
    """What the page shows at the top, polled: what is on the screen, and where the buttons go."""
    o = remote_output(n)
    if not o:
        return {"error": "this screen is off or doesn't exist"}
    cec = read_kv("%s/out%d.cec" % (RUN_DIR, n))
    return {"source": o["source"] or o["stream"] or "", "state": o["state"], "power": o["power"],
            "to": cec.get("forward", "") if o["cec_forward"] else "", "tv_remote": o["cec_remote"]}


def app_head(title, short, page, css):
    """The start of a remote's page (/remote/<page>): full screen on a phone; added to the home screen, it opens like
    an app under its short name."""
    return ("<!doctype html><html lang=en><head><meta charset=utf-8><base href='%s/'><meta name=viewport "
            "content='width=device-width,initial-scale=1,viewport-fit=cover,user-scalable=no'>"
            "<meta name=theme-color content='#05070a'><meta name=mobile-web-app-capable content=yes>"
            "<meta name=apple-mobile-web-app-capable content=yes>"
            "<meta name=apple-mobile-web-app-status-bar-style content=black-translucent>"
            "<meta name=apple-mobile-web-app-title content='%s'>"
            "<link rel=manifest crossorigin=use-credentials href='remote/%s.webmanifest'>"
            "<link rel=icon href=favicon.svg type='image/svg+xml'>"
            "<link rel=apple-touch-icon href=favicon.svg>"
            "<title>%s</title><link rel=stylesheet href=%s></head>") % (
        esc(prefix()), esc(short), page, esc(title), css)


def remote_page(n, session):
    """The page itself."""
    o = remote_output(n)
    name = device_name()
    head = app_head("Remote · %s · Output %d" % (name, n), ("Remote %d" % n) if name.lower() == "pindi" else name[:14],
                    n, "remote.css")
    if not o:
        return head + ('<body class="rc"><main class="rc-off"><p>Output %d is off or doesn&#39;t exist.</p>'
                       '<a href="./#outputs">Back to the device</a></main></body></html>' % n)
    st = remote_state(n)
    mapped = {k["code"]: k["action"] for k in read_cec_remote().get(n, {}).get("keys", [])}
    actions = dict(CEC_ACTIONS)

    def key(k, cls=""):
        code, label, aria = KEYS[k]
        local = actions.get(mapped.get(code), "")
        local = local.replace("&hellip;", "") if local else ""
        return ('<button type="button" class="rc-k %s%s" data-key="%02x" aria-label="%s">%s%s</button>' % (
            cls, " rc-local" if local else "", code, esc(aria) + (" (%s)" % local if local else ""), label,
            '<small>%s</small>' % local if local else ""))

    digits = "".join(key(str(d), "rc-digit") for d in (1, 2, 3, 4, 5, 6, 7, 8, 9)) + \
        '<span></span>' + key("0", "rc-digit") + '<span></span>'
    body = (
        '<body class="rc"><main id="rc" data-n="%d" data-csrf="%s">'
        '<div class="rc-top"><a class="rc-icon" href="./#outputs" aria-label="Back to the device">&#8249;</a>'
        '<div class="rc-title"><b>%s &middot; Output %d</b><span id="rc-source">%s</span></div>'
        '<button type="button" class="rc-icon" id="rc-full" aria-label="Full screen">&#x26F6;</button></div>'
        '<div class="rc-row rc-tv"><button type="button" class="rc-k rc-power%s" id="rc-power" data-tv="power" '
        'aria-label="TV on or off">&#x23FB;</button><span class="rc-to" id="rc-to">%s</span>'
        '<button type="button" class="rc-k" data-tv="mute" aria-label="Mute"><span class="rc-word">MUTE</span></button></div>'
        '<div class="rc-pad">%s%s%s%s%s</div>'
        '<div class="rc-row">%s%s%s</div>'
        '<div class="rc-row">%s%s%s</div>'
        '<div class="rc-rockers"><div class="rc-rocker"><button type="button" class="rc-k" data-tv="vol-up" '
        'aria-label="Volume up">+</button><span>VOL</span><button type="button" class="rc-k" data-tv="vol-down" '
        'aria-label="Volume down">&minus;</button></div>'
        '<div class="rc-rocker">%s<span>CH</span>%s</div></div>'
        '<div class="rc-row rc-colours">%s%s%s%s</div>'
        '<details class="rc-more"><summary>123</summary><div class="rc-digits">%s</div></details>'
        '<p class="rc-msg" id="rc-msg" role="status"></p></main><script src=remote.js></script></body></html>') % (
        n, esc(session["csrf"]), esc(name), n, esc(st["source"] or "Nothing playing"),
        " rc-on" if o["power"] != "off" else "", esc(_to_text(st)),
        key("up", "rc-up"), key("left", "rc-left"), key("ok", "rc-ok"), key("right", "rc-right"),
        key("down", "rc-down"),
        key("back"), key("home"), key("menu"),
        key("rewind"), key("play"), key("forward"),
        key("chup"), key("chdown"),
        key("red", "rc-red"), key("green", "rc-green"), key("yellow", "rc-yellow"), key("blue", "rc-blue"), digits)
    return head + body


def _to_text(st):
    return "Buttons go to %s" % st["to"] if st.get("to") else ""


def app_manifest(name, short, start, orientation):
    return json.dumps({"name": name, "short_name": short, "start_url": start, "scope": "%s/remote/" % prefix(),
                       "display": "fullscreen", "orientation": orientation, "background_color": "#05070a",
                       "theme_color": "#05070a",
                       "icons": [{"src": "%s/favicon.svg" % prefix(), "sizes": "any", "type": "image/svg+xml"}]})


def remote_manifest(n):
    """Added to a phone's home screen, the remote opens full screen, straight to this output."""
    name = device_name()
    plain = name.lower() == "pindi"
    return app_manifest("PiNDI remote %s %d" % ("" if plain else name, n), ("Remote %d" % n) if plain else name[:12],
                        "%s/remote/%d" % (prefix(), n), "portrait")


def _send(n, text):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        s.sendto(text.encode(), "%s/out%d.keys" % (RUN_DIR, n))
        return True
    except OSError:
        return False
    finally:
        s.close()


def act_remote_key(form):
    """A button pressed (down=1, repeated while held) or let go (down=0) on the page: JSON, for its script."""
    try:
        n, code = int(form.get("n", "")), int(form.get("code", ""), 16)
    except ValueError:
        return {"json": {"error": "unknown output or button"}, "code": 400}
    if not remote_output(n) or code not in {k[0] for k in KEYS.values()}:
        return {"json": {"error": "unknown output or button"}, "code": 400}
    if not _send(n, "44:%02x" % code if form.get("down") == "1" else "45"):
        return {"json": {"error": "the player isn't running"}, "code": 503}
    return {"json": {"ok": True}, "code": 200}


def act_remote_tv(form, who):
    """The TV's own buttons: on, off (as Turn screen on / off), volume and mute (HDMI-CEC). JSON."""
    try:
        n = int(form.get("n", ""))
    except ValueError:
        n = 0
    cmd = form.get("cmd", "")
    if not remote_output(n) or cmd not in ("power-on", "power-off", *TV_CMDS):
        return {"json": {"error": "unknown output or command"}, "code": 400}
    if cmd.startswith("power-"):
        code, result = set_power(n, cmd == "power-on", who)
        return {"json": result, "code": code}
    if not _send(n, "tv:%02x" % TV_CMDS[cmd]):
        return {"json": {"error": "the player isn't running"}, "code": 503}
    return {"json": {"ok": True}, "code": 200}
