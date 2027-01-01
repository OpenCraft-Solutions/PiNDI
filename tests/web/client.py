"""Drive the web interface on 127.0.0.1:PORT (tests/web/run.sh starts it): sign in, open every page, send every form
on the dashboard as it is, use the API, back up and restore, sign out. Exits 1 on anything unexpected."""
import html.parser
import http.client
import json
import os
import re
import socket
import ssl
import sys
import time
import urllib.parse

PORT = int(sys.argv[1])
CTX = ssl._create_unverified_context()  # the device's own self-signed certificate
cookie = {}
failures = []


def req(method, path, body=None, headers=None):
    try:
        return request(method, path, body, headers)
    except (OSError, http.client.HTTPException) as e:  # e.g. the connection closed: the handler failed
        if path != "/login" or method != "GET":  # (the first ones, while the server starts)
            expect("%s %s: %s" % (method, path, e), False)
        raise


def request(method, path, body=None, headers=None):
    conn = http.client.HTTPSConnection("127.0.0.1", PORT, context=CTX, timeout=60)
    h = dict(headers or {})
    if cookie:
        h["Cookie"] = "; ".join("%s=%s" % kv for kv in cookie.items())
    if isinstance(body, dict):
        body = urllib.parse.urlencode(body)
        h["Content-Type"] = "application/x-www-form-urlencoded"
    conn.request(method, path, body=body, headers=h)
    r = conn.getresponse()
    data = r.read().decode("utf-8", "replace")
    for k, v in r.getheaders():
        if k.lower() == "set-cookie":
            name, _, val = v.split(";")[0].partition("=")
            if val:
                cookie[name] = val
            else:
                cookie.pop(name, None)
    return r.status, dict((k.lower(), v) for k, v in r.getheaders()), data


def expect(what, ok):
    if not ok:
        failures.append(what)
        print("FAIL:", what)


class Forms(html.parser.HTMLParser):
    """The POST forms on a page, with the values a browser would send unchanged."""

    def __init__(self):
        super().__init__()
        self.forms, self.cur, self.select, self.text = [], None, None, None

    def handle_starttag(self, tag, a):
        a = dict(a)
        if tag == "form" and (a.get("method") or "").lower() == "post":
            self.cur = [urllib.parse.urljoin("/", a.get("action") or ""), []]
            self.forms.append(self.cur)
        elif self.cur is None or not a.get("name") and tag != "option":
            return
        elif tag == "input":
            kind = (a.get("type") or "text").lower()
            if kind == "file" or kind in ("checkbox", "radio") and "checked" not in a:
                return
            self.cur[1].append([a["name"], a.get("value") or ("on" if kind in ("checkbox", "radio") else "")])
        elif tag == "select":
            self.select = [a["name"], None, None]
            self.cur[1].append(self.select)
        elif tag == "option" and self.select is not None:
            if self.select[2] is None:
                self.select[2] = a.get("value", "")
            if "selected" in a:
                self.select[1] = a.get("value", "")
        elif tag == "textarea":
            self.text = [a["name"], ""]
            self.cur[1].append(self.text)

    def handle_data(self, d):
        if self.text is not None:
            self.text[1] += d

    def handle_endtag(self, tag):
        if tag == "form":
            self.cur = None
        elif tag == "select" and self.select is not None:
            self.select[1] = self.select[1] if self.select[1] is not None else self.select[2] or ""
            del self.select[2]
            self.select = None
        elif tag == "textarea":
            self.text = None


def forms(page):
    p = Forms()
    p.feed(page)
    return [(action, [tuple(f) for f in fields]) for action, fields in p.forms]


def flash(page):
    """The message an action left (not the banner of a network change waiting to be kept)."""
    for m in re.finditer(r'<div class="msg (ok|warn|err)">(.*?)</div>', page):
        if "New network settings are active" not in m.group(2):
            return m.group(1), re.sub(r"<[^>]+>", "", m.group(2))
    return None, ""


for _ in range(120):  # the broker makes the certificate first
    try:
        req("GET", "/login")
        break
    except OSError:
        time.sleep(0.5)
