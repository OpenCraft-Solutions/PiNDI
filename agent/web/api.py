"""The HTTP API: its token, the status it reports and the changes it accepts."""
import ipaddress
import os
import re
import secrets

from .config import ENV_FILE, RUN_DIR
from .device import api_settings
from .env import read_env, write_env
from .guard_store import guard_base, guard_lock
from .health import health, metrics, version
from .hostname import device_name, ndi_host_name
from .inputs import configured_inputs
from .mixer import mixer_state
from .mixer_apply import mixer_apply
from .network import live_network
from .output_settings import default_in_stream, default_out_stream, out_setting
from .outputs import outputs
from .overlay import overlay_status, visible_sources
from .recording import recording
from .services import restart_media
from .streams import check_stream, port_clash, srt_shown
from .switches import act_identify, set_power, write_switch
from .traffic import TRAFFIC
from .update import act_update, update_state
from .util import later, log, MODEL, read_kv, read_text, run, SERIAL, write_atomic


API_TOKEN_FILE = "/etc/pindi/api-token"


# Raised when the API gains something clients may check for (all still under /api/v1/, nothing removed):
# 2 = metrics and update state in the status, reboot, update, update log, thumbnails, token from a sign-in.
# 3 = shutdown.
# 4 = H.264 RTP and SRT: rtp:// and srt:// output streams, the inputs' codec, RTP destination and SRT address,
#     their SDP files.
# 5 = overlays: each output's "overlay" (stream, source_ip, state, source, video).
# 6 = mixer: POST /api/v1/mixer (preview, program, cut, overlay), "mixer" in the status.
# 7 = device settings (GET/POST /api/v1/settings), a web session (POST /api/v1/session).
# 8 = screens on and off: POST /api/v1/display, each output's display "power".
API_VERSION = 8


def api_token(create=True):
    token = read_text(API_TOKEN_FILE).strip()
    if not token and create:
        token = secrets.token_urlsafe(24)
        os.makedirs(os.path.dirname(API_TOKEN_FILE), exist_ok=True)
        write_atomic(API_TOKEN_FILE, token + "\n", 0o600)
    return token


def api_status():
    """Machine-readable state, for control systems."""
    hl, hw = health()
    outs = []
    for o in outputs():
        outs.append({k: o[k] for k in ("n", "connector", "enabled", "state", "target", "source", "video",
                                        "format", "audio", "latency", "stream", "source_ip", "backup")})
        outs[-1]["stream"] = srt_shown(o["stream"])  # an SRT passphrase isn't given out
        outs[-1]["display"] = {"link": o["link"], "mode": o["mode"], "power": o["power"]}
        ov = overlay_status(o["n"]) if o["overlay"] and o["enabled"] else {"state": "", "source": "", "video": ""}
        outs[-1]["overlay"] = {"stream": o["overlay"], "source_ip": o["overlay_ip"], **ov}
    # Configured inputs and their status files only: no device enumeration (control systems poll this).
    ins = []
    for slot, conf in sorted(configured_inputs(read_env()).items()):
        enabled = conf.get("ENABLED") == "1"
        st = read_kv("%s/in%d.status" % (RUN_DIR, slot)) if enabled else {}
        ins.append({"slot": slot, "device": conf["DEVICE"], "present": os.path.exists(conf["DEVICE"]),
                    "enabled": enabled, "name": conf.get("NAME") or default_in_stream(slot),
                    "state": st.get("state", "starting") if enabled else "off", "mode": st.get("mode", ""),
                    "fps": st.get("fps", ""), "audio": st.get("audio", ""),
                    "on_air": "ON AIR" in st.get("state", ""), "codec": conf.get("CODEC") or "speedhq",
                    "rtp_dest": conf.get("RTP_DEST", "") if conf.get("CODEC") == "rtp" else "",
                    "srt_url": srt_shown(conf.get("SRT_URL", "")) if conf.get("CODEC") == "srt" else ""})
    rec = recording()
    drive = rec["drive"]
    recording_info = {
        "enabled": rec["on"], "available": rec["encoder"], "state": rec["state"],
        "drive": {"model": drive.get("model", ""), "label": drive.get("label", ""), "filesystem": drive.get("type", ""),
                  "size": int(drive.get("size") or 0), "free": rec["free"]} if drive else None,
        "inputs": [{k: i[k] for k in ("slot", "name", "record", "state", "file", "bytes", "seconds")}
                   for i in rec["inputs"]]}
    return {"api_version": API_VERSION,
            "device": {"name": device_name(), "ndi_name": ndi_host_name(), "serial": SERIAL, "model": MODEL,
                       "version": version(), "ip": live_network()["address"], "health": hl, "power": hw,
                       "network": TRAFFIC.text(), "metrics": metrics(), "update": update_state()},
            "outputs": outs, "inputs": ins, "sources": visible_sources(), "recording": recording_info,
            "mixer": mixer_state()}


