"""Stream addresses (SRT and RTP), their checks and the ports in use."""
import ipaddress
import re
import urllib.parse

from .choices import OFFER_PORTS
from .inputs import configured_inputs
from .output_settings import out_setting
from .tally import tsl_port
from .util import valid_name


def srt_url(s, caller_needs_host=True):
    """The parts of "srt://[host]:port[?passphrase=..&latency=..&streamid=..&mode=..]" as a dict (listen: no host,
    "@" or 0.0.0.0, or mode=listener), None if s isn't srt://. ValueError for one the programs can't use. As
    srt_parse() in player/srt_url.c and sender/srt_url.c."""
    if not s.lower().startswith("srt://"):
        return None
    if any(c in s for c in "$\"\\`' ") or any(ord(c) < 32 for c in s):
        # Stored in the settings file systemd reads: these (and spaces) are written %-encoded, e.g. %24 for $.
        raise ValueError("Write spaces and the characters $ \" \\ ` ' in an SRT address %-encoded (%20, %24, %22, "
                         "%5C, %60, %27).")
    rest = s[7:] if s[6:7] == "@" else s[6:]
    hostport, _, query = rest.partition("?")
    m = re.match(r"^([A-Za-z0-9.\-]*):(\d{1,5})$", hostport)
    if not m or not 1 <= int(m.group(2)) <= 65535:
        raise ValueError("An SRT address is srt://<host>:<port> to call a sender (or receiver), or srt://:<port> "
                         "to listen.")
    u = {"host": m.group(1), "port": int(m.group(2)), "passphrase": "", "latency": None, "streamid": ""}
    u["listen"] = u["host"] in ("", "0.0.0.0")
    for part in filter(None, query.split("&")):
        key, eq, val = part.partition("=")
        if not eq:
            continue
        val = urllib.parse.unquote(val)
        key = key.lower()
        if key == "passphrase":
            if not 10 <= len(val) <= 79:
                raise ValueError("The SRT passphrase must be 10 to 79 characters.")
            u["passphrase"] = val
        elif key == "latency":
            if not (val.isdigit() and 20 <= int(val) <= 8000):
                raise ValueError("The SRT latency must be 20 to 8000 ms.")
            u["latency"] = int(val)
        elif key == "streamid":
            u["streamid"] = val[:127]
        elif key == "mode":
            if val.lower() not in ("listener", "caller"):
                raise ValueError("The SRT mode must be listener or caller.")
            u["listen"] = val.lower() == "listener"
    if not u["listen"] and not u["host"]:
        raise ValueError("To call, an SRT address needs the host: srt://<host>:<port>.")
    return u


def srt_shown(s):
    """An SRT address without its passphrase (status, API, logs). As stream_shown() in player/status.c."""
    if not s.lower().startswith("srt://") or "?" not in s:
        return s
    base, _, query = s.partition("?")
    parts = [p for p in query.split("&") if p]
    keep = [p for p in parts if not p.lower().startswith("passphrase=")]
    return base + ("?" + "&".join(keep) if keep else "") + (" (encrypted)" if len(keep) < len(parts) else "")


def rtp_url(s):
    """(group, port) of an output stream "rtp://[group]:port" ("" for no group: sent to this device), None if
    the stream isn't RTP. ValueError for an rtp:// stream the player can't use. As rtp_url() in player/rtp_net.c."""
    if not s.lower().startswith("rtp://"):
        return None
    m = re.match(r"^@?([0-9.]*):(\d{1,5})$", s[6:])
    if not m:
        raise ValueError("An RTP stream is rtp://<multicast group>:<port>, or rtp://:<port> for a stream sent to "
                         "this device.")
    host, port = m.group(1), int(m.group(2))
    if host:
        try:
            host = str(ipaddress.IPv4Address(host))
        except ValueError:
            raise ValueError("%s is not an IPv4 address." % host)
    if not 1024 <= port <= 65532:
        raise ValueError("The RTP port must be between 1024 and 65532 (the next three carry RTCP and audio).")
    return (host if host and ipaddress.IPv4Address(host).is_multicast else ""), port


def check_stream(s, backup=False):
    """An error message for an output's stream (NDI name, rtp:// or srt:// address), or None. The backup
    stream is NDI only: the player switches to it while searching for an NDI stream."""
    if not valid_name(s) or len(s) > 159:  # the player keeps 159 characters
        return "Invalid stream name." if len(s) <= 159 else "The stream is too long (at most 159 characters)."
    try:
        if (rtp_url(s) or srt_url(s)) and backup:
            return "The backup stream must be an NDI stream."
    except ValueError as e:
        return str(e)
    return None


def own_ports(s):
    """The UDP ports of this device an RTP or SRT stream receives on (RTP: the port, RTCP and audio), else
    an empty set: an NDI stream, a multicast group (each group has its own socket) or an SRT call."""
    try:
        r = rtp_url(s)
        if r and not r[0]:
            return set(range(r[1], r[1] + 4))
        u = srt_url(s)
        if u and u["listen"]:
            return {u["port"]}
    except ValueError:
        pass
    return set()


def port_clash(env, n, stream, source_ip):
    """An error if output n's stream would receive on a port another enabled output or SRT input already
    has: Linux gives a port's RTP to one socket only, and one SRT listener has a port. Outputs with the
    same stream and source IP share one receiver, so they may."""
    mine = own_ports(stream)
    if not mine:
        return None
    if mine & OFFER_PORTS:
        return "Ports 9101-9108 carry this device's streams to other PiNDIs: use another port."
    if tsl_port(env) in mine:
        return "The tally from a switcher comes in on this port: use another port."
    for m in range(1, 9):
        if m == n or out_setting(env, m, "ENABLED") == "0" or not out_setting(env, m, "STREAM"):
            continue
        other, ip = out_setting(env, m, "STREAM"), out_setting(env, m, "SOURCE_IP")
        if mine & own_ports(other) and (other != stream or ip != source_ip):
            return ("Output %d already receives on this port (%s): use another port, or the same stream and "
                    "source IP to share it." % (m, srt_shown(other)))
    for slot, s in configured_inputs(env).items():
        if s.get("ENABLED") == "1" and s.get("CODEC") == "srt" and mine & own_ports(s.get("SRT_URL", "")):
            return "Input %d already sends SRT on this port: use another port." % slot
    return None


def rtp_dest(s):
    """A sender's RTP destination "ip:port" (unicast or multicast), normalized; ValueError if invalid."""
    m = re.match(r"^\s*([0-9.]+):(\d{1,5})\s*$", s)
    if not m:
        raise ValueError("The RTP destination is an IPv4 address and port, e.g. 239.255.0.1:5004.")
    try:
        ip = ipaddress.IPv4Address(m.group(1))
    except ValueError:
        raise ValueError("%s is not an IPv4 address." % m.group(1))
    port = int(m.group(2))
    if not 1024 <= port <= 65532:
        raise ValueError("The RTP port must be between 1024 and 65532 (the next three carry RTCP and audio).")
    if ip.is_unspecified or ip.is_loopback or str(ip) == "255.255.255.255":
        raise ValueError("%s can't receive a stream." % ip)
    return "%s:%d" % (ip, port)
