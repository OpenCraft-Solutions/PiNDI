"""Wi-Fi: off by default (switched off in config.txt for a faster boot); on, one network with DHCP."""
import hashlib
import os
import re
import shutil
import threading
import time

from .boot_config import boot_config_text, write_boot_config
from .config import CONFIG_TXT
from .guard_store import guard_lock, read_card
from .timezone import current_timezone
from .util import IS_PI
from .util import esc, read_text, run


WIFI_IFACE = "wlan0"


WIFI_CONF = "/etc/wpa_supplicant/wpa_supplicant-%s.conf" % WIFI_IFACE


WIFI_NETWORK_FILE = "/etc/systemd/network/25-pindi-wifi.network"


WIFI_UNIT = "wpa_supplicant@%s.service" % WIFI_IFACE


# wpa_supplicant starts when the interface appears, so a Pi without Wi-Fi never waits for it at boot.
# install.sh checks this link too, to keep the Wi-Fi hardware switched on in config.txt.
WIFI_WANTS = "/etc/systemd/system/sys-subsystem-net-devices-%s.device.wants/%s" % (WIFI_IFACE, WIFI_UNIT)


WIFI_DROPIN = "/etc/systemd/system/%s.d/pindi.conf" % WIFI_UNIT


_scan = {"t": 0, "ssids": []}


def wifi_enabled():
    return os.path.islink(WIFI_WANTS)


def wifi_present():
    return os.path.exists("/sys/class/net/" + WIFI_IFACE)


def countries():
    """[(code, name)] from tzdata."""
    out = []
    for line in read_text("/usr/share/zoneinfo/iso3166.tab").splitlines():
        code, _, name = line.partition("\t")
        if len(code) == 2 and not line.startswith("#"):
            out.append((code, name))
    return sorted(out, key=lambda c: c[1])


def timezone_country():
    """Country of the configured time zone: a good guess for the Wi-Fi regulatory domain."""
    tz = current_timezone()
    for line in read_text("/usr/share/zoneinfo/zone.tab").splitlines():
        parts = line.split("\t")
        if len(parts) >= 3 and parts[2] == tz:
            return parts[0]
    return ""


def read_wifi_config():
    cfg = {"ssid": "", "psk": "", "country": ""}
    for line in read_text(WIFI_CONF).splitlines():
        key, _, val = line.strip().partition("=")
        if key == "country":
            cfg["country"] = val
        elif key == "ssid":
            try:
                cfg["ssid"] = bytes.fromhex(val).decode("utf-8", "replace")
            except ValueError:
                cfg["ssid"] = val.strip('"')
        elif key == "psk":
            cfg["psk"] = val
    return cfg


def wifi_psk(ssid, passphrase):
    """The 256-bit WPA key (what wpa_passphrase computes), so the passphrase itself is not stored."""
    if re.match(r"^[0-9a-fA-F]{64}$", passphrase):
        return passphrase.lower()
    return hashlib.pbkdf2_hmac("sha1", passphrase.encode(), ssid.encode(), 4096, 32).hex()


def render_wifi_config(ssid, psk, country):
    text = ("# Written by the PiNDI web interface.\nctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\n"
            "update_config=0\ncountry=%s\n\nnetwork={\n\tssid=%s\n\tscan_ssid=1\n" % (country, ssid.encode().hex()))
    if psk:
        return text + "\tkey_mgmt=WPA-PSK\n\tpsk=%s\n}\n" % psk
    return text + "\tkey_mgmt=NONE\n}\n"


def set_wifi_overlay(on):
    """Comment the disable-wifi overlays in config.txt in or out; takes effect at the next boot. (A PC: nothing,
    its Wi-Fi is not switched off there.)"""
    if not IS_PI:
        return False
    with guard_lock():
        text = boot_config_text()
        new = re.sub(r"^#?(dtoverlay=disable-wifi(-pi5)?)$", ("#" if on else "") + r"\1", text, flags=re.M)
        # Also when only its copy lacks the change (an earlier attempt whose copy failed to save). Bytes: the
        # file may not even be text.
        if new != text or new.encode("utf-8") != (read_card(CONFIG_TXT) or b""):
            write_boot_config(new)
    return new != text