def set_source(n, data, who):
    """Switch output n live to data's stream, source_ip and backup (those left out stay as they are):
    (code, result). The API and the web page's Show picker both come here. who: for the log."""
    if n not in [o["n"] for o in outputs()]:
        return 404, {"error": "unknown output"}
    with guard_lock():
        # Fields left out keep their value - from the verified settings, never a damaged file.
        base = read_env(guard_base(ENV_FILE))
        stream = str(data.get("stream", out_setting(base, n, "STREAM"))).strip()
        source_ip = str(data.get("source_ip", out_setting(base, n, "SOURCE_IP"))).strip()
        backup = str(data.get("backup", out_setting(base, n, "BACKUP_STREAM"))).strip()
        err = check_stream(stream) or check_stream(backup, backup=True)
        if err:
            return 400, {"error": err}
        if source_ip:
            try:
                source_ip = str(ipaddress.IPv4Address(source_ip))
            except ValueError:
                return 400, {"error": "source_ip must be an IPv4 address or empty"}
        err = port_clash(base, n, stream, source_ip)
        if err:
            return 400, {"error": err}
        keys = {"PINDI_OUT%d_STREAM" % n: "" if stream == default_out_stream(n) else stream,
                "PINDI_OUT%d_SOURCE_IP" % n: source_ip, "PINDI_OUT%d_BACKUP_STREAM" % n: backup}
        if n == 1:
            keys.update({"PINDI_STREAM": "", "PINDI_SOURCE_IP": ""})
        write_env(keys)
    write_switch(n, keys["PINDI_OUT%d_STREAM" % n], source_ip, backup)
    log("%s: output %d -> %s from %s" % (who, n, srt_shown(stream) or default_out_stream(n), source_ip or "any"))
    return 200, {"ok": True, "output": n, "stream": stream or default_out_stream(n), "source_ip": source_ip,
                 "backup": backup}


def api_post(path, data):
    """(code, result) for POST /api/v1/..."""
    m = re.match(r"^/api/v1/outputs/(\d+)/source$", path)
    if m:
        return set_source(int(m.group(1)), data, "api")
    if path == "/api/v1/settings":
        code, result = api_settings(data)
        if code == 200:
            log("api: device settings changed (%s)" % ", ".join(sorted(data)))
        return code, result
    if path == "/api/v1/mixer":
        code, result = mixer_apply(data)
        if code == 200:
            log("api: mixer program %d, preview %d, overlay %s" % (result["program"], result["preview"],
                                                                     "on" if result["overlay"] else "off"))
        return code, result
    if path == "/api/v1/identify":
        try:
            n = int(data.get("output", 0))
        except (TypeError, ValueError):
            return 400, {"error": "output must be a number (0 = all)"}
        kind, msg = act_identify({"n": str(n)})
        return (200 if kind == "ok" else 404), {"ok": kind == "ok", "message": msg}
    if path == "/api/v1/display":
        try:
            n = int(data.get("output", 0))
        except (TypeError, ValueError):
            return 400, {"error": "output must be a number (0 = all)"}
        if not isinstance(data.get("on"), bool):
            return 400, {"error": "on must be true or false"}
        return set_power(n, data["on"], "api")
    if path == "/api/v1/restart":
        later(0.5, restart_media)
        return 200, {"ok": True}
    if path == "/api/v1/reboot":
        log("api: reboot requested")
        later(1, run, "systemctl", "reboot")
        return 200, {"ok": True}
    if path == "/api/v1/shutdown":
        log("api: shutdown requested")
        later(1, run, "systemctl", "poweroff")
        return 200, {"ok": True}
    if path == "/api/v1/update":
        kind, msg = act_update(data)
        return (200 if kind == "ok" else 409 if update_state() == "running" else 400), {"ok": kind == "ok",
                                                                                        "message": msg}
    return 404, {"error": "unknown endpoint"}


def act_api_token():
    for f in (API_TOKEN_FILE, API_TOKEN_NOTE):
        try:
            os.remove(f)
        except OSError:
            pass
    api_token()
    log("api: new token generated")
    return ("ok", "A new API token was generated; the old one no longer works.")


API_TOKEN_NOTE = "/etc/pindi/api-token.note"
