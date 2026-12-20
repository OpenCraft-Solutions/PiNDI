"""Recording to a USB drive: the drive, what is recorded, starting and ejecting."""
import os
import re

from .config import RUN_DIR
from .encoders import h264_encoder
from .env import read_env, write_env
from .inputs import configured_inputs
from .output_settings import default_in_stream
from .util import later, log, read_kv, run, size_text


REC_MOUNT = "/media/pindi"


USB_STATE = "/run/pindi-usb/drive"  # written by pindi-usb (root) while a drive is mounted for recordings


def recording():
    """The drive (pindi-usb) and what each configured input records (pindi-recorder's status files)."""
    env = read_env()
    drive = read_kv(USB_STATE) if os.path.exists(USB_STATE) else {}
    st = read_kv(RUN_DIR + "/rec.status") if drive else {}
    on = env.get("PINDI_REC") != "0"
    enc = h264_encoder()
    if not enc:
        state = "not available: recording needs the hardware H.264 encoder of a Pi 3 or 4"
    elif not on:
        state = "off"
    elif not drive:
        state = "no USB drive: plug one in to record"
    else:
        state = st.get("state") or "starting"
    if drive:
        free, total = int(st.get("free") or 0), int(st.get("total") or drive.get("size") or 0)
        name = drive.get("model") or "USB drive"
        if drive.get("label"):
            name += " “%s”" % drive["label"]
        fs = {"vfat": "FAT32", "exfat": "exFAT", "ntfs": "NTFS"}.get(drive.get("type"), drive.get("type", ""))
        drive_text = "%s, %s%s" % (name, fs, ", %s free of %s" % (size_text(free), size_text(total)) if total else "")
    else:
        drive_text = "none"
    ins = []
    for slot, conf in sorted(configured_inputs(env).items()):
        enabled = conf.get("ENABLED") == "1"
        record = conf.get("RECORD") != "0"
        rs = read_kv("%s/in%d.rec" % (RUN_DIR, slot)) if drive and enabled and record and on else {}
        text = rs.get("state", "")
        if rs.get("file") and text.startswith("recording"):
            text += " · %s · %s" % (rs["file"], size_text(rs.get("bytes")))
            if rs.get("kbps") not in ("", "0"):
                text += " · %.1f Mbit/s" % (float(rs["kbps"]) / 1000)
        elif not enabled:
            text = "not recorded: the input is switched off"
        elif not record:
            text = "not recorded"
        elif not text:
            text = state if not drive or not on else "starting"
        ins.append({"slot": slot, "name": conf.get("NAME") or default_in_stream(slot), "enabled": enabled,
                    "record": record, "state": text, "file": rs.get("file", ""), "bytes": int(rs.get("bytes") or 0),
                    "seconds": int(rs.get("seconds") or 0)})
    return {"on": on, "kbps": env.get("PINDI_REC_KBPS", ""), "encoder": enc, "drive": drive, "drive_text": drive_text,
            "state": state, "free": int(st.get("free") or 0) if drive else 0, "inputs": ins}


def restart_recorder():
    """The recorder reads its settings at start: started again while a drive is mounted."""
    if os.path.exists(USB_STATE):
        run("systemctl", "restart", "pindi-recorder.service")


def act_recording(form):
    on = form.get("on") == "1"
    kbps = form.get("kbps", "").strip()
    if kbps and not (kbps.isdigit() and 2000 <= int(kbps) <= 25000):
        return ("err", "The bit rate must be between 2000 and 25000 kbit/s, or empty for automatic.")
    updates = {"PINDI_REC": "" if on else "0", "PINDI_REC_KBPS": kbps}
    for slot in configured_inputs(read_env()):
        updates["PINDI_IN%d_RECORD" % slot] = "" if form.get("rec_%d" % slot) == "1" else "0"
    write_env(updates)
    log("recording: %s%s" % ("on" if on else "off", ", %s kbit/s" % kbps if kbps else ""))
    later(0.5, restart_recorder)
    if not on:
        return ("ok", "Recording is off.")
    return ("ok", "Recording settings saved. %s" % (
        "Recording starts again with them in a moment." if os.path.exists(USB_STATE) else
        "Recording starts when a USB drive is plugged in."))


def act_eject():
    dev = read_kv(USB_STATE).get("device", "")
    m = re.match(r"^/dev/([a-z0-9]+)$", dev)
    if not m:
        return ("err", "No USB drive is in use for recordings.")
    log("recording: eject %s requested" % dev)
    # pindi-usb@<partition>.service stops the recorder (the files are closed and synced) and unmounts. Through
    # systemd: this broker has a mount namespace of its own (PrivateTmp), an unmount here would not reach the system.
    r = run("systemctl", "stop", "pindi-usb@%s.service" % m.group(1))
    if os.path.exists(USB_STATE):
        return ("err", "The drive could not be unmounted: %s" % (r.stderr.strip() or "see the log"))
    return ("ok", "Recording stopped and the drive unmounted: it can be unplugged now. Recording starts again "
                  "when a drive is plugged in.")
