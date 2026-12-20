"""The mixer (switcher): its settings and its state."""
import re
import threading

from .config import CTL_DIR, RUN_DIR
from .env import read_env
from .outputs import player_running
from .util import read_text


# PINDI_MIXER=1: the device switches between up to MIX_SRC NDI sources; each output's role (PINDI_OUT<n>_MIXER) says
# whether it shows the program, the preview or the multiview. The broker writes the wanted state to CTL_DIR/mixer
# ("program=", "preview=", "overlay=", "blank=", "trans="), the player applies it and writes what it reached to RUN_DIR/mixer. A cut is
# a swap of program and preview, done here: the player only applies states.
MIX_SRC = 10


MIXER_NDI = (("program", "PROGRAM"), ("preview", "PREVIEW"), ("multiview", "MULTIVIEW"))  # its NDI outputs


MIXER_FADES = (500, 750, 1000, 1500, 2000, 3000)  # the AUTO crossfade lengths offered (ms; PINDI_MIXER_FADE_MS)


# Pictures a second of the preview (PINDI_MIXER_PREVIEW_FPS; 0 = as received) and of the multiview's small views
# (PINDI_MIXER_THUMB_FPS): fewer, less work for the CPU.
MIXER_PREVIEW_FPS = ((0, "As received"), (30, "30"), (15, "15"))


MIXER_THUMB_FPS = ((30, "30"), (15, "15"), (10, "10"), (5, "5"))


MIXER_PROGRAM_FPS = ((0, "As received"), (30, "30"))  # the program: screens and NDI (PINDI_MIXER_PROGRAM_FPS)


MIXER_ROLES = [("", "Its own stream (not part of the mixer)"), ("program", "Mixer: program"),
               ("preview", "Mixer: preview"), ("multiview", "Mixer: multiview")]


# A keyboard plugged into the device: the keys' names (player/mix_keys.c's; from the browser's key codes, see keyName
# in static/), and each action's key unless set (PINDI_MIXER_KEY_<ACTION>; "none" = no key).
MIXER_KEYS = tuple("abcdefghijklmnopqrstuvwxyz0123456789") + tuple("f%d" % n for n in range(1, 13)) + (
    "escape", "pause", "space", "enter", "arrowup", "arrowdown", "arrowleft", "arrowright", "home", "end", "pageup", "pagedown", "insert",
    "minus", "equal", "comma", "period", "slash", "semicolon", "quote", "bracketleft", "bracketright", "backslash",
    "backquote", "numpadadd", "numpadsubtract", "numpadmultiply", "numpaddivide", "numpaddecimal")


MIXER_KEY_ACTIONS = (("cut", "Cut", "space"), ("auto", "Transition (AUTO)", "t"), ("overlay", "Overlay", "o"),
                     ("blank", "Blank", "b"), ("freeze", "Freeze", "f"),
                     ("lock", "Lock keyboard and keypad", "pause")) + tuple(
                         ("src%d" % k, "Preview source %d" % k, str(k % 10)) for k in range(1, MIX_SRC + 1))


# What a key of a Stream Deck-style keypad can do (player/deck_layout.c's names).
MIXER_DECK_ACTIONS = (("none", "Nothing"), ("overlay", "Overlay"), ("cut", "Cut"), ("auto", "Auto"), ("blank", "Blank"),
                      ("freeze", "Freeze")) + tuple(("src%d" % k, "Source %d" % k) for k in range(1, MIX_SRC + 1))


MIXER_CTL = CTL_DIR + "/mixer"


MIXER_STATE = RUN_DIR + "/mixer"


mixer_lock = threading.Lock()  # the broker's read, change, write of MIXER_CTL (several clients at once)


def mixer_keypads(env=None):
    """The keypad models the player knows (RUN_DIR/keypads, deck_thread.c): id, name, rows, cols, plugged in,
    default layout, the setting that changes it, and the layout in use (a function for each key, row by row)."""
    env = read_env() if env is None else env
    pads = []
    for line in read_text(RUN_DIR + "/keypads").splitlines():
        f = line.split("\t")
        if len(f) != 6 or not re.match(r"^[0-9A-F]{4}_[0-9A-F]{4}$", f[0]):
            continue
        rows, cols, default = mixer_num(f[2]), mixer_num(f[3]), f[5].split(",")
        if len(default) != rows * cols:
            continue
        setting = "PINDI_MIXER_DECK_" + f[0]
        keys = env.get(setting, "").lower().split(",")
        custom = len(keys) == len(default) and all(k in dict(MIXER_DECK_ACTIONS) for k in keys)
        pads.append({"id": f[0], "name": f[1], "rows": rows, "cols": cols, "plugged": f[4] == "1" and player_running(),
                     "setting": setting, "default": default, "custom": custom and keys != default,
                     "keys": keys if custom else default})
    return pads


