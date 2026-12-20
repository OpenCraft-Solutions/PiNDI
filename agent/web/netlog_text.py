"""How the network log describes a link: MAC addresses, speed and duplex, energy saving, driver."""
import os
import re

from .util import read_text, run


# pindi-netlog.service: the network as this device saw it, in the journal. The journal is kept on the card (synced
# every 10 s), so after a show, even one ended by pulling the plug, the log tells why a device could not be
# reached. Logged when it changes: each wired link (speed, duplex), the addresses, the NDI sources found. From ARP,
# listened to on the cable: the other devices and the subnets they use, and any other device using this device's
# address (a probe for it, as RFC 5227 does, is sent now and then: the only traffic of its own). Every 5 minutes a
# line says the device is still running, so the log shows about when the power went.
ETH_P_ARP = 0x0806


NETLOG_POLL = 5  # links, addresses, NDI sources: checked this often (s)


NETLOG_PROBE = 60  # this device's address probed for others using it


NETLOG_ALIVE = 300


NETLOG_HOSTS_MAX = 1024


def mac_text(b):
    return ":".join("%02x" % x for x in b)


def link_text(name):
    """eth0's link as words: what someone at the switch would want to know."""
    base = "/sys/class/net/" + name
    if not int(read_text(base + "/flags", "0").strip() or "0", 16) & 1:
        return "switched off"
    if read_text(base + "/carrier").strip() != "1":
        return "no link (no cable, the other end is off, or the two ends can't agree on a speed)"
    speed, duplex = read_text(base + "/speed").strip(), read_text(base + "/duplex").strip()
    return "link up%s%s" % (", %s Mbit/s" % speed if speed and speed != "-1" else "",
                            " %s duplex" % duplex if duplex and duplex != "unknown" else "")


def eee_text(name):
    """Energy Efficient Ethernet on the link (some switches and PHYs drop traffic with it), "" if unknown."""
    m = re.search(r"EEE status:\s*(.+)", run("/usr/sbin/ethtool", "--show-eee", name).stdout
                  if os.path.exists("/usr/sbin/ethtool") else "")
    return "EEE %s" % m.group(1).strip() if m else ""


def iface_driver(name):
    try:
        return os.path.basename(os.readlink("/sys/class/net/%s/device/driver" % name))
    except OSError:
        return "?"
