"""The outgoing streams form: an input's NDI, RTP or SRT stream and its camera settings."""
from .choices import ANTIFLICKERS, AUDIO_SYNCS, DEFLICKER_STRENGTHS, DEFLICKERS, OFFER_PORTS, RANGES, SHUTTERS
from .csi import csi_audio
from .encoders import CODECS, H264_CODECS, h264_encoder, hx_send_available, srt_available
from .env import read_env, write_env
from .inputs import configured_inputs, inputs
from .output_settings import default_in_stream, out_setting
from .remote_source import apply_bluetooth, remote_source
from .services import restart_sender
from .streams import own_ports, rtp_dest, srt_shown, srt_url
from .tally import I2S_PINS, led_settings, tally_address, tsl_port
from .util import FormError, later, log, valid_name

KEYS = ("ENABLED", "DEVICE", "NAME", "MODE", "AUDIO", "CODEC", "RANGE", "AUDIO_SYNC", "RTP_DEST", "SRT_URL", "KBPS",
        "ANTIFLICKER", "SHUTTER", "DEFLICKER", "DEFLICKER_STRENGTH", "OFFER_SRT",
        "LED_RED", "LED_GREEN", "LED_BLUE", "LED_COMMON", "TALLY", "CEC", "REMOTE", "REMOTE_DEVICE")


def act_outgoing(form):
    device = form.get("device", "")
    known = {i["id"]: i for i in inputs()}
    if device not in known:
        return ("err", "Unknown capture device.")
    inp = known[device]
    try:
        slot = int(form.get("slot", "0"))
    except ValueError:
        slot = 0
    if inp["slot"]:
        slot = inp["slot"]
    elif not 1 <= slot <= 8 or slot in configured_inputs(read_env()):
        return ("err", "No free slot for another outgoing stream.")
    keys = ["PINDI_IN%d_%s" % (slot, k) for k in KEYS]
    if form.get("remove"):
        write_env({k: "" for k in keys + ["PINDI_IN%d_RECORD" % slot]})
        msg = "Forgot %s." % inp["label"]
    else:
        try:
            msg = save_input(form, inp, slot, keys)
        except FormError as e:
            return ("err", str(e))
    log("outgoing: slot %d %s" % (slot, msg))
    later(0.5, restart_sender)
    later(0.5, apply_bluetooth)
    return ("ok", msg)


def save_input(form, inp, slot, keys):
    """Check the form and write the input's settings; what it will send. FormError if a value is wrong."""
    name = form.get("name", "").strip()
    mode = form.get("mode", "")
    if inp.get("csi"):  # an HDMI bridge: the source sets the mode; sound only over I2S; no camera settings
        form = dict(form, range="full", antiflicker="", shutter="")
        if inp["csi"] != csi_audio(read_env()):
            form.update(audio="off", audio_sync="on")
        mode = ""
    if not valid_name(name) or len(name) > 100:
        raise FormError("Invalid NDI stream name.")
    if mode and mode not in dict(inp["modes"]) and mode != inp["mode"]:
        raise FormError("That capture mode is not offered by the device.")
    enabled = form.get("enabled") == "1"
    audio = form.get("audio", "auto")
    if audio not in ("auto", "off"):
        raise FormError("Invalid audio setting.")
    codec = form.get("codec", "speedhq")
    if codec not in dict(CODECS) or (codec == "hx" and not hx_send_available()) or (
            codec in H264_CODECS and not h264_encoder()) or (codec == "srt" and not srt_available()):
        raise FormError("Invalid codec.")
    dest, srt = stream_addresses(form, codec)
    env = read_env()
    check_srt_port(srt if enabled and codec == "srt" else "", slot, env)
    kbps = form.get("kbps", "").strip()
    if kbps and not (kbps.isdigit() and 500 <= int(kbps) <= 25000):
        if codec in H264_CODECS:
            raise FormError("The bit rate must be between 500 and 25000 kbit/s, or empty for automatic.")
        kbps = ""
    # Offered unless switched off; kept as it was where the form has no such box (no H.264 encoder or libsrt).
    if h264_encoder() and srt_available():
        offer = form.get("offer_srt") == "1"
    else:
        offer = configured_inputs(env).get(slot, {}).get("OFFER_SRT", "") != "off"
    rng, audio_sync, antiflicker, shutter, deflicker, strength = picture_settings(form)
    tally = tally_address(form)
    remote = list(remote_source(form, slot, configured_inputs(env)))
    led = led_settings(form, slot, configured_inputs(env), I2S_PINS if csi_audio(env) else ())
    write_env(dict(zip(keys, ["1" if enabled else "0", inp["id"],
                              "" if name == default_in_stream(slot) else name, mode,
                              "" if audio == "auto" else audio, "" if codec == "speedhq" else codec,
                              "" if rng == "full" else rng, "" if audio_sync == "on" else audio_sync,
                              dest, srt, kbps, antiflicker, shutter, "" if deflicker == "off" else deflicker,
                              "" if strength == "normal" else strength, "" if offer else "off"] + led +
                         [tally, remote[1], remote[0], remote[2]])))
    if not enabled:
        return "%s is not sent." % inp["label"]
    if codec == "rtp":
        return "%s will be sent as H.264 RTP to %s." % (inp["label"], dest)
    if codec == "srt":
        u = srt_url(srt)
        return "%s will be sent as H.264 SRT: %s." % (
            inp["label"], "receivers can call port %d" % u["port"] if u["listen"] else "calling " + srt_shown(srt))
    return "%s will be sent as \"%s\"." % (inp["label"], name or default_in_stream(slot))


