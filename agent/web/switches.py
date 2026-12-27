"""Live switches for the player (in /run/pindi-ctl): output changes, Identify, screens on and off."""
import os
import time

from .config import CTL_DIR, RUN_DIR
from .hostname import device_name
from .network import live_network
from .outputs import outputs
from .util import log, read_text, SERIAL, write_atomic


def write_switch(n, stream, source_ip, backup):
    """Tell the running player to switch output n to another stream (see switch_poll in the player)."""
    write_atomic("%s/out%d.source" % (CTL_DIR, n),
                 "stream=%s\nsource_ip=%s\nbackup=%s\n" % (stream, source_ip, backup))


def act_identify(form):
    """Big "Output n / device name / IP" on that screen (0 = all) for 15 s."""
    try:
        n = int(form.get("n", "0"))
    except ValueError:
        n = 0
    outs = {o["n"]: o for o in outputs()}
    if n and n not in outs:
        return ("err", "Unknown output.")
    lines = ["Output %d" % n if n else device_name(), device_name() if n else "",
             "IP %s" % (live_network()["address"] or "-"),
             "%s · serial %s" % (outs[n]["connector"], SERIAL) if n else "Serial %s" % SERIAL]
    text = "\n".join(l for l in lines if l)
    write_atomic(CTL_DIR + "/identify", "%d\n%s\n" % (n, text))
    off = [m for m in ([n] if n else sorted(outs)) if outs[m]["power"] == "off"]
    return ("ok", "%s shows its name for 15 seconds.%s" % (
        "Output %d" % n if n else "Every output",
        " Turned off, so not shown: output %s." % ", ".join(map(str, off)) if off else ""))


def published_power():
    """{output: "on" or "off"} as the player last reported (the fifth column of its outputs file)."""
    out = {}
    for line in read_text(RUN_DIR + "/outputs").splitlines():
        parts = line.split("\t")
        if parts[0].isdigit():
            out[int(parts[0])] = "off" if len(parts) > 4 and parts[4] == "off" else "on"
    return out


def set_power(n, on, who):
    """Turn output n's screen (0 = every output) on or off: (code, result). Off sends the TV HDMI-CEC Standby and
    turns the signal off until turned on again; on brings both back and switches the TV to this device. The
    request lasts until the next boot (a player restart keeps it). Waits up to 2 s for the player to confirm, so
    the page shown next has the new state."""
    known = sorted(published_power())
    if n and n not in known:
        return 404, {"error": "unknown output"}
    targets = [n] if n else known
    for t in targets:
        path = "%s/out%d.power" % (CTL_DIR, t)
        if on:
            try:
                os.remove(path)
            except FileNotFoundError:
                pass
        else:
            write_atomic(path, "off\n")
    want = "on" if on else "off"
    done = False
    for _ in range(20):
        now = published_power()
        if all(now.get(t) == want for t in targets):
            done = True
            break
        time.sleep(0.1)
    log("%s: %s turned %s" % (who, "output %d" % n if n else "every screen", want))
    return 200, {"ok": True, "outputs": targets, "on": on, "confirmed": done}


def act_display(form):
    """The web page's Turn on / Turn off buttons (n: the output, 0 = all; on: 1 or 0)."""
    try:
        n = int(form.get("n", "0"))
    except ValueError:
        return ("err", "Unknown output.")
    if form.get("on") not in ("0", "1"):
        return ("err", "Turn the screen on or off?")
    on = form.get("on") == "1"
    code, result = set_power(n, on, "web")
    if code != 200:
        return ("err", "Unknown output.")
    what = "Output %d" % n if n else "Every screen"
    if not result["confirmed"]:
        return ("warn", "%s is turning %s (the player hasn't confirmed yet)." % (what, "on" if on else "off"))
    return ("ok", "%s turned %s." % (what, "on" if on else "off"))
