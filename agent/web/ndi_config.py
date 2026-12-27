"""The NDI SDK's configuration file: transport, discovery servers, groups, licence."""
import json
import os

from .config import MEDIA_GROUP, NDI_CONFIG
from .util import read_text, write_atomic


def write_ndi_config(cfg):
    """The NDI config holds the vendor licence ID: readable by the media services' user, not by everyone."""
    os.makedirs(os.path.dirname(NDI_CONFIG), exist_ok=True)
    write_atomic(NDI_CONFIG, json.dumps(cfg, indent=2) + "\n", 0o640, MEDIA_GROUP)


def read_ndi_config():
    try:
        cfg = json.loads(read_text(NDI_CONFIG) or "{}")
        return cfg if isinstance(cfg, dict) else {}
    except ValueError:
        return {}


TRANSPORTS = [("tcp", "TCP (recommended)"), ("udp", "UDP (the NDI default)")]


def ndi_transport(ndi):
    """How this device receives NDI: "tcp" when reliable UDP is switched off in favour of TCP."""
    rudp_off = ndi.get("rudp", {}).get("recv", {}).get("enable") is False
    return "tcp" if rudp_off and ndi.get("tcp", {}).get("recv", {}).get("enable") else "udp"


def set_ndi_transport(ndi, transport):
    # NDI's reliable UDP stalls every receiver for a second or more when packets are lost, then resets
    # the connection; TCP rides it out. Both choices are written out, so install.sh can tell a device
    # that never chose (and gets TCP) from one that chose UDP.
    on = transport == "tcp"
    ndi["rudp"] = {"recv": {"enable": not on}}
    ndi["unicast"] = {"recv": {"enable": not on}}
    ndi["tcp"] = {"recv": {"enable": on}}


def ndi_settings():
    ndi = read_ndi_config().get("ndi", {})
    nets, groups, vendor = ndi.get("networks", {}), ndi.get("groups", {}), ndi.get("vendor", {})
    return {"discovery": nets.get("discovery", "") or "", "send_groups": groups.get("send", "") or "",
            "recv_groups": groups.get("recv", "") or "", "machinename": ndi.get("machinename", "") or "",
            "transport": ndi_transport(ndi), "vendor_name": vendor.get("name", "") or "",
            "vendor_id": vendor.get("id", "") or ""}


def ndi_advanced():
    """The NDI Advanced SDK is installed (needed to send NDI|HX)."""
    return os.path.exists("/usr/local/lib/libndi_advanced.so")


def ndi_evaluation():
    """The Advanced SDK runs as its evaluation build: no vendor licence in the NDI config. It then stops a
    stream's NDI|HX video after 30 minutes (sound and Full NDI go on)."""
    return ndi_advanced() and not ndi_settings()["vendor_id"]


def write_ndi_settings(discovery, send_groups, recv_groups, machinename, transport, vendor_name="", vendor_id=""):
    """Update our keys in ndi-config.v1.json, keeping anything else that is in there."""
    cfg = read_ndi_config()
    ndi = cfg.setdefault("ndi", {})
    set_ndi_transport(ndi, transport)
    if vendor_id:  # an NDI Advanced SDK licence (from licensing@ndi.video)
        ndi["vendor"] = {"name": vendor_name, "id": vendor_id}
    else:
        ndi.pop("vendor", None)
    for section, key, val in (("networks", "discovery", discovery), ("groups", "send", send_groups),
                              ("groups", "recv", recv_groups)):
        sec = ndi.setdefault(section, {})
        if val:
            sec[key] = val
        else:
            sec.pop(key, None)
        if not sec:
            ndi.pop(section)
    if machinename:
        ndi["machinename"] = machinename
    else:
        ndi.pop("machinename", None)
    if not ndi:
        cfg.pop("ndi")
    write_ndi_config(cfg)
