"""The network log (pindi-netlog.service, --netlog): links, addresses and neighbours as this device saw
them, in the journal."""
import ipaddress
import json
import select
import socket
import struct
import time

from .config import RUN_DIR
from .health import duration, metrics, THROTTLE_BITS, throttled
from .netlog_text import (eee_text, ETH_P_ARP, iface_driver, link_text, mac_text, NETLOG_ALIVE, NETLOG_HOSTS_MAX,
                          NETLOG_POLL, NETLOG_PROBE)
from .network import ether_interfaces, read_network_config, wifi_interfaces
from .overlay import visible_sources
from .traffic import TRAFFIC
from .util import log, read_kv, read_text, run


class NetLog:
    def __init__(self):
        self.links, self.link_up_at, self.addrs, self.sources = {}, {}, None, None
        self.carrier = {}  # iface -> the kernel's carrier_changes count at the last check
        self.rounds = {}  # iface -> {"asked": {ip}, "answered": {ip}, "t": time}: the last two-way check
        self.reach = {}  # iface -> its result as last logged
        self.hosts = {}  # (iface, ip) -> mac (bytes)
        self.new_hosts = []
        self.summary = {}  # iface -> text last logged
        self.warned = {}  # (what, key) -> time last logged
        self.no_dhcp = set()
        self.throttle = None

    def say(self, msg):
        log(msg)

    def once_per(self, key, seconds):
        """True if key was not logged in the last seconds (repeated warnings are kept down)."""
        now = time.monotonic()
        if now - self.warned.get(key, -1e9) < seconds:
            return False
        self.warned[key] = now
        return True

    def own(self):
        """{iface: (mac bytes, [IPv4Interface])} for the wired and Wi-Fi interfaces."""
        out = {}
        try:
            data = json.loads(run("ip", "-j", "-4", "addr").stdout or "[]")
        except ValueError:
            data = []
        addrs = {d.get("ifname"): [ipaddress.IPv4Interface("%s/%s" % (a["local"], a["prefixlen"]))
                                   for a in d.get("addr_info", []) if a.get("family") == "inet"] for d in data}
        for name in ether_interfaces() + wifi_interfaces():
            mac = read_text("/sys/class/net/%s/address" % name).strip()
            try:
                out[name] = (bytes.fromhex(mac.replace(":", "")), addrs.get(name, []))
            except ValueError:
                pass
        return out

    def check_links(self, own):
        now = time.monotonic()
        for name in own:
            if name in wifi_interfaces():
                continue
            text = link_text(name)
            # The kernel counts every link change: flaps between two checks (a link that came up at 10 Mbit/s and
            # went down again, a bad cable or switch port) are seen too.
            changes = int(read_text("/sys/class/net/%s/carrier_changes" % name, "0").strip() or 0)
            before = self.carrier.get(name)
            self.carrier[name] = changes
            seen = 1 if self.links.get(name) not in (None, text) else 0
            if before is not None and changes - before > seen:
                self.say("%s: the link went down and up again %d time%s in the last %d s (cable, switch port or "
                         "speed negotiation)" % (name, (changes - before - seen + 1) // 2,
                                                 "" if (changes - before - seen + 1) // 2 == 1 else "s", NETLOG_POLL))
            if self.links.get(name) != text:
                eee = eee_text(name) if text.startswith("link up") else ""
                self.say("%s: %s%s" % (name, text, " (%s)" % eee if eee else ""))
                self.links[name] = text
                self.link_up_at[name] = now if text.startswith("link up") else None
                self.no_dhcp.discard(name)
        gone = set(self.links) - set(own)
        for name in gone:
            self.say("%s: gone (the adapter was unplugged)" % name)
            self.links.pop(name, None)

    def check_addresses(self, own):
        cfg = read_network_config()
        addrs = {n: sorted(str(a) for a in v[1]) for n, v in own.items()}
        if addrs != self.addrs:
            how = "DHCP" if cfg["dhcp"] else "static %s/%s%s" % (
                cfg["address"], cfg["prefix"], ", gateway %s" % cfg["gateway"] if cfg["gateway"] else ", no gateway")
            self.say("addresses: %s (wired setting: %s)" % (
                "; ".join("%s %s" % (n, ", ".join(a) or "none") for n, a in sorted(addrs.items())), how))
            self.addrs = addrs
        if cfg["dhcp"]:  # a link without an address from DHCP: no DHCP server on this network?
            for name, up in self.link_up_at.items():
                if up and time.monotonic() - up > 30 and not addrs.get(name) and name not in self.no_dhcp:
                    self.say("%s: no address from DHCP after 30 s with the link up: is there a DHCP server on this "
                             "network? (Set a static address for a network without one.)" % name)
                    self.no_dhcp.add(name)

    def check_sources(self):
        srcs = {s["name"]: s["ip"] for s in visible_sources()}
        if self.sources is None:
            self.say("NDI sources found: %d%s" % (len(srcs), ": " + ", ".join(
                "%s (%s)" % (n, ip) for n, ip in sorted(srcs.items())) if srcs else ""))
        elif srcs != self.sources:
            added = ["+ %s (%s)" % (n, srcs[n]) for n in sorted(set(srcs) - set(self.sources))]
            removed = ["- %s" % n for n in sorted(set(self.sources) - set(srcs))]
            self.say("NDI sources: %s; %d now" % (", ".join(added + removed) or "addresses changed", len(srcs)))
        self.sources = srcs

    def arp(self, data, ifname, own):
        if len(data) < 42 or data[12:14] != b"\x08\x06" or data[14:20] != b"\x00\x01\x08\x00\x06\x04":
            return
        op = struct.unpack("!H", data[20:22])[0]
        sha, spa, tpa = data[22:28], ipaddress.IPv4Address(data[28:32]), ipaddress.IPv4Address(data[38:42])
        mine = own.get(ifname)
        if not mine or sha == mine[0]:
            return
        my_ips = {a.ip for a in mine[1]}
        rnd = self.rounds.get(ifname)
        if op == 2 and tpa in my_ips and rnd and str(spa) in rnd["asked"]:
            rnd["answered"].add(str(spa))  # it answered this device: traffic goes both ways
        if spa in my_ips:
            if self.once_per(("conflict", str(spa), sha), 60):
                self.say("%s: ADDRESS CONFLICT: %s, this device's address, is also used by %s (ARP %s). Devices may "
                         "reach that one instead of this one: give one of them another address." %
                         (ifname, spa, mac_text(sha), "reply" if op == 2 else "request"))
            return
        if int(spa) == 0:
            if tpa in my_ips and self.once_per(("probe", str(tpa), sha), 300):
                self.say("%s: %s is checking whether %s (this device's address) is free: another device may be "
                         "about to use it" % (ifname, mac_text(sha), tpa))
            return
        key = (ifname, str(spa))
        old = self.hosts.get(key)
        if old is None and len(self.hosts) < NETLOG_HOSTS_MAX:
            self.hosts[key] = sha
            self.new_hosts.append((ifname, spa, sha))
        elif old is not None and old != sha:
            self.hosts[key] = sha
            if self.once_per(("moved", str(spa)), 300):
                self.say("%s: %s is now at %s (was %s): a replaced device, or two devices with the same address" %
                         (ifname, spa, mac_text(sha), mac_text(old)))

    def flush_hosts(self):
        if not self.new_hosts:
            return
        by_if = {}
        for ifname, ip, mac in self.new_hosts:
            by_if.setdefault(ifname, []).append("%s (%s)" % (ip, mac_text(mac)))
        for ifname, items in by_if.items():
            for i in range(0, len(items), 16):
                self.say("%s: devices heard on the network: %s" % (ifname, ", ".join(items[i:i + 16])))
        self.new_hosts = []

    def subnets(self, own):
        """Which subnets the other devices use (as /24, their masks aren't known), against this device's own."""
        for ifname, (_mac, mine) in own.items():
            ips = [ipaddress.IPv4Address(ip) for (i, ip) in self.hosts if i == ifname]
            if not ips:
                continue
            groups = {}
            for ip in ips:
                net = ipaddress.IPv4Network("%s/24" % ip, strict=False)
                groups[net] = groups.get(net, 0) + 1
            text = ", ".join("%d on %s" % (n, net) for net, n in sorted(groups.items(), key=lambda g: -g[1]))
            same = sum(1 for ip in ips if any(ip in a.network for a in mine))
            line = "%s: devices heard: %s; this device: %s, %d device%s heard in its subnet" % (
                ifname, text, ", ".join(str(a) for a in mine) or "no address", same, "" if same == 1 else "s")
            if self.summary.get(ifname) != line:
                self.summary[ifname] = line
                self.say(line)
                if mine and not same:
                    self.say("%s: WARNING: no other device heard in this device's subnet (%s), they use %s: check "
                             "this device's IP address and subnet mask" % (
                                 ifname, ", ".join(str(a.network) for a in mine),
                                 ", ".join(str(n) for n in sorted(groups, key=lambda g: -groups[g])[:3])))

    def probe(self, sock, own):
        """ARP probes for this device's addresses (sender 0.0.0.0, RFC 5227): another device using one answers.
        And a two-way check: up to 4 devices heard in this device's subnet are asked for their address (ARP, from
        this device's): if this device hears the network but none of them answers, it isn't heard - the switch may
        be blocking it (port security, MAC filtering, a VLAN), or the link works one way only."""
        for ifname, (mac, mine) in own.items():
            if not mine or not link_text(ifname).startswith("link up"):
                continue
            for a in mine:
                frame = (b"\xff" * 6 + mac + b"\x08\x06" + b"\x00\x01\x08\x00\x06\x04\x00\x01" + mac + b"\x00" * 4 +
                         b"\x00" * 6 + a.ip.packed)
                try:
                    sock.sendto(frame, (ifname, 0))
                except OSError:
                    pass
            peers = [(ip, a) for (i, ip) in self.hosts if i == ifname for a in mine
                     if ipaddress.IPv4Address(ip) in a.network and ipaddress.IPv4Address(ip) != a.ip]
            peers = peers[-4:]  # the last ones first heard
            self.rounds[ifname] = {"asked": {ip for ip, _a in peers}, "answered": set(), "t": time.monotonic()}
            for ip, a in peers:
                frame = (b"\xff" * 6 + mac + b"\x08\x06" + b"\x00\x01\x08\x00\x06\x04\x00\x01" + mac + a.ip.packed +
                         b"\x00" * 6 + ipaddress.IPv4Address(ip).packed)
                try:
                    sock.sendto(frame, (ifname, 0))
                except OSError:
                    pass

    def check_reach(self):
        """The two-way check's result, 5 s after asking; logged when it changes."""
        for ifname, rnd in self.rounds.items():
            if not rnd["asked"] or time.monotonic() - rnd["t"] < 5 or rnd.get("done"):
                continue
            rnd["done"] = True
            ok = bool(rnd["answered"])
            if ok:
                line = "%s: two-way traffic works: %d of %d devices asked answered (%s)" % (
                    ifname, len(rnd["answered"]), len(rnd["asked"]), ", ".join(sorted(rnd["answered"])))
            else:
                line = ("%s: WARNING: none of the %d devices asked in this subnet answered (%s): this device hears the "
                        "network but isn't heard. The switch may be blocking it (port security, MAC filtering, a "
                        "VLAN), another device may have its address, or the link works one way only" %
                        (ifname, len(rnd["asked"]), ", ".join(sorted(rnd["asked"]))))
            if self.reach.get(ifname) != ok:  # changes only: not a line a minute
                self.say(line)
                self.reach[ifname] = ok

    def alive(self):
        m = metrics()
        t = m["throttled"]
        now = [name for bit, name in THROTTLE_BITS if t & (1 << bit)]
        past = [name for bit, name in THROTTLE_BITS if t & (1 << (bit + 16)) and not t & (1 << bit)]
        rec = read_kv(RUN_DIR + "/rec.status").get("state", "")
        self.say("alive: up %s, CPU %s °C, load %.1f, %s, %s, network %s, NDI sources %d%s" % (
            duration(m["uptime"]), m["cpu_temp"], m["load"],
            "power/cooling now: %s" % ", ".join(now) if now else "power/cooling OK" + (
                " (since boot: %s)" % ", ".join(past) if past else ""),
            "; ".join("%s %s" % (n, s) for n, s in sorted(self.links.items())) or "no wired interface",
            TRAFFIC.text(), len(self.sources or {}), ", recording: %s" % rec if rec else ""))

    def check_throttle(self):
        t = throttled() & 0xF
        if self.throttle is not None and t != self.throttle:
            names = [name for bit, name in THROTTLE_BITS if t & (1 << bit)]
            self.say("power/cooling: %s" % (", ".join(names) if names else "OK again"))
        self.throttle = t


def netlog_main():
    nl = NetLog()
    TRAFFIC.start()
    own = nl.own()
    nl.say("network log: %s" % "; ".join("%s (%s, %s)" % (n, iface_driver(n), mac_text(v[0]))
                                          for n, v in sorted(own.items())))
    try:
        sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_ARP))
    except OSError as e:
        sock = None
        nl.say("network log: cannot listen to ARP (%s): no address conflicts or other devices in this log" % e)
    last = {"poll": 0, "hosts": 0, "summary": 0, "probe": 0, "alive": time.monotonic()}
    while True:
        now = time.monotonic()
        if now - last["poll"] >= NETLOG_POLL:
            before = nl.addrs
            own = nl.own()
            nl.check_links(own)
            nl.check_addresses(own)
            nl.check_sources()
            nl.check_throttle()
            if nl.addrs != before:
                last["probe"] = 0  # a new address: probed now
            last["poll"] = now
        if sock and now - last["probe"] >= NETLOG_PROBE:
            nl.probe(sock, own)
            last["probe"] = now
        if now - last["hosts"] >= 10:
            nl.flush_hosts()
            last["hosts"] = now
        nl.check_reach()
        if now - last["summary"] >= 30:
            nl.subnets(own)
            last["summary"] = now
        if now - last["alive"] >= NETLOG_ALIVE:
            nl.alive()
            last["alive"] = now
        if not sock:
            time.sleep(1)
            continue
        r, _w, _x = select.select([sock], [], [], 1)
        if r:
            try:
                data, addr = sock.recvfrom(2048)
            except OSError:
                continue
            if addr[2] != socket.PACKET_OUTGOING:
                nl.arp(data, addr[0], own)
