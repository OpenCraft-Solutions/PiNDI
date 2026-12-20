"""The log page and the diagnostics download (the journal)."""
import html
import json
import os
import re
import time

from .config import ENV_FILE, NDI_CONFIG, NETWORK_FILE, RUN_DIR
from .health import duration, health, throttled, version
from .hostname import device_name
from .pages import page
from .recording import recording
from .traffic import TRAFFIC
from .util import esc, MODEL, read_text, run, SERIAL
from .wifi import wifi_state_text


LOG_UNITS = ("pindi", "pindi-sender", "pindi-web", "pindi-webd", "pindi-netlog", "pindi-recorder", "pindi-guard",
             "pindi-update", "pindi-os-update", "systemd-networkd")


LOG_MAX_LINES = 20000


def journal(lines, boot="0", kernel=False, mono=False, only_kernel=False):
    """PiNDI's log of one boot (0 = this one, -1 the one before, or a boot ID): its services' own lines, systemd's
    about them (started, failed...), the USB drive script and the wired network; with kernel, the kernel's too (links,
    USB devices, under-voltage). The journal is kept on the card, so earlier boots are there after a power cut.
    Matches of one field are ORed, groups (+) too: -u and -k together would be ANDed."""
    units = ["%s.service" % u for u in LOG_UNITS]
    if only_kernel:
        matches = ["_TRANSPORT=kernel"]
    else:
        matches = (["_SYSTEMD_UNIT=" + u for u in units] + ["+"] + ["UNIT=" + u for u in units] +
                   ["+", "SYSLOG_IDENTIFIER=pindi-usb"] + (["+", "_TRANSPORT=kernel"] if kernel else []))
    cmd = ["journalctl", "--no-pager", "-q", "-o", "short-monotonic" if mono else "short-iso", "-b", str(boot),
           "-n", str(lines or LOG_MAX_LINES)]
    return run(*cmd, *matches).stdout


def boots(limit=10):
    """The boots in the journal, newest first: {"id", "index", "first", "last"} (times in seconds since 1970)."""
    try:
        data = json.loads(run("journalctl", "--list-boots", "--no-pager", "-q", "-o", "json").stdout or "[]")
    except ValueError:
        data = []
    out = [{"id": b.get("boot_id", ""), "index": int(b.get("index", 0)), "first": b.get("first_entry", 0) / 1e6,
            "last": b.get("last_entry", 0) / 1e6} for b in data if re.match(r"^[0-9a-f]{32}$", b.get("boot_id", ""))]
    return sorted(out, key=lambda b: -b["index"])[:limit]


_CLEAN_END = ("Journal stopped", "Shutting down.", "shutdown.target", "reboot.target", "poweroff.target",
              "System Power Off", "System Reboot")


def boot_end(boot_id):
    """How a boot ended, from its last log lines: (clean shutdown?, uptime at its last entry in s, last line)."""
    lines = run("journalctl", "--no-pager", "-q", "-o", "json", "-b", boot_id, "-n", "80").stdout.splitlines()
    clean, mono, last = False, 0, ""
    for line in lines:
        try:
            e = json.loads(line)
        except ValueError:
            continue
        msg = e.get("MESSAGE", "")
        msg = msg if isinstance(msg, str) else ""
        # The system's own shutdown only: a user's systemd (an SSH session ending) also reaches shutdown.target.
        system = e.get("_PID") == "1" or e.get("SYSLOG_IDENTIFIER") == "systemd-journald"
        clean |= system and any(m in msg for m in _CLEAN_END)
        mono = max(mono, int(e.get("__MONOTONIC_TIMESTAMP", 0) or 0) / 1e6)
        last = "%s: %s" % (e.get("SYSLOG_IDENTIFIER", "?"), msg)
    return clean, mono, last


def boot_label(b):
    when = time.strftime("%Y-%m-%d %H:%M", time.localtime(b["first"]))
    span = duration(max(0, b["last"] - b["first"]))
    if b["index"] == 0:
        return "This boot (since %s, %s)" % (when, span)
    return "%s: %s, %s" % ("Previous boot" if b["index"] == -1 else "%d boots ago" % -b["index"], when, span)


def boot_end_text(b):
    """(how the boot ended, as words; False if it didn't end cleanly)."""
    if b["index"] == 0:
        return "still running", True
    clean, mono, _last = boot_end(b["id"])
    return ("shut down or restarted after %s" % duration(mono) if clean else
            "power lost (or the device hung) after %s: no shutdown in the log; its last entry is at %s" %
            (duration(mono), time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(b["last"])))), clean


