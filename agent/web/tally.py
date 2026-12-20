"""Tally: from a switcher over the network (TSL UMD, pindi-sender's tally_net.c), and an input's light, an RGB LED on
GPIO pins (tally.c)."""
import ipaddress
import re

from .util import esc, FormError, IS_PI
from .widgets import more, options

COLOURS = ("red", "green", "blue")

# GPIO number: its pin on the 40-pin header. Left out: 0-3 (HATs and I2C, with pull-ups) and 14-15 (the serial port).
HEADER = {4: 7, 5: 29, 6: 31, 7: 26, 8: 24, 9: 21, 10: 19, 11: 23, 12: 32, 13: 33, 16: 36, 17: 11, 18: 12, 19: 35,
          20: 38, 21: 40, 22: 15, 23: 16, 24: 18, 25: 22, 26: 37, 27: 13}

I2S_PINS = {"18", "19", "20"}  # an HDMI bridge's sound (PINDI_CSI_AUDIO)

# TSL UMD V3.1 has two lamps without saying which means what.
PROGRAMS = [("", "Tally 2 (Ross, Tally Arbiter)"), ("1", "Tally 1 (Viz Mosart)")]

PORT_HINT = "9800"  # the protocol has no port of its own: whatever both sides are set to

COMMONS = [("", "Ground (common cathode)"), ("anode", "3.3 V (common anode)")]


def led_of(s):
    """The light in an input's settings: {"red": "17", ..., "common": ""}."""
    return dict({c: s.get("LED_" + c.upper(), "") for c in COLOURS}, common=s.get("LED_COMMON", ""))


def led_pins(env):
    """Every GPIO the inputs' lights use."""
    return [v for k, v in env.items() if v and re.match(r"^PINDI_IN\d+_LED_(RED|GREEN|BLUE)$", k)]


def tsl_port(env):
    """The port listened on for a switcher's tally, 0 if off."""
    p = env.get("PINDI_TALLY_PORT", "")
    return int(p) if p.isdigit() else 0


def tally_html(env, hidden):
    """Tally from a switcher: the device's settings (the inputs have their addresses)."""
    port = tsl_port(env)
    return (
        '<details class="cfg" id="tally"><summary>Tally from a switcher%s</summary><p class="hint">NDI switchers '
        'and the PiNDI mixer tell this device over NDI what is on air: nothing to set up. Other switchers can send '
        'it as <b>TSL UMD</b>, the standard tally protocol (3.1, 4.0 or 5.0, over UDP or TCP). It also works for '
        'inputs sent as H.264 RTP or SRT.</p><form method="post" action="/tally">%s<div class="row">'
        '<div><label>Port</label><input type="number" name="port" min="1024" max="65535" value="%s" '
        'placeholder="Off"><span class="hint block">Empty: off. Any free port, e.g. %s: set the switcher to the '
        'same one.</span></div>'
        '<div><label>Switcher&#39;s IP address</label><input type="text" name="from" value="%s" placeholder="Any" '
        'maxlength="15"><span class="hint block">Only this address may send. TSL has no password.</span></div>'
        '<div><label>On air in TSL 3.1 is</label><select name="program">%s</select><span class="hint block">If '
        'on air and preview are swapped, choose the other.</span></div></div>%s<button>Save</button></form></details>' % (
            " &middot; port %d" % port if port else "", hidden, port or "", PORT_HINT,
            esc(env.get("PINDI_TALLY_FROM", "")), options(PROGRAMS, env.get("PINDI_TALLY_PROGRAM", "")),
            more('In the switcher, add a TSL UMD output to this device&#39;s address and port. Then give each input '
                 'here its tally address (in the input&#39;s settings, under Tally): the number the switcher uses for '
                 'that camera. For a switcher without TSL (ATEM, OBS, vMix...), a free program such as Tally Arbiter '
                 'or Bitfocus Companion on a computer can send it.')))


def tally_settings(form, taken):
    """The settings to save from the form ({key: value}). taken(port): who has that UDP port already, or None."""
    port, sender, program = (form.get(k, "").strip() for k in ("port", "from", "program"))
    if port:
        if not port.isdecimal() or not 1024 <= int(port) <= 65535:
            raise FormError("The tally port must be between 1024 and 65535, or empty for off.")
        port = str(int(port))
        # mDNS, and NDI's discovery server and streams
        who = "NDI" if int(port) == 5353 or 5959 <= int(port) < 8000 else taken(int(port))
        if who:
            raise FormError("%s uses port %s: choose another one for the tally." % (who, port))
    if sender:
        try:
            sender = str(ipaddress.IPv4Address(sender))
        except ValueError:
            raise FormError("The switcher's address must look like 192.168.1.50.") from None
    if program not in dict(PROGRAMS):
        raise FormError("Invalid tally setting.")
    return {"PINDI_TALLY_PORT": port, "PINDI_TALLY_FROM": sender, "PINDI_TALLY_PROGRAM": program}


def tally_address(form):
    """An input's TSL address from the form, "" for none."""
    a = form.get("tally", "").strip()
    if a and (not a.isdecimal() or int(a) > 65534):
        raise FormError("The tally address must be a number from 0 to 65534 (TSL 3.1 and 4.0: up to 126), or empty.")
    return str(int(a)) if a else ""


def tally_fields(i):
    """An input's tally settings, folded away until there are any."""
    led = led_fields(i)
    used = i["tally"] or any(i["led"][c] for c in COLOURS)
    return (
        '<details class="more"%s><summary>Tally%s</summary><div class="row"><div><label>Tally address (TSL)</label>'
        '<input type="number" name="tally" min="0" max="65534" value="%s" placeholder="None"><span class="hint block">'
        'This camera&#39;s number in the switcher&#39;s TSL setup. Not needed for NDI switchers or the PiNDI mixer. '
        'Turn it on under Outgoing streams, Tally from a switcher.</span></div></div>%s</details>' % (
            " open" if used else "", " and light (RGB LED)" if led else "", esc(i["tally"]), led))


def led_fields(i):
    """The light's settings. Nothing on a PC, which has no GPIO pins."""
    if not IS_PI:
        return ""
    led = i["led"]
    pins = [("", "Not connected")] + [(str(g), "GPIO %d (pin %d)" % (g, p)) for g, p in HEADER.items()]
    selects = "".join('<div><label>%s</label><select name="led_%s">%s</select></div>' % (
        c.capitalize(), c, options(pins + ([(led[c], "GPIO " + led[c])] if led[c] not in dict(pins) else []), led[c]))
                      for c in COLOURS)
    return (
        '<p class="hint"><b>Tally light</b>: an RGB LED on the Pi&#39;s '
        'GPIO pins. <b>Red</b>: on air. <b>Green</b>: on preview. <b>Blue</b>: no picture from the capture device. '
        'Off: ready. When you save, it shows red, green and blue in turn, so you can check the wiring.</p>'
        '<div class="row">%s<div><label>Common leg (the longest) goes to</label><select name="led_common">%s</select>'
        '</div></div>%s' % (
            selects, options(COMMONS, led["common"]),
            more('Switch the Pi off before wiring. Put a resistor (330 &Omega;) between each colour&#39;s leg and its '
                 'GPIO pin; without one the Pi can be damaged. The common leg goes to ground (e.g. pin 6), or for a '
                 'common anode LED to 3.3 V (pin 1), never 5 V. Wrong colours in the test: swap the pins here. Lit '
                 'when it should be off: choose the other common leg. For bigger lamps or LED strips, use a '
                 'transistor or driver board: a pin can only light a single small LED.')))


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
