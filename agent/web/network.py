"""The wired network: live addresses, the systemd-networkd file, and changes that roll back unless
confirmed."""
import ipaddress
import os
import re
import threading
import time

from .config import NETWORK_FILE, ROLLBACK_SECONDS
from .util import IS_PI, later, log, read_text, run, write_atomic


def network_managed():
    """The wired network is PiNDI's (systemd-networkd's file, set here). A PC where the installer left the network
    as it was (netplan, NetworkManager, static ifupdown or Wi-Fi) has no such file: its settings are the OS's."""
    return IS_PI or os.path.exists(NETWORK_FILE)


def ether_interfaces():
    out = []
    for name in sorted(os.listdir("/sys/class/net")):
        base = "/sys/class/net/" + name
        if name != "lo" and read_text(base + "/type").strip() == "1" and not os.path.exists(base + "/wireless"):
            out.append(name)
    return out


def wifi_interfaces():
    return sorted(n for n in os.listdir("/sys/class/net") if os.path.exists("/sys/class/net/%s/wireless" % n))


def live_network(wifi=True):
    """What the device is actually using right now: the wired address, else (wifi) the Wi-Fi one."""
    info = {"iface": "", "address": "", "prefix": "", "gateway": "", "dns": []}
    found = {}
    for line in run("ip", "-4", "-o", "addr", "show", "scope", "global").stdout.splitlines():
        parts = line.split()
        if len(parts) >= 4:
            found.setdefault(parts[1], parts[3])
    for name in ether_interfaces() + (wifi_interfaces() if wifi else []):
        if name in found:
            info["iface"] = name
            info["address"], _, info["prefix"] = found[name].partition("/")
            break
    m = re.search(r"default via (\S+)", run("ip", "-4", "route", "show", "default", "dev", info["iface"]).stdout
                  if info["iface"] else "")
    if m:
        info["gateway"] = m.group(1)
    for line in read_text("/run/systemd/resolve/resolv.conf").splitlines():
        if line.startswith("nameserver "):
            info["dns"].append(line.split()[1])
    return info


def read_network_config():
    cfg = {"dhcp": True, "address": "", "prefix": "", "gateway": "", "dns": [], "ntp": []}
    for line in read_text(NETWORK_FILE).splitlines():
        key, _, val = line.strip().partition("=")
        if key == "Address":
            cfg["dhcp"] = False
            cfg["address"], _, cfg["prefix"] = val.partition("/")
        elif key == "Gateway":
            cfg["gateway"] = val
        elif key == "DNS":
            cfg["dns"] += val.split()
        elif key == "NTP":
            cfg["ntp"] += val.split()
    return cfg


def render_network_config(dhcp, iface=None, gateway="", dns=(), ntp=()):
    text = "# Written by the PiNDI web interface.\n[Match]\nType=ether\n\n[Network]\n"
    for server in ntp:
        text += "NTP=%s\n" % server
    if dhcp:
        return text + "DHCP=yes\n\n[DHCPv4]\nClientIdentifier=mac\n"
    text += "Address=%s\n" % iface.with_prefixlen
    if gateway:
        text += "Gateway=%s\n" % gateway
    for d in dns:
        text += "DNS=%s\n" % d
    return text


def apply_network():
    run("networkctl", "reload")
    for name in ether_interfaces():
        run("networkctl", "reconfigure", name)


class NetworkChange:
    """A network change that reverts itself unless confirmed in time."""

    def __init__(self):
        self.lock = threading.Lock()
        self.old_text = None
        self.deadline = 0
        self.timer = None
        self.target = ""

    def pending(self):
        with self.lock:
            return self.old_text is not None

    def seconds_left(self):
        return max(0, int(self.deadline - time.time()))

    def apply(self, new_text, target):
        with self.lock:
            if self.old_text is None:
                self.old_text = read_text(NETWORK_FILE)
            if self.timer:
                self.timer.cancel()
            self.target = target
            write_atomic(NETWORK_FILE, new_text)
            self.deadline = time.time() + ROLLBACK_SECONDS
            self.timer = later(ROLLBACK_SECONDS, self.revert)
        log("network: new settings written, applying (%s)" % target)
        later(1.5, apply_network)

    def confirm(self):
        with self.lock:
            if self.timer:
                self.timer.cancel()
            self.old_text = None
            self.timer = None
        log("network: settings confirmed")

    def revert(self):
        with self.lock:
            if self.old_text is None:
                return
            write_atomic(NETWORK_FILE, self.old_text)
            self.old_text = None
            self.timer = None
        log("network: not confirmed in time, reverting")
        apply_network()


NET = NetworkChange()


def act_network(form):
    if not network_managed():
        return ("err", "This PC's network is set up in its operating system: change it there.")
    ntp = [s for s in re.split(r"[\s,;]+", form.get("ntp", "").strip()) if s]
    for s in ntp:
        if not re.match(r"^[A-Za-z0-9]([A-Za-z0-9.-]{0,252})$", s):
            return ("err", "NTP server %s is not a valid host name or IP address." % s)
    if form.get("mode") == "dhcp":
        text = render_network_config(True, ntp=ntp)
        target = "DHCP"
    else:
        try:
            iface = ipaddress.IPv4Interface("%s/%s" % (form.get("address", "").strip(),
                                                       form.get("netmask", "").strip() or "24"))
        except ValueError:
            return ("err", "Enter a valid IP address and subnet mask (e.g. 255.255.255.0 or 24).")
        if iface.network.prefixlen < 31 and iface.ip in (iface.network.network_address,
                                                         iface.network.broadcast_address):
            return ("err", "%s is not a usable host address in that subnet." % iface.ip)
        gateway = form.get("gateway", "").strip()
        if gateway:
            try:
                gw = ipaddress.IPv4Address(gateway)
            except ValueError:
                return ("err", "Gateway must be an IPv4 address.")
            if gw not in iface.network:
                return ("err", "Gateway %s is not inside %s." % (gw, iface.network))
            gateway = str(gw)
        dns = []
        for d in re.split(r"[\s,;]+", form.get("dns", "").strip()):
            if not d:
                continue
            try:
                dns.append(str(ipaddress.IPv4Address(d)))
            except ValueError:
                return ("err", "DNS server %s is not an IPv4 address." % d)
        text = render_network_config(False, iface, gateway, dns, ntp)
        target = str(iface.ip)
    if text == read_text(NETWORK_FILE) and not NET.pending():
        return ("ok", "Network settings unchanged.")
    NET.apply(text, target)
    where = ("http://%s/" % target) if target != "DHCP" else "the address shown on the splash screen"
    return ("warn", "Applying new network settings. Open %s within %d seconds, sign in and press Keep." %
            (where, ROLLBACK_SECONDS))
