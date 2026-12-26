"""Remote control over HDMI-CEC: the TV remote's buttons, mapped per output."""
import ipaddress
import os
import re
import time

from .config import CTL_DIR, MEDIA_GROUP, RUN_DIR
from .outputs import outputs
from .streams import check_stream
from .util import log, read_kv, read_text, write_atomic


# The TV remote's buttons, mapped per output. Read by the player (group pindi-media), which notices a change by
# itself: saving the mappings restarts nothing. One line per mapping, tab separated (see cec_thread in the player).
CEC_REMOTE_FILE = "/etc/pindi/cec-remote.v1"


CEC_MAX_KEYS, CEC_MAX_CHANNELS = 128, 64


CEC_ACTIONS = [("next", "Next source"), ("previous", "Previous source"), ("source", "Show a source&hellip;"),
               ("home", "Saved source (home)"), ("blank", "Blank (black, sound off)"),
               ("splash", "Splash screen (sound off)")]


# HDMI-CEC "User Control" codes (CEC 1.4, table 27): what the TV sends for each button it passes on.
CEC_KEY_NAMES = {
    0x00: "Select / OK", 0x01: "Up", 0x02: "Down", 0x03: "Left", 0x04: "Right", 0x05: "Right-Up",
    0x06: "Right-Down", 0x07: "Left-Up", 0x08: "Left-Down", 0x09: "Root menu", 0x0A: "Setup menu",
    0x0B: "Contents menu", 0x0C: "Favorite menu", 0x0D: "Back / Exit", 0x10: "Media top menu",
    0x11: "Media context menu", 0x1D: "Number entry mode", 0x1E: "11", 0x1F: "12",
    **{0x20 + d: str(d) for d in range(10)},
    0x2A: "Dot", 0x2B: "Enter", 0x2C: "Clear", 0x2F: "Next favorite", 0x30: "Channel up", 0x31: "Channel down",
    0x32: "Previous channel", 0x33: "Sound select", 0x34: "Input select", 0x35: "Display information",
    0x36: "Help", 0x37: "Page up", 0x38: "Page down", 0x40: "Power", 0x41: "Volume up", 0x42: "Volume down",
    0x43: "Mute", 0x44: "Play", 0x45: "Stop", 0x46: "Pause", 0x47: "Record", 0x48: "Rewind",
    0x49: "Fast forward", 0x4A: "Eject", 0x4B: "Skip forward", 0x4C: "Skip back", 0x4D: "Stop record",
    0x4E: "Pause record", 0x50: "Angle", 0x51: "Subtitles", 0x52: "Video on demand", 0x53: "Guide (EPG)",
    0x54: "Timer", 0x55: "Initial configuration", 0x56: "Broadcast type", 0x57: "Sound presentation",
    0x60: "Play function", 0x61: "Pause-play function", 0x62: "Record function", 0x63: "Pause-record function",
    0x64: "Stop function", 0x65: "Mute function", 0x66: "Restore volume", 0x67: "Tune function",
    0x68: "Select media", 0x69: "Select A/V input", 0x6A: "Select audio input", 0x6B: "Power toggle",
    0x6C: "Power off", 0x6D: "Power on", 0x71: "Blue (F1)", 0x72: "Red (F2)", 0x73: "Green (F3)",
    0x74: "Yellow (F4)", 0x75: "F5", 0x76: "Data",
}


def cec_key_name(code):
    """'Up (0x01)'."""
    return "%s (0x%02x)" % (CEC_KEY_NAMES.get(code, "Button"), code)


def read_cec_remote(text=None):
    """{output: {"keys": [{"code", "action", "stream", "ip"}], "channels": [{"stream", "ip"}]}}"""
    out = {}
    for line in (read_text(CEC_REMOTE_FILE) if text is None else text).splitlines():
        f = line.split("\t")
        if line.startswith("#") or len(f) < 3 or not f[0].isdigit():
            continue
        o = out.setdefault(int(f[0]), {"keys": [], "channels": []})
        if f[1] == "key" and len(f) >= 4 and re.match(r"^[0-9a-fA-F]{1,2}$", f[2]) and f[3] in dict(CEC_ACTIONS):
            o["keys"].append({"code": int(f[2], 16), "action": f[3], "stream": f[4] if len(f) > 4 else "",
                              "ip": f[5] if len(f) > 5 else ""})
        elif f[1] == "channel" and f[2]:
            o["channels"].append({"stream": f[2], "ip": f[3] if len(f) > 3 else ""})
    return out


def cec_remote_text(remote):
    lines = ["# PiNDI remote control over HDMI-CEC: written by the web interface. Tab separated:",
             "# <output> key <code> <action> [<stream> <source IP>]  /  <output> channel <stream> <source IP>"]
    for n in sorted(remote):
        for k in remote[n]["keys"]:
            lines.append("\t".join([str(n), "key", "%02x" % k["code"], k["action"], k["stream"], k["ip"]]))
        for c in remote[n]["channels"]:
            lines.append("\t".join([str(n), "channel", c["stream"], c["ip"]]))
    return "\n".join(lines) + "\n"