for path, kind in (("/style.css", "text/css"), ("/app.js", "application/javascript"),
                   ("/mixer.js", "application/javascript"), ("/favicon.svg", "image/svg+xml"),
                   ("/mixer-remote.js", "application/javascript"), ("/mixer-remote.css", "text/css"),
                   ("/remote/mixer.webmanifest", "application/manifest+json"),
                   ("/manifest.webmanifest", "application/manifest+json")):
    st, h, body = req("GET", path)
    expect("%s: %d %s" % (path, st, h.get("content-type")), st == 200 and h.get("content-type", "").startswith(kind) and body)
st, h, _ = req("GET", "/")
expect("/ before signing in goes to /login", st in (302, 303) and h.get("location", "").endswith("/login"))
st, h, _ = req("GET", "/remote/mixer")
expect("/remote/mixer before signing in returns there after", st in (302, 303) and
       h.get("location", "").endswith("/login?next=/remote/mixer"))
st, _, _ = req("GET", "/api/v1/status")
expect("the API without a token: 401", st == 401)
st, _, body = req("POST", "/login", {"user": "admin", "password": "wrong"})
expect("a wrong password: 401", st == 401 and "Wrong user or password" in body)
st, h, _ = req("POST", "/login", {"user": "admin", "password": "Test-pass-1"})
expect("signing in", st in (302, 303) and "pindi_session" in cookie)

for path in ("/", "/mixer", "/remote/mixer", "/logs", "/os-update", "/update", "/diagnostics"):
    st, _, body = req("GET", path)
    expect("%s: %d" % (path, st), st == 200 and body.strip())
for path in ("/mixer/state", "/api/status", "/backup", "/update/log"):
    st, h, body = req("GET", path)
    expect("%s: %d" % (path, st), st == 200)
    if "json" in h.get("content-type", ""):
        json.loads(body)

_, _, dash = req("GET", "/")
csrf = re.search(r'name="csrf" value="([^"]+)"', dash).group(1)
# Every form as it is (a few need a file, a password or the device itself: below or not here).
SKIP = {"/logout", "/reboot", "/restart", "/update", "/reset", "/restore", "/password", "/os-update", "/tls",
        "/display"}  # /display: its button says on or off (below)
sent = []
for action, fields in forms(dash):
    if action in SKIP:
        continue
    sent.append(action)
    st, _, _ = req("POST", action, urllib.parse.urlencode(fields),
                   {"Content-Type": "application/x-www-form-urlencoded"})
    expect("%s: %d" % (action, st), st in (302, 303))
    st, _, page = req("GET", "/")
    kind, text = flash(page)
    expect("%s: %s %s" % (action, kind, text), st == 200 and kind != "err")
    time.sleep(0.2)
forms = {"/output", "/device", "/network", "/recording"}
if os.environ.get("PINDI_TEST_PC"):  # a PC's Wi-Fi is its operating system's: no form
    expect("a PC: no Wi-Fi form", "/wifi" not in sent)
else:
    forms.add("/wifi")
expect("the dashboard's forms were found", forms <= set(sent))

if "New network settings are active" in req("GET", "/")[2]:  # the network form, sent above: keep it
    req("POST", "/network/confirm", {"csrf": csrf})
    expect("the network change kept", "New network settings are active" not in req("GET", "/")[2])
st, _, _ = req("POST", "/password", {"csrf": csrf, "current": "nope", "new": "a", "confirm": "a"})
expect("/password with a wrong one is refused", flash(req("GET", "/")[2]) == ("err", "Current password is wrong."))
st, _, _ = req("POST", "/output", {"csrf": csrf, "n": "1", "enabled": "1", "stream": "CAM 2", "rotate": "180"})
kind, text = flash(req("GET", "/")[2])
expect("/output saves a change: %s" % text, kind == "ok" and "CAM 2" in text)
st, _, _ = req("POST", "/output", {"csrf": csrf, "n": "1", "rotate": "45"})
expect("/output refuses a wrong value", flash(req("GET", "/")[2]) == ("err", "Invalid display setting."))
req("POST", "/output/source", {"csrf": csrf, "n": "1", "pick": "\tCAM 3"})
kind, text = flash(req("GET", "/")[2])
expect("/output/source switches live: %s" % text, kind == "ok" and "CAM 3" in text and
       re.search(r'^PINDI_OUT1_STREAM="?CAM 3"?\s*$', open("/etc/default/pindi").read(), re.M))
req("POST", "/output/source", {"csrf": csrf, "n": "1", "pick": "300.1.1.1\tCAM 3"})
expect("/output/source refuses a wrong address", flash(req("GET", "/")[2])[0] == "err")
req("POST", "/output/source", {"csrf": csrf, "n": "9", "pick": "\tCAM 3"})
expect("/output/source refuses an unknown output", flash(req("GET", "/")[2])[0] == "err")