def diagnostics_text(wifi):
    out = ["PiNDI diagnostics", "=" * 60]
    hl, hw = health()
    out += ["Created: %s" % time.strftime("%Y-%m-%d %H:%M:%S %z"), "Version: %s" % version(),
            "Model: %s" % MODEL, "Serial: %s" % SERIAL, "Device name: %s" % device_name(),
            "Kernel: %s" % " ".join(os.uname()), "NDI: %s" % (read_text(RUN_DIR + "/ndi").replace("\n", " ")),
            "Health: %s" % hl, "Power/cooling: %s" % hw, "Throttled: 0x%x" % throttled(),
            "Network traffic: %s" % TRAFFIC.text(), ""]
    # Diagnostics get sent to others: no NDI licence (vendor ID) in them. The API token and passwords are
    # never in these files.
    ndi_cfg = re.sub(r'("id"\s*:\s*")[^"]*"', r'\1(removed)"', read_text(NDI_CONFIG))
    out += ["---- NDI config", ndi_cfg.rstrip() or "(empty)", ""]
    for title, path in (("Settings (%s)" % ENV_FILE, ENV_FILE),
                        ("Network", NETWORK_FILE), ("Outputs", RUN_DIR + "/outputs"),
                        ("Visible NDI sources", RUN_DIR + "/sources")):
        out += ["---- " + title, read_text(path).rstrip() or "(empty)", ""]
    try:
        for name in sorted(os.listdir(RUN_DIR)):
            if name.endswith((".status", ".latency", ".modes", ".rec")):
                out += ["---- " + name, read_text(os.path.join(RUN_DIR, name)).rstrip(), ""]
    except OSError:
        pass
    out += ["---- Wi-Fi", "%s; network %s, country %s, %s" % (
        re.sub(r"<[^>]+>", "", html.unescape(wifi_state_text())), wifi["ssid"] or "-", wifi["country"] or "-",
        "password set" if wifi["psk"] else "no password"), ""]
    rec = recording()
    out += ["---- Recording", "%s; drive: %s" % (rec["state"], rec["drive_text"])] + [
        "%s: %s" % (i["name"], i["state"]) for i in rec["inputs"]] + [""]
    bs = boots(5)
    out += ["---- boots (newest first; the clock may be wrong without network time)"] + [
        "%s - %s" % (boot_label(b), boot_end_text(b)[0]) for b in bs] + [""]
    out += ["---- ip addr", run("ip", "addr").stdout, "---- ip neigh", run("ip", "neigh").stdout, "---- services",
            run("systemctl", "status", "--no-pager", "-n", "0", "pindi", "pindi-sender", "pindi-web", "pindi-netlog",
                "pindi-recorder").stdout,
            "---- log, this boot (last 2000 lines)", journal(2000), "---- kernel, this boot (last 300 lines)",
            journal(300, only_kernel=True)]
    prev = [b for b in bs if b["index"] == -1]
    if prev:
        out += ["---- log, previous boot (last 2000 lines)", journal(2000, boot=prev[0]["id"]),
                "---- kernel, previous boot (last 300 lines)", journal(300, boot=prev[0]["id"], only_kernel=True)]
    # SRT addresses in the settings (and in log lines of older versions) may hold their passphrase.
    return re.sub(r"(passphrase=)[^&\s\"']*", r"\1(removed)", "\n".join(out), flags=re.I)


LOG_LINES = [("400", "Last 400 lines"), ("2000", "Last 2000 lines"), ("all", "Everything (up to %d lines)" %
                                                                         LOG_MAX_LINES)]


def logs_page(session, query):
    q = {k: v[-1] for k, v in query.items() if v}
    bs = boots()
    sel = next((b for b in bs if b["id"] == q.get("boot")), bs[0] if bs else None)
    lines = q.get("lines") if q.get("lines") in dict(LOG_LINES) else "400"
    kernel, mono = q.get("kernel") == "1", q.get("mono") == "1"
    text = journal(0 if lines == "all" else int(lines), boot=sel["id"] if sel else "0", kernel=kernel, mono=mono)
    info = ""
    if sel:
        ended, clean = boot_end_text(sel)
        info = ('<dl><dt>Boot</dt><dd>%s</dd><dt>Ended</dt><dd%s>%s</dd></dl>' % (
            esc(boot_label(sel)), "" if clean else ' class="warn"', esc(ended)))
    body = (
        '<section class="card"><nav class="top"><a href="/">&larr; Back</a><a href="/diagnostics">Download '
        'diagnostics</a></nav><h2>Log</h2>'
        '<form method="get" action="/logs"><div class="row"><div><label>Boot</label><select name="boot">%s</select>'
        '</div><div><label>Show</label><select name="lines">%s</select></div></div>'
        '<label class="check"><input type="checkbox" name="kernel" value="1"%s> Kernel messages too <span '
        'class="hint">(network links, USB devices, power)</span></label>'
        '<label class="check"><input type="checkbox" name="mono" value="1"%s> Times since the boot <span '
        'class="hint">(instead of the clock)</span></label><button>Show</button></form>%s'
        '<p class="hint">The log is kept on the memory card, so earlier boots are here after a power cut (at most '
        'the last 10 s before it are lost). Without network time the clock starts where it stopped, so after a power '
        'cut the times can be behind: the times since the boot are always right. The network log '
        '(<code>pindi-netlog</code>) has the links, addresses, other devices heard and address conflicts.</p>'
        '<pre class="log">%s</pre></section>' % (
            "".join('<option value="%s"%s>%s</option>' % (b["id"], " selected" if b is sel else "",
                                                          esc(boot_label(b))) for b in bs),
            "".join('<option value="%s"%s>%s</option>' % (v, " selected" if v == lines else "", t)
                    for v, t in LOG_LINES),
            " checked" if kernel else "", " checked" if mono else "", info, esc(text) or "(no entries)"))
    return page("Log", body, session["user"], session["csrf"])
