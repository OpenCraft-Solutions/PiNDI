"""The choices offered in the settings forms."""
import re

from .util import esc, IS_PI, MODEL


AUDIO_SYNCS = [("on", "In step with this Pi's clock (recommended)"), ("off", "As the device delivers it")]


RANGES = [("full", "Normal (most capture cards and webcams)"), ("video", "Already video range (16-235)")]


# Flicker from LED lights. USB cameras' own settings (capture cards have none: set the camera itself).
ANTIFLICKERS = [("", "The camera's own setting"), ("60", "60 Hz (North America)"), ("50", "50 Hz (Europe, most of "
                "the world)"), ("auto", "Automatic"), ("off", "Off")]


SHUTTERS = [("", "The camera's own setting"), ("auto", "Automatic"), ("60", "1/60 s (60 Hz power)"),
            ("120", "1/120 s (60 Hz power, bright rooms)"), ("30", "1/30 s (60 Hz power, LEDs at 60 Hz)"),
            ("50", "1/50 s (50 Hz power)"), ("100", "1/100 s (50 Hz power, bright rooms)"),
            ("25", "1/25 s (50 Hz power, LEDs at 50 Hz)")]


DEFLICKERS = [("off", "Off"), ("fast", "Fast flicker (quick shimmer)"), ("slow", "Slow strobe (pulsing)"),
              ("veryslow", "Very slow strobe (a pulse every few seconds)")]


DEFLICKER_STRENGTHS = [("normal", "Normal"), ("strong", "Strong (deep flicker, e.g. Christmas lights)"),
                       ("max", "Maximum")]


ROTATIONS = [("0", "0&deg; (normal)"), ("180", "180&deg; (upside down)")]


BRIGHTNESSES = [(str(v), "Normal" if v == 0 else "%+d" % v) for v in range(-50, 51, 10)]


MIRRORS = [("none", "None"), ("horizontal", "Horizontal (left/right)"), ("vertical", "Vertical (top/bottom)")]


BANDWIDTHS = [("highest", "Full quality"), ("lowest", "Low-bandwidth preview")]


VIAS = [("auto", "Automatic"), ("ndi", "NDI only"), ("srt", "H.264 over SRT only")]


# A PiNDI input offers H.264 over SRT to PiNDI decoders on port 9100 + its slot (pindi-sender's offer_open).
OFFER_PORTS = set(range(9101, 9109))


PACINGS = [("fast", "Lowest delay"), ("smooth", "Smooth (experimental)")]


STANDBYS = [("0", "Never (always show the splash)"), ("1", "After 1 minute"), ("5", "After 5 minutes"),
            ("15", "After 15 minutes"), ("30", "After 30 minutes"), ("60", "After 1 hour")]


LEGACY_OUT1 = ("STREAM", "SOURCE_IP", "ROTATE", "MIRROR", "MODE")


def audio_choices():
    choices = [("hdmi", "HDMI (this output)")]
    if IS_PI and "Raspberry Pi 5" not in MODEL and "Raspberry Pi 500" not in MODEL:
        choices.append(("analog", "Headphone jack"))
    return choices + [("off", "Off")]


def mode_choices(o):
    """[(value, label)] for an output's display mode: automatic plus what the monitor offers."""
    choices = [("", "Automatic (monitor's preferred, up to 1080p)")]
    for m in o["modes"]:
        w, h, r = map(int, re.split(r"[x@]", m))
        note = " (monitor's preferred)" if m == o["preferred_mode"] else ""
        if w * h > 1920 * 1200 and "Raspberry Pi 3" in MODEL:
            note += " (too big for a Pi 3)"
        choices.append((m, "%d&times;%d @ %d Hz%s" % (w, h, r, note)))
    if o["mode_setting"] and o["mode_setting"] not in o["modes"]:
        choices.append((o["mode_setting"], esc(o["mode_setting"]) + " (not offered by this monitor)"))
    return choices