# Screens off and on: each screen's button, and every screen at once on the Overview (the stand-in player confirms)
expect("the screens' power buttons", dash.count('action="display"') == 3 and ">Turn screen off</button>" in dash and
       "All screens off" in dash)
req("POST", "/display", {"csrf": csrf, "n": "1", "on": "0"})
page = req("GET", "/")[2]
expect("/display turns a screen off: %s %s" % flash(page), flash(page) == ("ok", "Output 1 turned off.") and
       open("/run/pindi-ctl/out1.power").read() == "off\n" and ">Turn screen on</button>" in page and
       "turned off</span>" in page)
req("POST", "/display", {"csrf": csrf, "n": "0", "on": "1"})
page = req("GET", "/")[2]
expect("/display turns every screen on: %s %s" % flash(page), flash(page) == ("ok", "Every screen turned on.") and
       not os.path.exists("/run/pindi-ctl/out1.power") and ">Turn screen on</button>" not in page)
req("POST", "/display", {"csrf": csrf, "n": "9", "on": "0"})
expect("/display refuses an unknown output", flash(req("GET", "/")[2])[0] == "err")
req("POST", "/display", {"csrf": csrf, "n": "1", "on": "maybe"})
expect("/display refuses neither on nor off", flash(req("GET", "/")[2])[0] == "err")
mixer = {"csrf": csrf, "on": "1", "src1": "CAM 1", "src2": "CAM 2", "ndi_program": "1", "keyboard": "1"}
for keys, want in (({"key_cut": "Enter", "key_src2": ""}, ("ok", "Mixer saved")),
                   ({"key_cut": "t"}, ("err", "set for both")), ({"key_cut": "blah"}, ("err", "Unknown key"))):
    req("POST", "/mixer", dict(mixer, **keys))
    kind, text = flash(req("GET", "/")[2])
    expect("/mixer with %s: %s %s" % (keys, kind, text), kind == want[0] and want[1] in text)
env = open("/etc/default/pindi").read()
expect("the mixer's keys are saved", re.search(r'^PINDI_MIXER_KEY_CUT="?enter"?\s*$', env, re.M) and
       re.search(r'^PINDI_MIXER_KEY_SRC2="?none"?\s*$', env, re.M))
_, _, body = req("GET", "/mixer")
expect("the mixer page has the keys", "&quot;enter&quot;: &quot;cut&quot;" in body and "Enter cut" in body)
_, _, body = req("GET", "/remote/mixer")
m = re.search(r'data-state="([^"]*)"', body)
state = json.loads(html.unescape(m.group(1))) if m else {}
expect("the mixer's phone console has the sources", state.get("on") is True and
       [s["label"] for s in state["sources"]] == ["CAM 1", "CAM 2"])
DECK = "src1,src2,src3,src4,src5,src6,src7,src8,src9,src10,overlay,cut,auto,blank,freeze".split(",")


def deck(keys, **more):
    """Send the mixer form with these keypad keys: the message, and the layout then in the settings file."""
    f = dict(mixer, **more)
    f.update(("deck_1500_3005_%d" % i, k) for i, k in enumerate(keys))
    req("POST", "/mixer", f)
    kind, text = flash(req("GET", "/")[2])
    m = re.search(r'^PINDI_MIXER_DECK_1500_3005="?([^"\n]*)"?\s*$', open("/etc/default/pindi").read(), re.M)
    return kind, text, m.group(1) if m else ""


page = req("GET", "/")[2]
expect("the keypad's keys are on the page, the default layout chosen", "Keypad A" in page and "Keypad B" not in page and
       [re.search(r'name="deck_1500_3005_%d".*?value="(\w+)" selected' % i, page).group(1) for i in range(15)] == DECK)
mine = ["cut", "none"] + DECK[:13]
got = deck(mine)
expect("a keypad layout is saved: %s %s %s" % got, got[0] == "ok" and got[2] == ",".join(mine))
got = deck([])
expect("a form without the keypad leaves its layout: %s %s %s" % got, got[2] == ",".join(mine))
got = deck(["blah"] + DECK[1:])
expect("an unknown function is refused: %s %s %s" % got, got[0] == "err" and got[2] == ",".join(mine))
got = deck(mine, deck_1500_3005_default="1")
expect("back to the default layout: %s %s %s" % got, got[0] == "ok" and got[2] == "")