def stream_addresses(form, codec):
    """(RTP destination, SRT address) from the form. Each is checked for its codec only: with another codec a
    valid value is kept for switching back, and a wrong one dropped."""
    dest, srt = form.get("rtp_dest", "").strip(), form.get("srt_url", "").strip()
    try:
        dest = rtp_dest(dest) if dest or codec == "rtp" else ""
    except ValueError as e:
        if codec == "rtp":
            raise FormError(str(e)) from None
        dest = ""
    try:
        if codec == "srt" and not srt:
            raise ValueError("The SRT address is missing: srt://:<port> to listen, or srt://<receiver>:<port>.")
        if len(srt) > 255:
            raise ValueError("The SRT address is too long.")
        if srt and not srt_url(srt):
            raise ValueError("The SRT address starts with srt://.")
    except ValueError as e:
        if codec == "srt":
            raise FormError(str(e)) from None
        srt = ""
    return dest, srt


def check_srt_port(srt, slot, env):
    """An SRT address this input is to listen on: FormError if its port is taken (or kept for PiNDI offers)."""
    mine = own_ports(srt) if srt else set()
    if mine & OFFER_PORTS:
        raise FormError("Ports 9101-9108 carry this device's streams to other PiNDIs: use another port.")
    if tsl_port(env) in mine:
        raise FormError("The tally from a switcher comes in on this port: use another port.")
    for m in range(1, 9):
        if mine and out_setting(env, m, "ENABLED") != "0" and mine & own_ports(out_setting(env, m, "STREAM")):
            raise FormError("Output %d already receives on this port: use another port." % m)
    for other, s in configured_inputs(env).items():
        if (mine and other != slot and s.get("ENABLED") == "1" and s.get("CODEC") == "srt" and
                mine & own_ports(s.get("SRT_URL", ""))):
            raise FormError("Input %d already sends SRT on this port: use another port." % other)


def picture_settings(form):
    """(levels, audio timing, anti-flicker, shutter, deflicker, its strength) from the form, each checked."""
    rng = form.get("range", "full")
    if rng not in dict(RANGES):
        raise FormError("Invalid picture levels.")
    audio_sync = form.get("audio_sync", "on")
    if audio_sync not in dict(AUDIO_SYNCS):
        raise FormError("Invalid audio timing.")
    antiflicker, shutter, deflicker, strength = (form.get("antiflicker", ""), form.get("shutter", ""),
                                                 form.get("deflicker", "off"), form.get("deflicker_strength", "normal"))
    if (antiflicker not in dict(ANTIFLICKERS) or shutter not in dict(SHUTTERS) or
            deflicker not in dict(DEFLICKERS) or strength not in dict(DEFLICKER_STRENGTHS)):
        raise FormError("Invalid flicker setting.")
    return rng, audio_sync, antiflicker, shutter, deflicker, strength