def mixer_config(env=None):
    """Mixer mode's settings: on, sources (k, stream, ip, label), overlay stream and IP, each output's role."""
    env = read_env() if env is None else env
    srcs = []
    for k in range(1, MIX_SRC + 1):
        stream = env.get("PINDI_MIXER_SRC%d" % k, "")
        srcs.append({"k": k, "stream": stream, "ip": env.get("PINDI_MIXER_SRC%d_IP" % k, "") if stream else "",
                     "label": env.get("PINDI_MIXER_SRC%d_LABEL" % k, "") if stream else ""})
    roles = {}
    for key, val in env.items():
        m = re.match(r"^PINDI_OUT(\d+)_MIXER$", key)
        if m and val in dict(MIXER_ROLES):
            roles[int(m.group(1))] = val
    fade_ms = mixer_num(env.get("PINDI_MIXER_FADE_MS") or "1000")
    if fade_ms not in MIXER_FADES:
        fade_ms = 1000
    preview_fps = mixer_num(env.get("PINDI_MIXER_PREVIEW_FPS") or "30")
    if preview_fps not in dict(MIXER_PREVIEW_FPS):
        preview_fps = 30
    thumb_fps = mixer_num(env.get("PINDI_MIXER_THUMB_FPS") or "15")
    program_fps = mixer_num(env.get("PINDI_MIXER_PROGRAM_FPS") or env.get("PINDI_MIXER_NDI_PROGRAM_FPS") or "0")
    if program_fps not in dict(MIXER_PROGRAM_FPS):
        program_fps = 0
    if thumb_fps not in dict(MIXER_THUMB_FPS):
        thumb_fps = 15
    keys = {}
    for action, _, default in MIXER_KEY_ACTIONS:
        key = (env.get("PINDI_MIXER_KEY_" + action.upper()) or default).lower()
        keys[action] = key if key in MIXER_KEYS else ""
    return {"on": env.get("PINDI_MIXER") == "1", "sources": srcs, "overlay": env.get("PINDI_MIXER_OVERLAY", ""),
            "overlay_ip": env.get("PINDI_MIXER_OVERLAY_IP", "") if env.get("PINDI_MIXER_OVERLAY") else "",
            "fade_ms": fade_ms, "preview_fps": preview_fps, "thumb_fps": thumb_fps, "program_fps": program_fps,
            "roles": roles, "keyboard": env.get("PINDI_MIXER_KEYBOARD", "") != "0", "keys": keys,
            "ndi": {k: env.get("PINDI_MIXER_NDI_" + name, "") != "0" for k, name in MIXER_NDI}}


def mixer_label(s):
    return s["label"] or s["stream"]


def mixer_kv(text):
    st = {}
    for line in text.splitlines():
        k, sep, v = line.partition("=")
        if sep:
            st[k.strip()] = v
    return st


def mixer_num(v):
    try:
        return int(str(v).strip())
    except ValueError:
        return 0


def mixer_state(cfg=None):
    """What the mixer shows now: as the player last wrote it, else as last asked for. sources: each set-up source
    with its state (live, no video, connecting, on the network, not found) and video."""
    cfg = mixer_config() if cfg is None else cfg
    used = [s for s in cfg["sources"] if s["stream"]]
    running = player_running()
    st = mixer_kv(read_text(MIXER_STATE)) if running else {}
    ctl = mixer_kv(read_text(MIXER_CTL))
    ks = [s["k"] for s in used]
    program = mixer_num(st.get("program") or ctl.get("program"))
    preview = mixer_num(st.get("preview") or ctl.get("preview"))
    if program not in ks:
        program = ks[0] if ks else 0
    if preview not in ks:
        preview = ks[1] if len(ks) > 1 else program
    overlay = (st.get("overlay") or ctl.get("overlay") or "0").strip() == "1"
    blank = (st.get("blank") or ctl.get("blank") or "0").strip() == "1"
    freeze = (st.get("freeze") or ctl.get("freeze") or "0").strip() == "1"
    behind = st.get("behind", "0").strip() == "1"  # the Pi can't keep up: preview and multiview slowed down
    sources = []
    for s in used:
        state, _, video = st.get("src%d" % s["k"], "").partition("\t")
        sources.append({"source": s["k"], "stream": s["stream"], "source_ip": s["ip"], "label": mixer_label(s),
                        "state": state or ("player not running" if not running else "starting"), "video": video})
    roles = {n: r for n, r in cfg["roles"].items() if r}
    ndi = {k: mixer_num(st["ndi_" + k]) if "ndi_" + k in st else None for k, _ in MIXER_NDI if cfg["ndi"][k]}
    return {"on": cfg["on"] and bool(used) and (bool(roles) or bool(ndi)), "program": program, "preview": preview,
            "overlay": overlay, "overlay_stream": cfg["overlay"], "blank": blank, "freeze": freeze, "behind": behind,
            "sources": sources,
            "outputs": {str(n): r for n, r in sorted(roles.items())}, "ndi": ndi, "player": running}


def mixer_bool(v):
    if isinstance(v, bool):
        return v
    v = str(v).strip().lower()
    if v in ("1", "true", "on", "yes"):
        return True
    if v in ("0", "false", "off", "no", ""):
        return False
    raise ValueError(v)