def tally(**f):
    req("POST", "/tally", dict({"csrf": csrf}, **f))
    return flash(req("GET", "/")[2])


got = tally(port="9800", program="1", **{"from": "10.0.0.7"})
env = open("/etc/default/pindi").read()
expect("tally from a switcher is saved: %s %s" % got, got[0] == "ok" and 'PINDI_TALLY_PORT="9800"' in env and
       'PINDI_TALLY_FROM="10.0.0.7"' in env and 'PINDI_TALLY_PROGRAM="1"' in env and "port 9800" in req("GET", "/")[2])
for f, want in (({"port": "80"}, "between 1024"), ({"port": "5961"}, "NDI uses"), ({"port": "9101"}, "other PiNDIs"),
                ({"port": "9800", "from": "nobody"}, "must look like"), ({"port": "9800", "program": "3"}, "Invalid")):
    got = tally(**f)
    expect("tally with %s: %s %s" % ((f,) + got), got[0] == "err" and want in got[1])
req("POST", "/output", {"csrf": csrf, "n": "1", "enabled": "1", "stream": "srt://:9800"})
got = flash(req("GET", "/")[2])
expect("a stream on the tally's port: %s %s" % got, got[0] == "err" and "tally" in got[1])
for a, want in (("3", "ok"), ("70000", "err")):
    req("POST", "/outgoing", {"csrf": csrf, "device": "/dev/v4l/by-id/usb-Test", "name": "CAM", "tally": a})
    got = flash(req("GET", "/")[2])
    expect("an input's tally address %s: %s %s" % ((a,) + got), got[0] == want)
expect("the address is saved", 'PINDI_IN1_TALLY="3"' in open("/etc/default/pindi").read())


def light(**pins):
    """Send input 1's form with these tally light fields: the message."""
    req("POST", "/outgoing", dict({"csrf": csrf, "device": "/dev/v4l/by-id/usb-Test", "name": "CAM"}, **pins))
    return flash(req("GET", "/")[2])


if os.environ.get("PINDI_TEST_PC"):
    expect("a PC: no tally light fields", "led_red" not in page)
else:
    got = light(led_red="17", led_green="27", led_blue="22", led_common="anode")
    env = open("/etc/default/pindi").read()
    expect("the tally light is saved: %s %s" % got, got[0] == "ok" and 'PINDI_IN1_LED_RED="17"' in env and
           'PINDI_IN1_LED_BLUE="22"' in env and 'PINDI_IN1_LED_COMMON="anode"' in env)
    expect("and shown", '<option value="17" selected>GPIO 17 (pin 11)' in req("GET", "/")[2])
    for pins, want in (({"led_red": "17", "led_green": "17"}, "its own GPIO"), ({"led_red": "2"}, "Invalid tally"),
                       ({"led_blue": "26"}, "already uses GPIO 26")):
        got = light(**pins)
        expect("a tally light with %s: %s %s" % ((pins,) + got), got[0] == "err" and want in got[1])
    light(led_red="18")
    req("POST", "/csi", {"csrf": csrf, "cam1": "2", "audio": "CAM1"})
    got = flash(req("GET", "/")[2])
    expect("HDMI audio on the light's pin: %s %s" % got, got[0] == "err" and "GPIO 18" in got[1])
    light()
    req("POST", "/csi", {"csrf": csrf, "cam1": "2", "audio": "CAM1"})
    got = light(led_red="18")
    expect("a light on HDMI audio's pin: %s %s" % got, got[0] == "err" and "I2S" in got[1])


def control(dev, device="/dev/v4l/by-id/usb-Test", **more):
    """Send an input's form with the TVs' remote buttons going to dev ("", "bluetooth" or an adapter): the message."""
    req("POST", "/outgoing", dict({"csrf": csrf, "device": device, "name": "CAM", "remote": dev}, **more))
    return flash(req("GET", "/")[2])