def check_cec_remote(remote):
    """An error message for mappings (from the form or a backup), or None."""
    for n, o in remote.items():
        if len(o["keys"]) > CEC_MAX_KEYS or len(o["channels"]) > CEC_MAX_CHANNELS:
            return "Output %d: at most %d buttons and %d channels." % (n, CEC_MAX_KEYS, CEC_MAX_CHANNELS)
        seen = set()
        for k in o["keys"]:
            if k["code"] in seen:
                return "Output %d: %s is mapped twice." % (n, cec_key_name(k["code"]))
            seen.add(k["code"])
            if k["action"] == "source" and not k["stream"]:
                return "Output %d: %s shows a source: which one?" % (n, cec_key_name(k["code"]))
        for e in o["keys"] + o["channels"]:
            if e["stream"] and check_stream(e["stream"]):
                return "Output %d: %s: %s" % (n, e["stream"], check_stream(e["stream"]))
            if e["ip"]:
                try:
                    ipaddress.IPv4Address(e["ip"])
                except ValueError:
                    return "Output %d: %s is not an IPv4 address." % (n, e["ip"])
    return None


def write_cec_remote(remote):
    remote = {n: o for n, o in remote.items() if o["keys"] or o["channels"]}
    if not remote:
        try:
            os.remove(CEC_REMOTE_FILE)
        except OSError:
            pass
        return
    os.makedirs(os.path.dirname(CEC_REMOTE_FILE), exist_ok=True)
    write_atomic(CEC_REMOTE_FILE, cec_remote_text(remote), 0o640, MEDIA_GROUP)


def cec_status(n):
    """The player's remote-control state of output n: state, seq (buttons received), key (the last), hold."""
    st = read_kv("%s/out%d.cec" % (RUN_DIR, n))
    key = st.get("key", "")
    code = int(key, 16) if re.match(r"^[0-9a-f]{2}$", key) else None
    hold = {"blank": "blanked", "splash": "showing the splash screen"}.get(st.get("hold", ""), "")
    text = st.get("state", "")
    if text and code is not None:
        text += " · last button: " + cec_key_name(code)
    if text and hold:
        text += " · " + hold
    if text and st.get("forward"):
        text += " · buttons without a mapping control " + st["forward"]
    return {"state": st.get("state", ""), "seq": st.get("seq", ""), "key": key,
            "name": cec_key_name(code) if code is not None else "", "text": text or "starting"}


def act_cec_remote(form):
    """The remote's button mappings and channel list of one output (no restart: the player rereads them)."""
    try:
        n = int(form.get("n", ""))
    except ValueError:
        return ("err", "Unknown output.")
    if n not in [o["n"] for o in outputs()]:
        return ("err", "Unknown output.")
    keys = []
    rows = sorted(int(m.group(1)) for m in (re.match(r"^key_(\d{1,4})$", k) for k in form) if m)
    for i in rows:
        code, action = form.get("key_%d" % i, "").strip().lower(), form.get("action_%d" % i, "")
        if not code:
            continue  # a row added but no button learned
        if not re.match(r"^[0-9a-f]{2}$", code) or action not in dict(CEC_ACTIONS):
            return ("err", "Invalid button mapping.")
        keys.append({"code": int(code, 16), "action": action,
                     "stream": form.get("stream_%d" % i, "").strip() if action == "source" else "",
                     "ip": form.get("ip_%d" % i, "").strip() if action == "source" else ""})
    channels = []
    for line in form.get("channels", "").splitlines():
        line = line.strip()
        if not line:
            continue
        stream, sep, ip = line.rpartition(" @ ")
        if not sep or not re.match(r"^\d+\.\d+\.\d+\.\d+$", ip.strip()):
            stream, ip = line, ""
        channels.append({"stream": stream.strip(), "ip": ip.strip()})
    remote = read_cec_remote()
    remote[n] = {"keys": keys, "channels": channels}
    err = check_cec_remote({n: remote[n]})
    if err:
        return ("err", err)
    write_cec_remote(remote)
    log("output %d: remote control: %d button%s mapped, %d channel%s" % (
        n, len(keys), "" if len(keys) == 1 else "s", len(channels), "" if len(channels) == 1 else "s"))
    return ("ok", "Output %d: remote buttons saved (%d mapped)." % (n, len(keys)))


CEC_LEARN_S = 25  # a little longer than Learn waits in the page (20 s): it is ended by the page, or by itself


def act_cec_learn(form):
    """Learn starts or ends waiting for a button on output n: meanwhile the player keeps the button for it (reports
    it, but doesn't act on it or pass it to the source). JSON, for the page's fetch."""
    try:
        n = int(form.get("n", ""))
    except ValueError:
        n = 0
    if not any(o["n"] == n and o["cec_remote"] and o["enabled"] for o in outputs()):
        return {"json": {"error": "this output doesn't use the TV remote"}, "code": 400}
    path = "%s/out%d.learn" % (CTL_DIR, n)
    if form.get("on") == "1":
        write_atomic(path, "%d\n" % (time.time() + CEC_LEARN_S))
    else:
        try:
            os.remove(path)
        except FileNotFoundError:
            pass
    return {"json": {"ok": True}, "code": 200}
