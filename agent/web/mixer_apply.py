"""Changing the mixer's settings, and checking a source name for it."""
import ipaddress
import os

from .mixer import mixer_bool, mixer_config, MIXER_CTL, mixer_kv, mixer_lock, mixer_num, MIXER_STATE, mixer_state
from .util import read_text, valid_name, write_atomic


def mixer_apply(data):
    """Broker: a change to what the mixer shows. data: preview, program (source numbers), cut or auto (swap the
    two: at once, or by a crossfade), overlay and blank (true, false or "toggle"), applied in that order. Returns
    (code, result)."""
    cfg = mixer_config()
    ks = [s["k"] for s in cfg["sources"] if s["stream"]]
    if not (cfg["on"] and ks and (any(cfg["roles"].values()) or any(cfg["ndi"].values()))):
        return 409, {"error": "Mixer mode is off (or has no sources or outputs set up)."}
    with mixer_lock:
        cur = mixer_state(cfg)
        ctl = mixer_kv(read_text(MIXER_CTL))
        # What the player shows (it may have been changed on the Stream Deck), unless the last wish written is newer:
        # the player hasn't taken it yet.
        try:
            pending = not cur["player"] or os.stat(MIXER_CTL).st_mtime_ns >= os.stat(MIXER_STATE).st_mtime_ns
        except OSError:
            pending = True
        base = dict(cur)
        if pending:
            for key in ("program", "preview"):
                if mixer_num(ctl.get(key)) in ks:
                    base[key] = mixer_num(ctl.get(key))
            for key in ("overlay", "blank", "freeze"):
                if key in ctl:
                    base[key] = ctl[key].strip() == "1"
        program, preview, overlay, blank = base["program"], base["preview"], base["overlay"], base["blank"]
        freeze = base["freeze"]
        trans = mixer_num(ctl.get("trans"))
        for key in ("preview", "program"):
            if key in data and data[key] not in (None, ""):
                k = mixer_num(data[key])
                if k not in ks:
                    return 400, {"error": "%s: no source %s is set up (sources: %s)." % (
                        key, data[key], ", ".join(str(x) for x in ks))}
                if key == "preview":
                    preview = k
                else:
                    program = k
        try:
            cut = mixer_bool(data.get("cut", False))
            auto = mixer_bool(data.get("auto", False))
            g = data.get("overlay")
            if g is not None and g != "":
                overlay = not overlay if str(g).lower() == "toggle" else mixer_bool(g)
            b = data.get("blank")
            if b is not None and b != "":
                blank_was = blank
                blank = not blank if str(b).lower() == "toggle" else mixer_bool(b)
                if blank and not blank_was:
                    freeze = False  # BLANK ends a freeze (as in the player)
            z = data.get("freeze")
            if z is not None and z != "":
                freeze = not freeze if str(z).lower() == "toggle" else mixer_bool(z)
        except ValueError:
            return 400, {"error": "cut, auto, overlay, blank and freeze must be true or false (overlay, blank and "
                                  "freeze may also be \"toggle\")."}
        if cut or auto:
            program, preview = preview, program
            freeze = False  # a new program ends a freeze
        if auto:
            trans += 1  # a new number: the player crossfades to this program
        if program != base["program"]:
            freeze = False
        write_atomic(MIXER_CTL, "program=%d\npreview=%d\noverlay=%d\nblank=%d\nfreeze=%d\ntrans=%d\n" % (
            program, preview, 1 if overlay else 0, 1 if blank else 0, 1 if freeze else 0, trans))
    return 200, {"ok": True, "program": program, "preview": preview, "overlay": overlay, "blank": blank,
                 "freeze": freeze}


def check_mixer_source(stream, ip, label, k):
    """An error message for mixer source k (an NDI stream), or None."""
    if not stream:
        return "Source %d: a source IP or label needs its stream name too." % k if ip or label else None
    if not valid_name(stream) or len(stream) > 159:
        return "Source %d: invalid stream name." % k
    if stream.lower().startswith(("rtp://", "srt://")):
        return "Source %d: mixer sources are NDI streams." % k
    if label and (not valid_name(label) or len(label) > 40):
        return "Source %d: the label may have at most 40 characters." % k
    if ip:
        try:
            ipaddress.IPv4Address(ip)
        except ValueError:
            return "Source %d: the source IP must be an IPv4 address, or empty for any host." % k
    return None