ADAPTER, SETTINGS = "/dev/serial/by-id/usb-Pulse-Eight_CEC", "/etc/default/pindi"  # (input 2 has it: run.sh)
expect("a USB-CEC adapter that is gone is still shown", "usb-Pulse-Eight_CEC (not connected)" in req("GET", "/")[2])
got = control(ADAPTER, "/dev/v4l/by-id/usb-Two")
expect("and kept: %s %s" % got, got[0] == "ok" and 'PINDI_IN2_CEC="%s"' % ADAPTER in open(SETTINGS).read() and
       'PINDI_IN2_REMOTE="cec"' in open(SETTINGS).read())
for dev in ("/dev/sda", ADAPTER):
    got = control(dev)
    expect("input 1 with the adapter %s: %s %s" % ((dev,) + got), got[0] == "err" and "USB-CEC" in got[1])
got = control("", "/dev/v4l/by-id/usb-Two")
expect("control off: %s %s" % got, got[0] == "ok" and ADAPTER not in open(SETTINGS).read() and
       "PINDI_IN2_REMOTE" not in open(SETTINGS).read())

# The Bluetooth remote: one input per device, the kind of device, pairing, and the Try buttons through the sender
got = control("bluetooth", enabled="1", remote_device="apple")
expect("input 1 to a Bluetooth remote: %s %s" % got, got[0] == "ok" and 'PINDI_IN1_REMOTE="bluetooth"' in
       open(SETTINGS).read() and 'PINDI_IN1_REMOTE_DEVICE="apple"' in open(SETTINGS).read())
got = control("bluetooth", "/dev/v4l/by-id/usb-Two")
expect("not a second one: %s %s" % got, got[0] == "err" and "Input 1" in got[1])
got = control("bluetooth", enabled="1", remote_device="toaster")
expect("an unknown kind of device: %s %s" % got, got[0] == "err")
page = req("GET", "/")[2]
expect("the input's card: Bluetooth, Pair and the Try buttons", 'action="bt/pair"' in page and
       'data-remote-key="select"' in page and 'data-remote-slot="1"' in page)
req("POST", "/bt/pair", {"csrf": csrf})
got = flash(req("GET", "/")[2])
expect("Pair without the remote's service: %s %s" % got, got[0] == "err" and "running yet" in got[1])
listen = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)  # stands in for the sender's socket for input 1
try:
    os.unlink("/run/pindi/in1.cec")
except FileNotFoundError:
    pass
listen.bind("/run/pindi/in1.cec")
listen.settimeout(2)
st, _, body = req("POST", "/remote/test", {"csrf": csrf, "slot": "1", "key": "select"})
heard = [listen.recv(200).decode() for _ in range(2)] if st == 200 else []
expect("a Try button goes through the sender, pressed and let go: %d %s %s" % (st, body, heard),
       st == 200 and heard == ['<pindi_cec version="1" message="44:00"/>', '<pindi_cec version="1" message="45"/>'])
listen.close()
os.unlink("/run/pindi/in1.cec")
st, _, body = req("POST", "/remote/test", {"csrf": csrf, "slot": "1", "key": "power"})
expect("not a button it doesn't have: %d" % st, st == 400)
st, _, body = req("POST", "/remote/test", {"csrf": csrf, "slot": "1", "key": "up"})
expect("the sender not there: %d %s" % (st, body), st == 503)
got = control("", enabled="1")
expect("Bluetooth remote off: %s %s" % got, got[0] == "ok" and "PINDI_IN1_REMOTE=" not in open(SETTINGS).read())
for v in "0", "1":
    req("POST", "/output", {"csrf": csrf, "n": "2", "enabled": "1", "cec_remote": "1", "cec_forward": v})
    expect("buttons without a mapping: %s" % v,
           ('PINDI_OUT2_CEC_FORWARD="0"' in open(SETTINGS).read()) == (v == "0"))
expect("the source the buttons go to is shown", "without a mapping control RACK (STICK)" in req("GET", "/")[2])
LEARN = "/run/pindi-ctl/out2.learn"
st, _, body = req("POST", "/cec-learn", {"csrf": csrf, "n": "2", "on": "1"})
try:
    until = int(open(LEARN).read())
except (OSError, ValueError):
    until = 0
expect("Learn: the player keeps the next button for it: %d %s" % (st, body),
       st == 200 and json.loads(body).get("ok") and time.time() + 15 < until < time.time() + 30)
st, _, body = req("POST", "/cec-learn", {"csrf": csrf, "n": "2", "on": "0"})
expect("Learn: and stops when it is done: %d" % st, st == 200 and not os.path.exists(LEARN))
st, _, body = req("POST", "/cec-learn", {"csrf": csrf, "n": "7", "on": "1"})
expect("Learn: not for an output without the TV remote: %d" % st, st == 400 and not os.path.exists(
    "/run/pindi-ctl/out7.learn"))
