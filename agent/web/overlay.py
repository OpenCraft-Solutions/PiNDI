"""Overlays: the NDI source shown over an output, and the list of sources on the network."""
import ipaddress
import re

from .config import RUN_DIR
from .util import read_kv, read_text, valid_name


def overlay_status(n):
    """The overlay receiver of output n (the player's out<n>.overlay): state, source, video."""
    st = read_kv("%s/out%d.overlay" % (RUN_DIR, n))
    return {"state": st.get("state", "starting"), "source": st.get("source", ""), "video": st.get("video", "")}


def overlay_text(n):
    st = overlay_status(n)
    return st["state"] + (" · %s" % st["source"] if st["source"] else "") + (" · %s" % st["video"] if st["video"] else "")


def check_overlay(stream, ip, what="overlay"):
    """An error message for an output's overlay (an NDI stream with alpha) and its source IP, or None. what: what
    the messages call it (the mixer's overlay is one too)."""
    if not stream:
        return "A source IP for the %s needs its stream name too." % what if ip else None
    if not valid_name(stream) or len(stream) > 159:
        return "Invalid %s stream name." % what
    if stream.lower().startswith(("rtp://", "srt://")):
        return "The %s must be an NDI stream (H.264 has no transparency)." % what
    if ip:
        try:
            ipaddress.IPv4Address(ip)
        except ValueError:
            return "The %s's source IP must be an IPv4 address, or empty for any host." % what
    return None


def visible_sources():
    out = []
    for line in read_text(RUN_DIR + "/sources").splitlines():
        name, _, url = line.partition("\t")
        if name:
            host = url.rpartition(":")[0] if ":" in url else url
            # "HOST (STREAM)": the host ends at the first " (" - a stream name may have brackets of its own,
            # e.g. a bridge's "HYPERION-BRIDGE (PINDI-4B-1 (Firestick))" (the player splits it the same way).
            m = re.match(r"^(.*?) \((.*)\)$", name)
            out.append({"name": name, "stream": m.group(2) if m else name, "ip": host})
    return out
