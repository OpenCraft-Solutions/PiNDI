"""Inputs: the capture devices found, their settings and their status."""
import os
import re

from .capture import capture_modes, stable_path
from .config import RUN_DIR
from .csi import csi_bridge, csi_connector, CSI_RECEIVERS
from .env import read_env
from .tally import led_of
from .util import read_kv, read_text


def detected_inputs():
    """USB video capture devices currently plugged in, and HDMI bridges on the camera connectors."""
    found = []
    base = "/sys/class/video4linux"
    try:
        names = sorted(os.listdir(base), key=lambda s: int(re.sub(r"\D", "", s) or 0))
    except OSError:
        names = []
    for name in names:
        sysdir = os.path.join(base, name)
        if read_text(os.path.join(sysdir, "name")).strip() in CSI_RECEIVERS:
            if csi_bridge(sysdir):
                dev = "/dev/" + name
                cam = csi_connector(sysdir)
                found.append({"dev": dev, "label": "HDMI bridge (TC358743) on %s" % cam, "modes": [], "csi": cam,
                              "id": stable_path(dev, by_port=True)})
            continue
        driver = os.path.basename(os.path.realpath(os.path.join(sysdir, "device", "driver")))
        if driver != "uvcvideo" or read_text(os.path.join(sysdir, "index")).strip() not in ("", "0"):
            continue  # not a USB capture device, or its metadata node
        dev = "/dev/" + name
        modes = capture_modes(dev)
        if not modes:
            continue
        label = read_text(os.path.join(sysdir, "name")).strip()
        a, sep, b = label.partition(": ")
        if sep and a.strip() == b.strip():
            label = a.strip()  # UVC names are often "NAME: NAME"
        usb = os.path.realpath(os.path.join(sysdir, "device", ".."))
        found.append({"dev": dev, "label": label, "modes": modes, "csi": "",
                      "model": read_text(os.path.join(usb, "idVendor")).strip() + ":" +
                               read_text(os.path.join(usb, "idProduct")).strip()})
    models = [d["model"] for d in found if "model" in d]
    for d in found:
        if "model" in d:
            d["id"] = stable_path(d["dev"], by_port=models.count(d.pop("model")) > 1)
    return found


def configured_inputs(env):
    """{slot: settings} from PINDI_IN<n>_* keys."""
    slots = {}
    for key, val in env.items():
        m = re.match(r"^PINDI_IN(\d+)_(DEVICE|ENABLED|NAME|MODE|AUDIO|AUDIO_SYNC|CODEC|RANGE|RTP_DEST|SRT_URL|KBPS|"
                     r"ANTIFLICKER|SHUTTER|DEFLICKER|DEFLICKER_STRENGTH|RECORD|OFFER_SRT|"
                     r"LED_RED|LED_GREEN|LED_BLUE|LED_COMMON|TALLY|CEC|REMOTE|REMOTE_DEVICE)$", key)
        if m:
            slots.setdefault(int(m.group(1)), {})[m.group(2)] = val
    return {n: s for n, s in slots.items() if s.get("DEVICE")}


def inputs():
    """Detected devices merged with configured ones (configured but unplugged ones are listed too)."""
    env = read_env()
    conf = configured_inputs(env)
    by_dev = {s["DEVICE"]: n for n, s in conf.items()}
    out = []
    for d in detected_inputs():
        slot = by_dev.pop(d["id"], None)
        s = conf.get(slot, {})
        out.append(dict(d, slot=slot, present=True, enabled=s.get("ENABLED") == "1",
                        name=s.get("NAME", ""), mode=s.get("MODE", ""), audio_setting=s.get("AUDIO", "auto"),
                        audio_sync=s.get("AUDIO_SYNC", "on"), codec=s.get("CODEC", "speedhq"),
                        range=s.get("RANGE", "full"), rtp_dest=s.get("RTP_DEST", ""),
                        srt_url=s.get("SRT_URL", ""), kbps=s.get("KBPS", ""),
                        antiflicker=s.get("ANTIFLICKER", ""), shutter=s.get("SHUTTER", ""),
                        deflicker=s.get("DEFLICKER", "off"),
                        deflicker_strength=s.get("DEFLICKER_STRENGTH", "normal"),
                        offer_srt=s.get("OFFER_SRT", "") != "off", led=led_of(s),
                        tally=s.get("TALLY", ""), cec_adapter=s.get("CEC", ""), remote=s.get("REMOTE", ""),
                        remote_device=s.get("REMOTE_DEVICE") or "android"))
    for dev, slot in by_dev.items():
        s = conf[slot]
        cam = ""
        if ".csi-video-" in dev:  # an HDMI bridge that didn't answer (or its connector isn't set up)
            cam = "CAM0" if any(a in dev for a in ("1f00110000.", "3f800000.", "fe800000.")) else "CAM1"
        out.append({"dev": "", "id": dev, "csi": cam, "modes": [], "slot": slot,
                    "label": "HDMI bridge (TC358743) on %s" % cam if cam else os.path.basename(dev),
                    "present": False, "enabled": s.get("ENABLED") == "1", "name": s.get("NAME", ""),
                    "mode": s.get("MODE", ""), "audio_setting": s.get("AUDIO", "auto"),
                    "audio_sync": s.get("AUDIO_SYNC", "on"), "codec": s.get("CODEC", "speedhq"),
                    "range": s.get("RANGE", "full"), "rtp_dest": s.get("RTP_DEST", ""),
                    "srt_url": s.get("SRT_URL", ""), "kbps": s.get("KBPS", ""),
                    "antiflicker": s.get("ANTIFLICKER", ""), "shutter": s.get("SHUTTER", ""),
                    "deflicker": s.get("DEFLICKER", "off"),
                    "deflicker_strength": s.get("DEFLICKER_STRENGTH", "normal"),
                    "offer_srt": s.get("OFFER_SRT", "") != "off", "led": led_of(s),
                    "tally": s.get("TALLY", ""), "cec_adapter": s.get("CEC", ""), "remote": s.get("REMOTE", ""),
                    "remote_device": s.get("REMOTE_DEVICE") or "android"})
    for i in out:
        st = read_kv("%s/in%d.status" % (RUN_DIR, i["slot"])) if i["slot"] else {}
        i["state"] = st.get("state", "") if i["enabled"] else "off"
        i["sdp"] = bool(i["slot"] and i["enabled"] and i["codec"] == "rtp" and
                        os.path.exists("%s/in%d.sdp" % (RUN_DIR, i["slot"])))
        i["live_mode"] = st.get("mode", "")
        i["fps"] = st.get("fps", "")
        i["cam_fps"] = st.get("cam_fps", "")
        i["damaged"] = st.get("damaged", "0")
        i["audio"] = st.get("audio", "") if i["enabled"] else ""
        i["tally_problem"] = st.get("tally", "") if i["enabled"] else ""
        i["cec"] = st.get("cec", "") if i["enabled"] and i["remote"] else ""  # where its buttons go, how it goes
        i["picture"] = st.get("picture", "") if i["enabled"] else ""
    return out
