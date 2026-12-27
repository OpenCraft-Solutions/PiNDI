"""The display output form: its settings and live switches."""
import ipaddress
import re

from .choices import (audio_choices, BANDWIDTHS, BRIGHTNESSES, LEGACY_OUT1, MIRRORS, PACINGS, ROTATIONS, STANDBYS,
                      VIAS)
from .env import read_env, write_env
from .output_settings import default_out_stream, out_setting
from .outputs import outputs
from .overlay import check_overlay
from .streams import check_stream, port_clash, srt_shown
from .switches import write_switch
from .util import FormError, later, log, run

KEYS = ("ENABLED", "STREAM", "SOURCE_IP", "ROTATE", "MIRROR", "BANDWIDTH", "MODE", "AUDIO", "AUDIO_DELAY_MS",
        "BACKUP_STREAM", "STANDBY_MIN", "CEC", "CEC_REMOTE", "CEC_FORWARD", "BRIGHTNESS", "PACING", "OVERLAY",
        "OVERLAY_SOURCE_IP", "VIA", "LOW_DELAY")


def act_output(form):
    try:
        n = int(form.get("n", ""))
    except ValueError:
        return ("err", "Unknown output.")
    if n not in [o["n"] for o in outputs()]:
        return ("err", "Unknown output.")
    updates = {"PINDI_OUT%d_%s" % (n, k): "" for k in KEYS}
    if n == 1:  # settings from before multi-output support
        updates.update({"PINDI_" + k: "" for k in LEGACY_OUT1})
    if not form.get("reset"):
        try:
            updates.update(output_settings(form, n))
        except FormError as e:
            return ("err", str(e))
    return apply_output(n, updates)


def act_output_source(form, user):
    """The Show picker on an output's card: another source, live (nothing else changes, nothing restarts)."""
    try:
        n = int(form.get("n", ""))
    except ValueError:
        return ("err", "Unknown output.")
    ip, sep, stream = form.get("pick", "").partition("\t")  # "<source IP>\t<stream>"
    if not sep or not stream.strip():
        return ("err", "Choose a source to show.")
    from .api import set_source  # (here: api imports a lot)
    code, result = set_source(n, {"stream": stream.strip(), "source_ip": ip.strip()}, "web (%s)" % user)
    if code != 200:
        return ("err", "Output %d: %s" % (n, result["error"]))
    return ("ok", "Output %d is switching to %s%s." % (n, srt_shown(result["stream"]),
                                                       " from " + result["source_ip"] if result["source_ip"] else ""))