def iw_text(s):
    """iw prints the non-ASCII bytes of a network name as \\xNN."""
    return re.sub(rb"\\x([0-9a-fA-F]{2})", lambda m: bytes([int(m.group(1), 16)]), s.encode()).decode(
        "utf-8", "replace")


def wifi_status():
    """{"ssid", "signal", "address"} of the live connection, or None when not connected."""
    if not wifi_present():
        return None
    link = run("iw", "dev", WIFI_IFACE, "link").stdout if shutil.which("iw") else ""
    ssid = re.search(r"^\s*SSID: (.*)$", link, re.M)
    if not ssid:
        return None
    signal = re.search(r"signal: (-?\d+) dBm", link)
    m = re.search(r"inet (\S+)/", run("ip", "-4", "-o", "addr", "show", "dev", WIFI_IFACE).stdout)
    return {"ssid": iw_text(ssid.group(1)), "signal": int(signal.group(1)) if signal else None,
            "address": m.group(1) if m else ""}


def wifi_needs_reboot():
    """Switched on since the last boot, and the hardware is still off."""
    if not wifi_enabled() or wifi_present():
        return False
    try:
        boot = time.time() - float(read_text("/proc/uptime").split()[0])
        return os.lstat(WIFI_WANTS).st_mtime >= boot
    except (OSError, ValueError, IndexError):
        return True


def wifi_state_text():
    if not wifi_enabled():
        return "Off"
    if wifi_needs_reboot():
        return '<span class="warn">Switches on at the next reboot</span>'
    if not wifi_present():
        return '<span class="warn">No Wi-Fi hardware found on this device</span>'
    st = wifi_status()
    if not st:
        return '<span class="warn">Not connected</span>'
    text = "Connected to %s" % esc(st["ssid"])
    if st["signal"] is not None:
        quality = "good" if st["signal"] >= -60 else "fair" if st["signal"] >= -70 else "weak"
        text += " &middot; signal %d dBm (%s)" % (st["signal"], quality)
    return text + " &middot; IP %s" % esc(st["address"] or "waiting for DHCP")


def wifi_scan():
    """Network names nearby, from the last scan (only while the Wi-Fi hardware is on). A scan takes a few
    seconds, so it runs in the background and the page shows the previous one."""
    if wifi_present() and shutil.which("iw") and time.time() - _scan["t"] > 60:
        _scan["t"] = time.time()
        threading.Thread(target=_wifi_scan, daemon=True).start()
    return _scan["ssids"]


def _wifi_scan():
    run("ip", "link", "set", WIFI_IFACE, "up")
    out = run("iw", "dev", WIFI_IFACE, "scan").stdout or run("iw", "dev", WIFI_IFACE, "scan", "dump").stdout
    found = {}
    for block in re.split(r"(?m)^BSS ", out)[1:]:
        ssid = re.search(r"^\s*SSID: (.+)$", block, re.M)
        signal = re.search(r"signal: (-?[\d.]+) dBm", block)
        if ssid and "\\x00" not in ssid.group(1):  # hidden networks
            name, level = iw_text(ssid.group(1)), float(signal.group(1)) if signal else -100
            found[name] = max(level, found.get(name, -100))
    _scan["ssids"] = sorted(found, key=lambda s: -found[s])


def apply_wifi(on):
    if on:
        run("rfkill", "unblock", "wifi")
        run("systemctl", "daemon-reload")
        run("systemctl", "restart", WIFI_UNIT)
        run("networkctl", "reload")
        run("networkctl", "reconfigure", WIFI_IFACE)
    else:
        run("systemctl", "stop", WIFI_UNIT)
        run("ip", "link", "set", WIFI_IFACE, "down")
