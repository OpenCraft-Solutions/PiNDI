"""HDMI-to-CSI-2 bridges on the camera connectors: detected, set up in config.txt, their status."""
import os
import re
import time

from .boot_config import boot_config_text, write_boot_config
from .config import CONFIG_TXT
from .env import read_env, write_env
from .guard_store import guard_lock, read_card
from .tally import I2S_PINS, led_pins
from .util import IS_PI, later, log, MODEL, read_text, run


CSI_RECEIVERS = ("rp1-cfe-csi2_ch0", "unicam-image")  # a camera connector's video node (Pi 5, Pi 3/4)


def _read_bytes(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return b""


def csi_bridge(sysdir):
    """The TC358743 (its I2C name) wired to the camera connector of this receiver video node, "" if none
    answered at boot: the bridge's device-tree endpoint points at the receiver's."""
    node = os.path.join(sysdir, "device", "of_node")
    mine = {_read_bytes(os.path.join(node, p, "endpoint", "phandle")) for p in ("port", "port@0")} - {b""}
    base = "/sys/bus/i2c/drivers/tc358743"
    try:
        names = os.listdir(base)
    except OSError:
        return ""
    for name in names:
        if _read_bytes(os.path.join(base, name, "of_node", "port", "endpoint", "remote-endpoint")) in mine:
            return name
    return ""


def csi_connector(sysdir):
    """CAM0 or CAM1, from the receiver's address (Pi 5: RP1 CSI-2 0 at 1f00110000; Pi 3/4: CSI-2 0 at
    3f800000 / fe800000, which only Compute Modules wire to a connector)."""
    dev = os.path.basename(os.path.realpath(os.path.join(sysdir, "device")))
    return "CAM0" if dev.startswith(("1f00110000.", "3f800000.", "fe800000.")) else "CAM1"


CSI_BEGIN, CSI_END = "# --- PiNDI CSI-2 begin ---", "# --- PiNDI CSI-2 end ---"


CSI_LANES = [("", "Nothing, or a camera"), ("2", "TC358743 HDMI bridge, 2 lanes (up to 1080p30)"),
             ("4", "TC358743 HDMI bridge, 4 lanes (up to 1080p60)")]


def camera_connectors():
    """[(key, label, lane choices)]: this model's camera connectors that can take an HDMI bridge."""
    model = MODEL
    if not IS_PI:  # a PC has no camera connectors
        return []
    if re.match(r"Raspberry Pi (400|500)", model):
        return []
    if re.match(r"Raspberry Pi 5 ", model) or "Compute Module 5" in model:
        return [("CAM0", "CAM/DISP 0", ("2", "4")), ("CAM1", "CAM/DISP 1", ("2", "4"))]
    if "Compute Module" in model:
        return [("CAM0", "CAM0", ("2",)), ("CAM1", "CAM1", ("2", "4"))]
    if re.match(r"Raspberry Pi [34] ", model):
        return [("CAM1", "Camera connector", ("2",))]
    return []


def csi_overlays(env):
    """config.txt lines for the HDMI bridges set up in env (PINDI_CSI_CAM0/1 = lanes), and the I2S sound card for
    the one whose audio is wired to the Pi (PINDI_CSI_AUDIO). install.sh writes the same lines when it rebuilds
    PiNDI's block."""
    out = []
    for cam in ("CAM0", "CAM1"):
        lanes = env.get("PINDI_CSI_" + cam, "")
        if lanes in ("2", "4"):
            out.append("dtoverlay=tc358743" + (",cam0" if cam == "CAM0" else "") + (",4lane" if lanes == "4" else ""))
    if csi_audio(env):
        out.append("dtoverlay=tc358743-audio")
    return out


def csi_audio(env):
    """The connector whose HDMI bridge's sound reaches the Pi over I2S (GPIO 18-20), "" if none. One at most: the
    header has one set of I2S pins, and the bridge drives their clock."""
    cam = env.get("PINDI_CSI_AUDIO", "")
    return cam if cam in ("CAM0", "CAM1") and env.get("PINDI_CSI_" + cam, "") in ("2", "4") else ""


def csi_audio_status(want):
    """What the I2S sound card does now compared with the setting: (text, restart needed)."""
    have = os.path.exists("/proc/asound/tc358743")
    if want and have:
        return ("I2S sound card ready: the bridge's input below has an Audio setting.", False)
    if want:
        return ("Restart the device to apply this.", True)
    return ("The I2S sound card stays until the device restarts.", True) if have else ("", False)


def set_csi_overlays(env):
    """Write them into PiNDI's block of config.txt (under [all]); True if that changed it. They take effect at the
    next boot. (A PC has no camera connectors: nothing.)"""
    if not IS_PI:
        return False
    with guard_lock():
        text = boot_config_text()
        block ="\n".join([CSI_BEGIN] + csi_overlays(env) + [CSI_END]) + "\n"
        old = re.compile(r"^%s\n.*?^%s\n" % (re.escape(CSI_BEGIN), re.escape(CSI_END)), re.M | re.S)
        end = re.compile(r"^# --- PiNDI end ---$", re.M)
        if old.search(text):
            new = old.sub(lambda m: block, text, count=1)
        elif end.search(text):
            new = end.sub(lambda m: block + m.group(0), text, count=1)
        else:
            new = text.rstrip("\n") + "\n[all]\n" + block
        # Also when only its copy lacks the change (an earlier attempt whose copy failed to save). Bytes: the
        # file may not even be text.
        if new != text or new.encode("utf-8") != (read_card(CONFIG_TXT) or b""):
            write_boot_config(new)
    return new != text


def csi_running():
    """{connector: lanes of the HDMI bridge found there (0: none answered)} for the receivers running now."""
    out = {}
    base = "/sys/class/video4linux"
    try:
        names = os.listdir(base)
    except OSError:
        names = []
    for name in names:
        sysdir = os.path.join(base, name)
        if read_text(os.path.join(sysdir, "name")).strip() in CSI_RECEIVERS:
            bridge = csi_bridge(sysdir)
            lanes = _read_bytes("/sys/bus/i2c/drivers/tc358743/%s/of_node/port/endpoint/data-lanes" % bridge)
            out[csi_connector(sysdir)] = len(lanes) // 4 if bridge else 0
    return out


def csi_status(key, want):
    """What the connector does now compared with its setting: (text, restart needed)."""
    have = csi_running().get(key)
    try:
        since_boot = os.path.getmtime(CONFIG_TXT) > time.time() - float(read_text("/proc/uptime").split()[0])
    except (OSError, ValueError, IndexError):
        since_boot = False
    if not want:
        return ("", bool(have)) if not have else ("An HDMI bridge is still active until the device restarts.", True)
    if have == int(want):
        return ("HDMI bridge found: it is listed below as an input.", False)
    if since_boot or (have and have != int(want)):
        return ("Restart the device to apply this.", True)
    return ("No HDMI bridge answered here: check the ribbon cable (contacts facing the right way) and that the "
            "board is a TC358743.", False)


def act_csi(form):
    updates = {}
    for key, label, lanes in camera_connectors():
        v = form.get(key.lower(), "")
        if v and v not in lanes:
            return ("err", "%s cannot take that setting." % label)
        updates["PINDI_CSI_" + key] = v
    if not updates:
        return ("err", "This device has no camera connector.")
    audio = form.get("audio", "")
    if audio and not updates.get("PINDI_CSI_" + audio):
        return ("err", "HDMI audio comes from a bridge: set one up on that connector first.")
    if audio and I2S_PINS & set(led_pins(read_env())):
        return ("err", "HDMI audio needs GPIO 18, 19 and 20, and an input's tally light uses one of them: "
                "choose other pins for the light first.")
    updates["PINDI_CSI_AUDIO"] = audio
    old = csi_audio(read_env())
    write_env(updates)
    changed = set_csi_overlays(read_env())
    log("camera connectors: %s%s" % (", ".join(csi_overlays(read_env())) or "nothing",
                                     ", audio from %s" % audio if audio else ""))
    if audio != old:  # the sender takes the sound card for the input on that connector
        later(0.5, run, "systemctl", "restart", "pindi-sender.service")
    return ("ok", "Camera connectors saved. Restart the device (Reboot now) to apply them." if changed else
            "Camera connectors saved." if audio != old else "Camera connectors saved (nothing changed).")