st, _, body = req("GET", "/remote/2")
expect("the remote page: a full-screen remote for output 2: %d" % st, st == 200 and 'data-key="01"' in body and
       'data-tv="vol-up"' in body and "remote.js" in body and "remote/2.webmanifest" in body)
expect("the output's card links to it", 'href="remote/2"' in req("GET", "/")[2])
st, h, _ = req("GET", "/remote/1")
expect("a screen that is off: said so: %d" % st, st == 200)
st, _, body = req("GET", "/remote/2/state")
expect("the remote's state: %d %s" % (st, body), st == 200 and json.loads(body).get("to") == "RACK (STICK)")
st, _, body = req("GET", "/remote/2.webmanifest")
expect("its manifest: full screen, straight to output 2", st == 200 and json.loads(body)["display"] == "fullscreen"
       and json.loads(body)["start_url"].endswith("/remote/2"))
for f in ("/remote.js", "/remote.css"):
    expect("served: " + f, req("GET", f)[0] == 200)
KEYS = "/run/pindi/out2.keys"  # stands in for the player's socket
try:
    os.remove(KEYS)
except FileNotFoundError:
    pass
keys = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
keys.bind(KEYS)
keys.settimeout(2)
try:
    got = []
    for down in ("1", "1", "0"):
        st, _, body = req("POST", "/remote/key", {"csrf": csrf, "n": "2", "code": "30", "down": down})
        got.append(keys.recv(64).decode() if st == 200 else "%d" % st)
    expect("a button, held (repeated) and let go: %s" % got, got == ["44:30", "44:30", "45"])
    st, _, body = req("POST", "/remote/key", {"csrf": csrf, "n": "2", "code": "40", "down": "1"})
    expect("power is not a remote button here: %d" % st, st == 400)
    st, _, body = req("POST", "/remote/key", {"csrf": csrf, "n": "9", "code": "01", "down": "1"})
    expect("an output that doesn't exist: %d" % st, st == 400)
    st, _, body = req("POST", "/remote/tv", {"csrf": csrf, "n": "2", "cmd": "vol-up"})
    expect("volume up goes to the TV: %d" % st, st == 200 and keys.recv(64) == b"tv:41")
    st, _, body = req("POST", "/remote/key", {"csrf": "wrong", "n": "2", "code": "01", "down": "1"})
    expect("not without the CSRF token: %d" % st, st != 200)
finally:
    keys.close()
    os.remove(KEYS)
st, _, body = req("POST", "/remote/key", {"csrf": csrf, "n": "2", "code": "01", "down": "1"})
expect("no player: said so: %d" % st, st == 503)
st, _, body = req("POST", "/remote/tv", {"csrf": csrf, "n": "2", "cmd": "power-off"})
expect("TV off: as Turn screen off: %d %s" % (st, body), st == 200 and json.loads(body).get("on") is False)
req("POST", "/remote/tv", {"csrf": csrf, "n": "2", "cmd": "power-on"})
st, h, _ = req("POST", "/output", {"csrf": "wrong", "n": "1"})
kind, text = flash(req("GET", "/")[2])
expect("a form without the right CSRF token does nothing: %d %s %s %s" % (st, h.get("location"), kind, text),
       st in (302, 303) and h.get("location", "").endswith("/login") and kind is None)

st, _, body = req("POST", "/api/v1/token", json.dumps({"user": "admin", "password": "Test-pass-1"}),
                  {"Content-Type": "application/json"})
expect("an API token for a sign-in: %d" % st, st == 200 and "token" in json.loads(body))
token = json.loads(body).get("token", "")
st, _, body = req("GET", "/api/v1/status", headers={"Authorization": "Bearer " + token})
expect("/api/v1/status with the token: %d" % st, st == 200 and "outputs" in json.loads(body))
auth = {"Authorization": "Bearer " + token, "Content-Type": "application/json"}

# Screens off and on through the API, and what the status says
st, _, body = req("POST", "/api/v1/display", json.dumps({"output": 2, "on": False}), auth)
expect("POST /api/v1/display turns a screen off: %d %s" % (st, body),
       st == 200 and json.loads(body) == {"ok": True, "outputs": [2], "on": False, "confirmed": True})