def output_settings(form, n):
    """Output n's settings from the form, as /etc/default/pindi keys (defaults empty). FormError if one is wrong."""
    enabled = form.get("enabled") == "1"
    stream = form.get("stream", "").strip()
    source_ip = form.get("source_ip", "").strip()
    rotate, mirror = form.get("rotate", "0"), form.get("mirror", "none")
    bandwidth = form.get("bandwidth", "highest")
    standby = form.get("standby", "0")
    if standby not in dict(STANDBYS):
        raise FormError("Invalid display-off setting.")
    audio = form.get("audio", "hdmi")
    if audio not in dict(audio_choices()):
        raise FormError("Invalid audio output.")
    try:
        audio_delay = int(form.get("audio_delay") or 80)
    except ValueError:
        raise FormError("The audio delay must be a number of milliseconds.") from None
    if not 20 <= audio_delay <= 1000:
        raise FormError("The audio delay must be between 20 and 1000 ms.")
    mode = form.get("display_mode", "")
    if mode and not re.match(r"^\d{3,4}x\d{3,4}@\d{2,3}$", mode):
        raise FormError("Invalid display mode.")
    backup = form.get("backup", "").strip()
    overlay, overlay_ip = form.get("overlay", "").strip(), form.get("overlay_ip", "").strip()
    err = check_stream(stream) or check_stream(backup, backup=True) or check_overlay(overlay, overlay_ip)
    if err:
        raise FormError(err)
    if source_ip:
        try:
            source_ip = str(ipaddress.IPv4Address(source_ip))
        except ValueError:
            raise FormError("Source IP must be an IPv4 address, or empty for any host.") from None
    err = enabled and port_clash(read_env(), n, stream, source_ip)
    if err:
        raise FormError(err)
    brightness = form.get("brightness", "0")
    pacing = form.get("pacing", "fast")
    via = form.get("via", "auto")
    if via not in dict(VIAS):
        raise FormError("Invalid choice for streams from other PiNDIs.")
    if (rotate not in dict(ROTATIONS) or mirror not in dict(MIRRORS) or bandwidth not in dict(BANDWIDTHS) or
            brightness not in dict(BRIGHTNESSES) or pacing not in dict(PACINGS)):
        raise FormError("Invalid display setting.")
    return {
        "PINDI_OUT%d_ENABLED" % n: "" if enabled else "0",
        "PINDI_OUT%d_STREAM" % n: "" if stream == default_out_stream(n) else stream,
        "PINDI_OUT%d_SOURCE_IP" % n: source_ip,
        "PINDI_OUT%d_ROTATE" % n: "" if rotate == "0" else rotate,
        "PINDI_OUT%d_MIRROR" % n: "" if mirror == "none" else mirror,
        "PINDI_OUT%d_BRIGHTNESS" % n: "" if brightness == "0" else brightness,
        "PINDI_OUT%d_PACING" % n: "" if pacing == "fast" else pacing,
        "PINDI_OUT%d_VIA" % n: "" if via == "auto" else via,
        "PINDI_OUT%d_LOW_DELAY" % n: "1" if form.get("low_delay") == "1" else "",
        # Stored as chosen: not left to the shared PINDI_BANDWIDTH default (other outputs keep theirs).
        "PINDI_OUT%d_BANDWIDTH" % n: bandwidth,
        "PINDI_OUT%d_MODE" % n: mode,
        "PINDI_OUT%d_BACKUP_STREAM" % n: backup,
        "PINDI_OUT%d_OVERLAY" % n: overlay,
        "PINDI_OUT%d_OVERLAY_SOURCE_IP" % n: overlay_ip if overlay else "",
        "PINDI_OUT%d_STANDBY_MIN" % n: "" if standby == "0" else standby,
        "PINDI_OUT%d_CEC" % n: "1" if form.get("cec") == "1" else "",
        "PINDI_OUT%d_CEC_REMOTE" % n: "1" if form.get("cec_remote") == "1" else "",
        "PINDI_OUT%d_CEC_FORWARD" % n: "0" if form.get("cec_forward") == "0" else "",
        "PINDI_OUT%d_AUDIO" % n: "" if audio == "hdmi" else audio,
        "PINDI_OUT%d_AUDIO_DELAY_MS" % n: "" if audio_delay == 80 else str(audio_delay),
    }


def apply_output(n, updates):
    """Write output n's settings; then switch it live if only its source changed, else restart the player."""
    before = read_env()
    write_env(updates)
    after = read_env()
    source_keys = {"PINDI_OUT%d_%s" % (n, k) for k in ("STREAM", "SOURCE_IP", "BACKUP_STREAM")}
    if n == 1:
        source_keys |= {"PINDI_STREAM", "PINDI_SOURCE_IP"}
    changed = {k for k in set(before) | set(after) if before.get(k) != after.get(k)}

    def bandwidth_of(env):
        return out_setting(env, n, "BANDWIDTH", env.get("PINDI_BANDWIDTH") or "highest").lower()
    if bandwidth_of(before) == bandwidth_of(after):  # e.g. an inherited default now stored: no restart for it
        changed.discard("PINDI_OUT%d_BANDWIDTH" % n)
    o = next(o for o in outputs() if o["n"] == n)
    if changed and changed <= source_keys and o["enabled"] and o["state"] != "player not running":
        # Only the source changed: switch live, without restarting the player.
        write_switch(n, o["stream"], o["source_ip"], o["backup"])
        shown = srt_shown(o["stream"]) or default_out_stream(n)
        log("output %d: switching to %s from %s" % (n, shown, o["source_ip"] or "any"))
        return ("ok", "Output %d is switching to %s%s." % (
            n, shown, " from " + o["source_ip"] if o["source_ip"] else ""))
    if not changed:
        return ("ok", "Output %d: nothing changed." % n)
    later(0.5, run, "systemctl", "restart", "pindi.service")
    if not o["enabled"]:
        log("output %d: disabled" % n)
        return ("ok", "Output %d disabled. The player is restarting." % n)
    shown = srt_shown(o["stream"]) or default_out_stream(n)
    log("output %d: stream=%s ip=%s rotate=%s mirror=%s bandwidth=%s" % (
        n, shown, o["source_ip"] or "any", o["rotate"], o["mirror"], o["bandwidth"]))
    return ("ok", "Output %d saved: %s from %s, rotation %s°, mirror %s, %s. The player is restarting." % (
        n, shown, o["source_ip"] or "any host", o["rotate"], o["mirror"],
        dict(BANDWIDTHS)[o["bandwidth"]].lower()))
