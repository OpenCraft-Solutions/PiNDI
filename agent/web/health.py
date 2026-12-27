"""Device health: throttling, temperature, load, memory, uptime, NDI SDK and PiNDI versions."""
import os
import re
import time

from .config import RUN_DIR, VERSION_FILE
from .traffic import TRAFFIC
from .util import IS_PI, read_kv, read_text, run


def ndi_info():
    """What the player found out about the installed NDI SDK (/run/pindi/ndi)."""
    info = read_kv(RUN_DIR + "/ndi")
    version = info.get("version", "").split()  # "NDI SDK LINUX 13:10:53 Apr 13 2026 6.3.2.0"
    return {"version": version[-1] if version else "", "hx_receive": info.get("hx_receive") == "1"}


def version():
    return read_text(VERSION_FILE).strip() or "unknown"


THROTTLE_BITS = [(0, "under-voltage"), (1, "CPU frequency capped"), (2, "throttled"), (3, "soft temperature limit")]


_throttle_cache = {"t": 0, "v": 0}


def throttled():
    """vcgencmd get_throttled bits (Pi firmware). Cached: it is a subprocess."""
    if time.time() - _throttle_cache["t"] > 10:
        m = re.search(r"0x([0-9a-fA-F]+)", run("vcgencmd", "get_throttled").stdout if os.path.exists(
            "/usr/bin/vcgencmd") else "")
        _throttle_cache["v"] = int(m.group(1), 16) if m else 0
        _throttle_cache["t"] = time.time()
    return _throttle_cache["v"]


CPU_HWMON = ("coretemp", "k10temp", "zenpower")


def cpu_temp():
    """The CPU temperature in degrees C, or None. A Pi: thermal zone 0. A PC: the hottest sensor of the CPU's hwmon
    driver (Intel coretemp, AMD k10temp or zenpower), as its zone 0 is often something else (ACPI, Wi-Fi), or
    missing; zone 0 only without such a driver."""
    base = "/sys/class/hwmon"
    for h in sorted(os.listdir(base)) if not IS_PI and os.path.isdir(base) else []:
        if read_text(os.path.join(base, h, "name")).strip() in CPU_HWMON:
            vals = [read_text(os.path.join(base, h, f)).strip() for f in os.listdir(os.path.join(base, h))
                    if re.fullmatch(r"temp\d+_input", f)]
            vals = [int(v) for v in vals if v.isdigit()]
            if vals:
                return round(max(vals) / 1000, 1)
    temp = read_text("/sys/class/thermal/thermal_zone0/temp").strip()
    return round(int(temp) / 1000, 1) if temp.isdigit() else None


def metrics():
    """The numbers behind health() and the network traffic, for the API (the endpoint manager graphs them).
    None where unknown."""
    mem = {}
    for line in read_text("/proc/meminfo").splitlines():
        k, _, v = line.partition(":")
        mem[k] = int(v.split()[0]) if v.split() else 0
    st = os.statvfs("/")
    return {"cpu_temp": cpu_temp(),
            "load": round(os.getloadavg()[0], 2), "cores": os.cpu_count() or 1,
            "memory_pct": round(100 - 100.0 * mem.get("MemAvailable", 0) / mem["MemTotal"], 1)
            if mem.get("MemTotal") else None,
            "storage_pct": round(100 - 100.0 * st.f_bavail / st.f_blocks, 1),
            "uptime": int(float((read_text("/proc/uptime").split() or ["0"])[0])), "throttled": throttled(),
            "rx_bps": None if TRAFFIC.rx is None else int(TRAFFIC.rx),
            "tx_bps": None if TRAFFIC.tx is None else int(TRAFFIC.tx), "link_mbps": TRAFFIC.link()}


def health():
    """(summary, power/thermal warning) for the Device card."""
    m = metrics()
    parts = []
    if m["cpu_temp"] is not None:
        parts.append("CPU %.0f °C" % m["cpu_temp"])
    parts.append("load %.1f (%d cores)" % (m["load"], m["cores"]))
    if m["memory_pct"] is not None:
        parts.append("memory %.0f%% used" % m["memory_pct"])
    parts.append("storage %.0f%% used" % m["storage_pct"])
    parts.append("up %s" % duration(m["uptime"]))
    t = m["throttled"]
    now = [name for bit, name in THROTTLE_BITS if t & (1 << bit)]
    past = [name for bit, name in THROTTLE_BITS if t & (1 << (bit + 16)) and not t & (1 << bit)]
    warn = ""
    if now:
        warn = "Now: %s." % ", ".join(now)
    if past:
        warn += (" " if warn else "") + "Since boot: %s." % ", ".join(past)
    if t & 0x10001:
        warn += " Use a proper 5 V power supply (Pi 3: 2.5 A, Pi 4: 3 A, Pi 5: 5 A) and a short cable."
    elif t & 0xE000E:
        warn += " Improve cooling (heatsink/fan, ventilated case)."
    return " · ".join(parts), warn.strip() or "OK"


def duration(sec):
    sec = int(sec)
    d, h, m = sec // 86400, sec // 3600 % 24, sec // 60 % 60
    return ("%d d %d h" % (d, h)) if d else ("%d h %d min" % (h, m)) if h else "%d min" % m