status = json.loads(req("GET", "/api/v1/status", headers=auth)[2])
expect("the status says which screen is off: %s" % [o["display"] for o in status["outputs"]],
       status["api_version"] >= 8 and [o["display"]["power"] for o in status["outputs"]] == ["on", "off"])
st, _, body = req("POST", "/api/v1/display", json.dumps({"output": 0, "on": True}), auth)
expect("POST /api/v1/display turns every screen on: %d %s" % (st, body),
       st == 200 and json.loads(body).get("outputs") == [1, 2] and json.loads(body).get("confirmed") is True)
for bad, code in (({"output": 1, "on": "no"}, 400), ({"output": 9, "on": True}, 404), ({"output": "x", "on": True}, 400)):
    st, _, body = req("POST", "/api/v1/display", json.dumps(bad), auth)
    expect("POST /api/v1/display refuses %s: %d %s" % (bad, st, body), st == code)
st, _, _ = req("POST", "/api/v1/display", json.dumps({"output": 0, "on": False}))
expect("POST /api/v1/display without the token: %d" % st, st == 401)

# The device settings as data, for the endpoint manager (several devices at once)
st, _, body = req("GET", "/api/v1/settings", headers=auth)
settings = json.loads(body) if st == 200 else {}
expect("/api/v1/settings: %d %s" % (st, body[:200]), st == 200 and "timezone" in settings and
       settings.get("splash_info") in (True, False))
st, _, body = req("POST", "/api/v1/settings", json.dumps({"reboot_at": "04:30", "splash_info": False}), auth)
got = json.loads(body).get("settings", {})
expect("POST /api/v1/settings changes what is given: %d %s" % (st, body[:300]),
       st == 200 and got.get("reboot_at") == "04:30" and got.get("splash_info") is False and
       got.get("name") == settings.get("name") and got.get("transport") == settings.get("transport"))
st, _, body = req("POST", "/api/v1/settings", json.dumps({"reboot_at": "25:00"}), auth)
expect("POST /api/v1/settings refuses a wrong value: %d %s" % (st, body), st == 400 and "04:30" in body)
st, _, body = req("POST", "/api/v1/settings", json.dumps({"colour": "red"}), auth)
expect("POST /api/v1/settings refuses an unknown setting: %d %s" % (st, body), st == 400 and "colour" in body)
st, _, body = req("GET", "/api/v1/settings")
expect("/api/v1/settings without the token: %d" % st, st == 401)

# A web session for the token's holder, and the pages under a proxy's path (the endpoint manager)
st, _, body = req("POST", "/api/v1/session", "{}", auth)
sess = json.loads(body).get("session", "") if st == 200 else ""
expect("/api/v1/session: %d %s" % (st, body[:100]), st == 200 and sess and json.loads(body).get("user"))
saved = dict(cookie)
cookie.clear()
cookie["pindi_session"] = sess
st, _, page = req("GET", "/", headers={"X-Forwarded-Prefix": "/d/abc123"})
expect("the API's session opens the pages, under the proxy's path: %d" % st,
       st == 200 and "<base href='/d/abc123/'>" in page and "All devices" in page and 'action="output"' in page)
st, _, page = req("GET", "/", headers={"X-Forwarded-Prefix": "/d/<x>"})
expect("a prefix that isn't a plain path is ignored", st == 200 and "<base href='/'>" in page)
cookie.clear()
cookie.update(saved)
st, _, body = req("POST", "/api/v1/session", "{}", {"Content-Type": "application/json"})
expect("/api/v1/session without the token: %d" % st, st == 401)

_, _, backup = req("GET", "/backup")
st, _, _ = req("POST", "/restore", {"csrf": csrf, "backup": backup})
kind, text = flash(req("GET", "/")[2])
expect("restoring the backup: %s %s" % (kind, text), kind == "ok")
st, _, _ = req("POST", "/reset", {"csrf": csrf})
expect("resetting the settings", flash(req("GET", "/")[2])[0] == "ok")
st, _, _ = req("POST", "/logout", {"csrf": csrf})
st, h, _ = req("GET", "/")
expect("signed out", st in (302, 303) and h.get("location", "").endswith("/login"))

print("web: %d forms sent; %d failure%s" % (len(sent), len(failures), "" if len(failures) == 1 else "s"))
sys.exit(1 if failures else 0)
