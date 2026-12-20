"""The mixer forms: its settings, and the control page's switches."""
import ipaddress

from .env import read_env, write_env
from .mixer import (MIX_SRC, mixer_bool, MIXER_DECK_ACTIONS, MIXER_FADES, MIXER_KEY_ACTIONS, mixer_keypads, MIXER_KEYS,
                    MIXER_NDI, mixer_num, MIXER_PREVIEW_FPS, MIXER_PROGRAM_FPS, MIXER_ROLES, MIXER_THUMB_FPS)
from .mixer_apply import check_mixer_source, mixer_apply
from .outputs import outputs
from .overlay import check_overlay
from .util import later, log, run


def act_mixer(form):
    """Mixer mode's settings: on/off, the sources, the overlay, each output's role. Restarts the player."""
    outs = [o["n"] for o in outputs()]
    on = form.get("on") == "1"
    updates = {"PINDI_MIXER": "1" if on else ""}
    used = 0
    for k in range(1, MIX_SRC + 1):
        stream = form.get("src%d" % k, "").strip()
        ip = form.get("src%d_ip" % k, "").strip()
        label = form.get("src%d_label" % k, "").strip()
        err = check_mixer_source(stream, ip, label, k)
        if err:
            return ("err", err)
        if ip:
            ip = str(ipaddress.IPv4Address(ip))
        used += bool(stream)
        updates.update({"PINDI_MIXER_SRC%d" % k: stream, "PINDI_MIXER_SRC%d_IP" % k: ip if stream else "",
                        "PINDI_MIXER_SRC%d_LABEL" % k: label if stream else ""})
    ovl, ovl_ip = form.get("overlay", "").strip(), form.get("overlay_ip", "").strip()
    err = check_overlay(ovl, ovl_ip, "overlay")
    if err:
        return ("err", err)
    updates.update({"PINDI_MIXER_OVERLAY": ovl, "PINDI_MIXER_OVERLAY_IP": ovl_ip if ovl else ""})
    fade = mixer_num(form.get("fade_ms", "1000"))
    if fade not in MIXER_FADES:
        return ("err", "Invalid crossfade length.")
    updates["PINDI_MIXER_FADE_MS"] = "" if fade == 1000 else str(fade)
    pfps, tfps = mixer_num(form.get("preview_fps", "30")), mixer_num(form.get("thumb_fps", "15"))
    if pfps not in dict(MIXER_PREVIEW_FPS) or tfps not in dict(MIXER_THUMB_FPS):
        return ("err", "Invalid frame rate.")
    updates["PINDI_MIXER_PREVIEW_FPS"] = "" if pfps == 30 else str(pfps)
    updates["PINDI_MIXER_THUMB_FPS"] = "" if tfps == 15 else str(tfps)
    gfps = mixer_num(form.get("program_fps", "0"))
    if gfps not in dict(MIXER_PROGRAM_FPS):
        return ("err", "Invalid frame rate.")
    updates["PINDI_MIXER_PROGRAM_FPS"] = "" if gfps == 0 else str(gfps)
    updates["PINDI_MIXER_NDI_PROGRAM_FPS"] = ""  # its first name
    updates["PINDI_MIXER_KEYBOARD"] = "" if form.get("keyboard") == "1" else "0"
    used_by = {}
    for action, name, default in MIXER_KEY_ACTIONS:
        key = form.get("key_" + action, default).strip().lower()
        if key and key not in MIXER_KEYS:
            return ("err", "Unknown key for %s: click its field and press the key." % name)
        if key in used_by:
            return ("err", "The key %s is set for both %s and %s." % (key.capitalize(), used_by[key], name))
        if key:
            used_by[key] = name
        updates["PINDI_MIXER_KEY_" + action.upper()] = "" if key == default else key or "none"
    for pad in mixer_keypads():
        names = ["deck_%s_%d" % (pad["id"], i) for i in range(len(pad["default"]))]
        if not all(n in form for n in names):  # not on the page that was sent: its layout stays
            continue
        keys = pad["default"] if form.get("deck_%s_default" % pad["id"]) == "1" else [form[n].strip() for n in names]
        if not all(k in dict(MIXER_DECK_ACTIONS) for k in keys):
            return ("err", "Unknown function for a key of the keypad.")
        updates[pad["setting"]] = "" if keys == pad["default"] else ",".join(keys)
    ndi_on = []
    for k, name in MIXER_NDI:
        updates["PINDI_MIXER_NDI_" + name] = "" if form.get("ndi_" + k) == "1" else "0"
        if form.get("ndi_" + k) == "1":
            ndi_on.append(name)
    roles = {}
    for n in outs:
        role = form.get("role%d" % n, "")
        if role not in dict(MIXER_ROLES):
            return ("err", "Invalid mixer role for output %d." % n)
        roles[n] = role
        updates["PINDI_OUT%d_MIXER" % n] = role
        if on and role:  # a disabled output shows nothing, mixer or not: a role switches it on
            updates["PINDI_OUT%d_ENABLED" % n] = ""
    if on and not used:
        return ("err", "Set up at least one source for the mixer (or switch mixer mode off).")
    if on and not any(roles.values()) and not ndi_on:
        return ("err", "Give at least one output a mixer role (program, preview or multiview), or send an NDI "
                       "output.")
    before = read_env()
    write_env(updates)
    if before == read_env():
        return ("ok", "Mixer: nothing changed.")
    later(0.5, run, "systemctl", "restart", "pindi.service")
    if not on:
        log("mixer: off")
        return ("ok", "Mixer mode off: every output plays its own stream again. The player is restarting.")
    shows = ["output %d shows the %s" % (n, r) for n, r in roles.items() if r]
    if ndi_on:
        shows.append("NDI output%s %s" % ("" if len(ndi_on) == 1 else "s", ", ".join(ndi_on)))
    log("mixer: on, %d source%s, %s" % (used, "" if used == 1 else "s", ", ".join(shows)))
    return ("ok", "Mixer saved: %d source%s, %s. The player is restarting; what was on air stays on air." % (
        used, "" if used == 1 else "s", ", ".join(shows)))


def act_mixer_set(form):
    """The control page: preview, program, cut, overlay (see mixer_apply). Answered with the state, as JSON."""
    code, result = mixer_apply(form)
    if code == 200:
        log("mixer: program %d, preview %d, overlay %s%s%s" % (
            result["program"], result["preview"], "on" if result["overlay"] else "off",
            ", by crossfade" if mixer_bool(form.get("auto") or False) else "", ", BLANK" if result["blank"] else "")
            + (", FROZEN" if result["freeze"] else ""))
    return {"json": result, "code": code}
