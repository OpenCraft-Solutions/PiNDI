"""Display outputs: what each shows and its status, as the player reports it."""
import re
import time

from .clock import clock_synced
from .config import RUN_DIR
from .env import read_env
from .health import ndi_info
from .output_settings import default_out_stream, out_setting, via_of
from .overlay import overlay_text
from .util import read_kv, read_text, run


def shown_text(n):
    """Frames per second that actually reached the screen (5 s average, from out<n>.latency)."""
    fps = read_kv("%s/out%d.latency" % (RUN_DIR, n)).get("fps")
    return "%.2f fps on screen" % float(fps) if fps else ""


def latency_text(n):
    """Human summary of /run/pindi/out<n>.latency (5 s averages of frames that reached the screen)."""
    lat = read_kv("%s/out%d.latency" % (RUN_DIR, n))
    if "pi_avg" not in lat:
        return ""
    pi = "%.0f ms on this Pi" % float(lat["pi_avg"])
    if "total_avg" not in lat:
        return pi + " (sender gives no timestamp)"
    total = float(lat["total_avg"])
    if not -10000 < total < 10000:
        return pi + " (sender and Pi clocks disagree)"
    if total < float(lat["pi_avg"]):
        # Impossible unless the sender's clock runs ahead of this Pi's.
        return pi + (" – sender → screen not measurable: the sender's clock is at least %.0f ms ahead "
                     "of this Pi's. Sync the sender's clock (Windows: w32tm /resync)." %
                     (float(lat["pi_avg"]) - total))
    text = "%.0f ms sender → screen (%.0f–%.0f), of which %s" % (
        total, float(lat["total_min"]), float(lat["total_max"]), pi)
    if not clock_synced():
        text += " – Pi clock not NTP-synced, sender figure approximate"
    return text


_player = {"t": 0, "ok": False}


def player_running():
    """systemctl is-active pindi, cached for 2 s (the status poll asks for it every 3 s per browser)."""
    if time.time() - _player["t"] > 2:
        _player["ok"] = run("systemctl", "is-active", "pindi.service").stdout.strip() == "active"
        _player["t"] = time.time()
    return _player["ok"]


def outputs():
    """Display outputs as detected by the player, with their settings and live status."""
    env = read_env()
    running = player_running()
    hx = ndi_info()["hx_receive"]
    out = []
    for line in read_text(RUN_DIR + "/outputs").splitlines():
        parts = line.split("\t")
        if len(parts) < 3 or not parts[0].isdigit():
            continue
        n = int(parts[0])
        st = read_kv("%s/out%d.status" % (RUN_DIR, n))
        if not running:
            st["state"] = "player not running"
        modes = [m for m in read_text("%s/out%d.modes" % (RUN_DIR, n)).split() if re.match(r"^\d+x\d+@\d+\*?$", m)]
        bandwidth = out_setting(env, n, "BANDWIDTH", env.get("PINDI_BANDWIDTH") or "highest").lower()
        fmt = ""
        if running and st.get("state", "").startswith("playing"):
            # Without the HX decoder the SDK can only have negotiated SpeedHQ with the sender. With it,
            # the player checks the codec once per stream (out<n>.codec).
            codec = read_kv("%s/out%d.codec" % (RUN_DIR, n))
            src = st.get("source", "").lower()
            if src.endswith("(h.264 over srt)"):  # a PiNDI sender's offer, taken instead of its NDI stream
                fmt = "H.264 over SRT (from a PiNDI sender)"
            elif src.startswith("rtp://") or src.startswith("srt://"):
                kind = "H.264 RTP" if src.startswith("rtp://") else "H.264 SRT"
                fmt = codec.get("codec", kind) if codec.get("source") == st.get("source") else kind
            elif not hx:
                fmt = "Full NDI (SpeedHQ)"
            elif codec.get("source") == st.get("source") and codec.get("codec"):
                fmt = codec["codec"]
            else:
                fmt = "Full NDI or NDI|HX (checking...)"
            if bandwidth == "lowest" and "over SRT" not in fmt:
                fmt += ", low-bandwidth preview"
        out.append({
            "n": n, "connector": parts[1], "link": parts[2], "mode": parts[3] if len(parts) > 3 else "",
            "power": "off" if len(parts) > 4 and parts[4] == "off" else "on",
            "enabled": out_setting(env, n, "ENABLED", "1") != "0",
            "stream": out_setting(env, n, "STREAM"), "source_ip": out_setting(env, n, "SOURCE_IP"),
            "backup": out_setting(env, n, "BACKUP_STREAM"),
            "overlay": out_setting(env, n, "OVERLAY"), "overlay_ip": out_setting(env, n, "OVERLAY_SOURCE_IP"),
            "overlay_state": overlay_text(n) if running and out_setting(env, n, "OVERLAY") else "",
            "standby": out_setting(env, n, "STANDBY_MIN", "0"),
            "cec": out_setting(env, n, "CEC", "0") == "1",
            "cec_remote": out_setting(env, n, "CEC_REMOTE", "0") == "1",
            "cec_forward": out_setting(env, n, "CEC_FORWARD", "1") != "0",
            "rotate": out_setting(env, n, "ROTATE", "0"), "mirror": out_setting(env, n, "MIRROR", "none"),
            "brightness": out_setting(env, n, "BRIGHTNESS", "0"),
            "pacing": out_setting(env, n, "PACING", "fast"),
            "via": via_of(env, n),
            "low_delay": out_setting(env, n, "LOW_DELAY", "0") == "1",
            "bandwidth": "lowest" if bandwidth == "lowest" else "highest", "format": fmt,
            "mode_setting": out_setting(env, n, "MODE"),
            "audio_out": out_setting(env, n, "AUDIO", "hdmi").lower(),
            "audio_delay": out_setting(env, n, "AUDIO_DELAY_MS", "80"),
            "audio": read_text("%s/out%d.audio" % (RUN_DIR, n)).strip()
            if running and st.get("state", "").startswith("playing") else "",
            "modes": [m.rstrip("*") for m in modes],
            "preferred_mode": next((m.rstrip("*") for m in modes if m.endswith("*")), ""),
            "state": st.get("state", "-"), "target": st.get("target", default_out_stream(n)),
            "source": st.get("source", ""), "video": st.get("video", ""),
            "latency": latency_text(n) if running and st.get("state", "").startswith("playing") else "",
            "shown": shown_text(n) if running and st.get("state", "").startswith("playing") else "",
        })
    return out
