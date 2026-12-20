"""An input's tally light: an RGB LED on GPIO pins (pindi-sender's tally.c drives it)."""
import re

from .util import FormError, IS_PI
from .widgets import more, options

COLOURS = ("red", "green", "blue")

# GPIO number: its pin on the 40-pin header. Left out: 0-3 (HATs and I2C, with pull-ups) and 14-15 (the serial port).
HEADER = {4: 7, 5: 29, 6: 31, 7: 26, 8: 24, 9: 21, 10: 19, 11: 23, 12: 32, 13: 33, 16: 36, 17: 11, 18: 12, 19: 35,
          20: 38, 21: 40, 22: 15, 23: 16, 24: 18, 25: 22, 26: 37, 27: 13}

I2S_PINS = {"18", "19", "20"}  # an HDMI bridge's sound (PINDI_CSI_AUDIO)

COMMONS = [("", "Ground (common cathode)"), ("anode", "3.3 V (common anode)")]


def led_of(s):
    """The light in an input's settings: {"red": "17", ..., "common": ""}."""
    return dict({c: s.get("LED_" + c.upper(), "") for c in COLOURS}, common=s.get("LED_COMMON", ""))


def led_pins(env):
    """Every GPIO the inputs' lights use."""
    return [v for k, v in env.items() if v and re.match(r"^PINDI_IN\d+_LED_(RED|GREEN|BLUE)$", k)]


def led_fields(i):
    """The light's settings, folded away until there is one. Nothing on a PC, which has no GPIO pins."""
    if not IS_PI:
        return ""
    led = i["led"]
    pins = [("", "Not connected")] + [(str(g), "GPIO %d (pin %d)" % (g, p)) for g, p in HEADER.items()]
    selects = "".join('<div><label>%s</label><select name="led_%s">%s</select></div>' % (
        c.capitalize(), c, options(pins + ([(led[c], "GPIO " + led[c])] if led[c] not in dict(pins) else []), led[c]))
                      for c in COLOURS)
    return (
        '<details class="more"%s><summary>Tally light (RGB LED)</summary><p class="hint">An LED on the Pi&#39;s '
        'GPIO pins. <b>Red</b>: on air. <b>Green</b>: on preview. <b>Blue</b>: no picture from the capture device. '
        'Off: ready. When you save, it shows red, green and blue in turn, so you can check the wiring.</p>'
        '<div class="row">%s<div><label>Common leg (the longest) goes to</label><select name="led_common">%s</select>'
        '</div></div>%s</details>' % (
            " open" if any(led[c] for c in COLOURS) else "", selects, options(COMMONS, led["common"]),
            more('Switch the Pi off before wiring. Put a resistor (330 &Omega;) between each colour&#39;s leg and its '
                 'GPIO pin; without one the Pi can be damaged. The common leg goes to ground (e.g. pin 6), or for a '
                 'common anode LED to 3.3 V (pin 1), never 5 V. Wrong colours in the test: swap the pins here. Lit '
                 'when it should be off: choose the other common leg. For bigger lamps or LED strips, use a '
                 'transistor or driver board: a pin can only light a single small LED. The tally comes from the '
                 'switcher (vMix, TriCaster, the PiNDI mixer...) over NDI; H.264 RTP and SRT carry none.')))


def led_settings(form, slot, conf, reserved):
    """[red, green, blue, common] to save, from the form. FormError if a pin can't be used (reserved: the ones
    HDMI audio has; conf: every configured input)."""
    if not IS_PI:  # no such fields: what a restored backup brought stays
        led = led_of(conf.get(slot, {}))
        return [led[c] for c in COLOURS + ("common",)]
    pins = [form.get("led_" + c, "") for c in COLOURS]
    common = form.get("led_common", "")
    used = [p for p in pins if p]
    if common not in dict(COMMONS) or any(p not in map(str, HEADER) for p in used):
        raise FormError("Invalid tally light setting.")
    if len(set(used)) != len(used):
        raise FormError("Each colour of the tally light needs its own GPIO pin.")
    for p in used:
        if p in reserved:
            raise FormError("GPIO %s carries the HDMI audio (I2S): use another pin for the tally light." % p)
        for other, s in conf.items():
            if other != slot and p in [led_of(s)[c] for c in COLOURS]:
                raise FormError("Input %d's tally light already uses GPIO %s." % (other, p))
    return pins + [common]
