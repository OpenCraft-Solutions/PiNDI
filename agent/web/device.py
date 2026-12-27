"""The device settings form: name, NDI settings, network buffers, schedules."""
import os
import re

from .env import read_env, write_env
from .hostname import device_name, hostname_for, set_hostname
from .ndi_config import ndi_settings, TRANSPORTS, write_ndi_settings
from .schedule import os_update_time, reboot_time, set_os_update_time, set_reboot_time
from .services import restart_media
from .timezone import current_timezone, timezones
from .tls import ensure_cert
from .util import later, log, run, valid_name, write_atomic


SYSCTL_FILE = "/etc/sysctl.d/90-pindi-ndi.conf"


NET_BUFFERS = ("net.core.wmem_default = 4194304\nnet.core.rmem_default = 4194304\n"
               "net.core.wmem_max = 8388608\nnet.core.rmem_max = 8388608\n")


def set_net_buffers(large):
    """NDI sends each video frame as a burst of UDP packets per receiver; the kernel's 208 KB default
    socket buffer overflows with two receivers at 1080p and the packets are dropped. Large buffers
    (the default, PINDI_NET_BUFFERS unset) avoid that; off restores the system's own sizes."""
    if large:
        write_atomic(SYSCTL_FILE, "# Written by the PiNDI web interface (Device settings).\n" + NET_BUFFERS)
    else:
        try:
            os.remove(SYSCTL_FILE)
        except FileNotFoundError:
            pass
        for k in ("wmem_default", "rmem_default", "wmem_max", "rmem_max"):
            with open("/proc/sys/net/core/" + k, "w") as f:
                f.write("212992\n")
    run("sysctl", "-q", "--system")


def act_device(form):
    name = form.get("name", "").strip()
    if not name or len(name) > 63 or not valid_name(name) or any(c in name for c in "()\\\""):
        return ("err", "Enter a device name of up to 63 characters, without brackets or quotes.")
    lists = {}
    for key in ("discovery", "recv_groups", "send_groups"):
        items = [s for s in re.split(r"[\s,;]+", form.get(key, "").strip()) if s]
        for s in items:
            if not re.match(r"^[A-Za-z0-9][A-Za-z0-9._:-]{0,252}$", s):
                return ("err", "%s is not a valid %s." % (s, "server address" if key == "discovery" else "group name"))
        lists[key] = ",".join(items)
    tz = form.get("timezone", "")
    if tz and tz not in timezones():
        return ("err", "Unknown time zone.")
    reboot_at = form.get("reboot_at", "")
    if reboot_at and not re.match(r"^([01]\d|2[0-3]):[0-5]\d$", reboot_at):
        return ("err", "The daily reboot time must look like 04:30.")
    os_update_at = form.get("os_update_at", "")
    if os_update_at and not re.match(r"^([01]\d|2[0-3]):[0-5]\d$", os_update_at):
        return ("err", "The OS update time must look like 03:30.")
    transport = form.get("transport", "tcp")
    if transport not in dict(TRANSPORTS):
        return ("err", "Unknown NDI transport.")
    current = ndi_settings()
    vendor_name = form.get("vendor_name", current["vendor_name"]).strip()
    vendor_id = form.get("vendor_id", current["vendor_id"]).strip()
    if len(vendor_name) > 200 or len(vendor_id) > 200 or not valid_name(vendor_name) or not valid_name(vendor_id):
        return ("err", "Invalid NDI licence vendor name or ID.")
    if vendor_id and not vendor_name:
        return ("err", "Enter the vendor name that came with the NDI licence ID.")

    # Everything is valid: apply. Video restarts only if something it uses changed.
    media_keys = ("PINDI_SPLASH_INFO", "PINDI_FRAME_TIMEOUT_MS", "PINDI_NET_BUFFERS")
    env = read_env()
    before = (ndi_settings(), [env.get(k, "") for k in media_keys])
    host = hostname_for(name)
    try:
        renamed = set_hostname(host)
    except RuntimeError as e:
        return ("err", "Could not set the host name: %s" % e)
    # A name that is a valid host name is used as is (NDI shows it in capitals, as usual); anything
    # else ("Lobby left") also becomes the NDI machine name, so sources show it exactly as typed.
    write_ndi_settings(lists["discovery"], lists["send_groups"], lists["recv_groups"],
                       "" if name == host else name, transport, vendor_name, vendor_id)
    if tz and tz != current_timezone():
        run("timedatectl", "set-timezone", tz)
        log("time zone: %s" % tz)
    set_reboot_time(reboot_at)
    set_os_update_time(os_update_at)
    write_env({"PINDI_SPLASH_INFO": "" if form.get("splash_info") == "1" else "0",
               "PINDI_FRAME_TIMEOUT_MS": "10000" if form.get("frame_timeout") == "1" else "",
               "PINDI_NET_BUFFERS": "" if form.get("net_buffers") == "1" else "0"})
    if env.get("PINDI_NET_BUFFERS", "") != read_env().get("PINDI_NET_BUFFERS", ""):
        set_net_buffers(form.get("net_buffers") == "1")
    env = read_env()
    restart = renamed or before != (ndi_settings(), [env.get(k, "") for k in media_keys])
    log("device settings: name=%s host=%s discovery=%s recv=%s send=%s transport=%s buffers=%s" % (
        name, host, lists["discovery"] or "-", lists["recv_groups"] or "-", lists["send_groups"] or "-", transport,
        "large" if form.get("net_buffers") == "1" else "system"))
    if not restart:
        return ("ok", "Device settings saved.")

    def apply():
        if renamed:
            run("systemctl", "restart", "avahi-daemon.service")
            ensure_cert()  # the device's own certificate names the new host name
        restart_media()
    later(0.5, apply)
    return ("ok", "Device settings saved. Video and outgoing streams are restarting.")


FLAGS = ("net_buffers", "splash_info", "frame_timeout")  # check boxes in the form, true/false in the API


def device_settings():
    """The Device settings form's values (GET /api/v1/settings). The NDI licence is left out: it is per device."""
    env = read_env()
    ns = ndi_settings()
    return {"name": device_name(), "timezone": current_timezone(), "discovery": ns["discovery"],
            "recv_groups": ns["recv_groups"], "send_groups": ns["send_groups"], "transport": ns["transport"],
            "net_buffers": env.get("PINDI_NET_BUFFERS") != "0", "reboot_at": reboot_time(),
            "os_update_at": os_update_time(), "splash_info": env.get("PINDI_SPLASH_INFO") != "0",
            "frame_timeout": (env.get("PINDI_FRAME_TIMEOUT_MS") or "0") not in ("", "0")}


def api_settings(data):
    """POST /api/v1/settings: change the settings given, keep the rest (checked as the form is): (code, result)."""
    current = device_settings()
    unknown = sorted(k for k in data if k not in current)
    if unknown:
        return 400, {"error": "unknown setting: %s" % ", ".join(unknown)}
    form = dict(current, **data)
    for k in FLAGS:
        v = form[k]
        form[k] = "1" if v is True or str(v).lower() in ("1", "true", "on", "yes") else ""
    form = {k: v if k in FLAGS else str(v if v is not None else "").strip() for k, v in form.items()}
    kind, msg = act_device(form)
    if kind != "ok":
        return 400, {"error": msg}
    return 200, {"ok": True, "message": msg, "settings": device_settings()}
