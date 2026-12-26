"""The TVs' remote buttons, passed on to the device an input captures (pindi-sender's cec_out.c): where they go
(PINDI_IN<n>_REMOTE: a Bluetooth remote, or a USB-CEC adapter), its pairing, and buttons to try it with."""
import os
import re
import socket

from .boot_config import boot_config_text, write_boot_config
from .bt_hid import DEVICE_TYPES, TEST_KEYS
from .bt_remote import BT_STATUS, bt_command, bt_input
from .capture import stable_path
from .config import CONFIG_TXT, RUN_DIR
from .env import read_env
from .guard_store import guard_lock, read_card
from .inputs import configured_inputs
from .util import IS_PI, esc, FormError, log, read_kv, read_text, run
from .widgets import more, options

PULSE_EIGHT = "2548"  # the USB vendor of the adapters
BT_UNITS = ("bluetooth.service", "hciuart.service")  # hciuart: the Pi's built-in Bluetooth (on a serial line)


def usb_device(name):
    """The sysfs folder of the USB device behind the serial port ttyACM<n>; its name is the USB port ("1-1.3")."""
    return os.path.realpath(os.path.join("/sys/class/tty", name, "device", ".."))


def cec_adapters():
    """[(device path, label as HTML)] of the USB-CEC adapters plugged in."""
    try:
        names = sorted(n for n in os.listdir("/sys/class/tty") if n.startswith("ttyACM"))
    except OSError:
        return []
    names = [n for n in names if read_text(os.path.join(usb_device(n), "idVendor")).strip() == PULSE_EIGHT]
    several = len(names) > 1
    found = []
    for n in names:
        usb = usb_device(n)
        label = read_text(os.path.join(usb, "product")).strip() or "USB-CEC adapter"
        if several:
            label += " on USB port " + os.path.basename(usb)
        found.append((stable_path("/dev/" + n, by_port=several, kind="serial"), esc(label)))
    return found


def remote_choice(i):
    """What the form's "Send the buttons to" shows now: "", "bluetooth" or the adapter's path."""
    if i["remote"] == "bluetooth":
        return "bluetooth"
    return i["cec_adapter"] if i["remote"] == "cec" else ""


def remote_fields(i):
    """An input's settings for the TVs' remotes (in its settings form)."""
    now = remote_choice(i)
    found = cec_adapters()
    choices = [("", "Nowhere"), ("bluetooth", "A Bluetooth remote, paired with the device")]
    choices += [(path, "USB-CEC adapter: " + label) for path, label in found]
    if now and now not in dict(choices):
        choices.append((now, "USB-CEC adapter: %s (not connected)" % esc(os.path.basename(now))))
    return (
        '<details class="more"%s><summary>Control from the TVs&#39; remotes</summary><div class="row"><div>'
        '<label>Send the buttons to</label><select name="remote" data-remote>%s</select></div>'
        '<div data-remote-bt%s><label>The device is</label><select name="remote_device">%s</select></div></div>%s'
        '</details>' % (" open" if now else "", options(choices, now), "" if now == "bluetooth" else " hidden",
                        options(DEVICE_TYPES, i["remote_device"]), more(
            'For a device with its own menus: a streaming stick, an Apple TV, a disc player, a computer. A TV on any '
            'PiNDI that shows this input then controls it with its own remote: arrows, OK, back, play and so on. '
            'Turn on Use the TV remote&#39;s buttons in the settings of each TV&#39;s output. '
            'A Bluetooth remote: this PiNDI becomes a Bluetooth keyboard and media remote for the device; pair them '
            'once with Pair (one input per PiNDI). A USB-CEC adapter (Pulse-Eight): the HDMI cable from the device '
            'goes through it on its way to the capture card, and its USB plug goes into this PiNDI; turn on HDMI-CEC '
            'in the device&#39;s own settings. There is no password: anything on the network that can receive this '
            'input can control the device. Volume, power and input selection always stay with the TV.')))


def remote_source(form, slot, conf):
    """(REMOTE, CEC, REMOTE_DEVICE) to save from the form. conf: every configured input. FormError if wrong."""
    choice = form.get("remote", "").strip()
    device = form.get("remote_device", "android")
    if device not in dict(DEVICE_TYPES):
        raise FormError("Unknown kind of device for the Bluetooth remote.")
    mine = conf.get(slot, {})
    if not choice:
        return "", "", mine.get("REMOTE_DEVICE", "")
    if choice == "bluetooth":
        for other, s in conf.items():
            if other != slot and s.get("REMOTE") == "bluetooth":
                raise FormError("Input %d already uses the Bluetooth remote: a PiNDI has one." % other)
        return "bluetooth", "", "" if device == "android" else device
    if choice not in dict(cec_adapters()) and choice != mine.get("CEC", ""):
        raise FormError("Unknown USB-CEC adapter.")
    for other, s in conf.items():
        if other != slot and s.get("REMOTE") == "cec" and s.get("CEC") == choice:
            raise FormError("Input %d already uses this USB-CEC adapter: each device needs its own." % other)
    return "cec", choice, mine.get("REMOTE_DEVICE", "")


def bt_status():
    """pindi-bt-remote's state: {"state", "text", "paired", ...}."""
    return read_kv(BT_STATUS)


def bt_hardware():
    """Is a Bluetooth adapter there now?"""
    try:
        return any(n.startswith("hci") for n in os.listdir("/sys/class/bluetooth"))
    except OSError:
        return False


def remote_panel(i, slot, hidden):
    """On an input's card, for one whose buttons go somewhere: what happens to them, pairing, and buttons to try."""
    if not i["remote"] or not i["enabled"] or not slot:
        return ""
    rows = []
    if i["remote"] == "bluetooth":
        st = bt_status()
        state = st.get("state", "")
        text = st.get("text") or ("Bluetooth switches on at the next reboot" if not bt_hardware() else "Starting")
        cls = " ok" if state == "connected" else " warn" if state in ("error", "pairing", "") else ""
        pair = ('<form class="inline" method="post" action="bt/pair">%s<button class="small">Pair</button></form>'
                % hidden if state not in ("error", "off") else "")
        forget = ('<form class="inline" method="post" action="bt/forget" data-confirm="Forget every device this PiNDI '
                  'is paired with?">%s<button class="secondary small">Forget</button></form>' % hidden
                  if st.get("paired") else "")
        rows.append('<div class="bt"><span class="bt-state%s">Bluetooth: %s</span> %s %s</div>' %
                    (cls, esc(text), pair, forget))
    if i["cec"]:
        rows.append('<div class="hint">%s</div>' % esc(i["cec"]))
    pad = "".join('<button type="button" class="secondary small" data-remote-key="%s" title="%s">%s</button>' %
                  (name, name.capitalize(), label) for name, label, _ in TEST_KEYS)
    rows.append('<div class="remote-pad" data-remote-slot="%d">Try: %s <span class="hint" data-remote-said></span>'
                '</div>' % (slot, pad))
    return '<div class="remote-box">%s</div>' % "".join(rows)


# ---------------------------------------------------------------- switching Bluetooth on and off

def bt_enabled():
    return run("systemctl", "is-enabled", "bluetooth.service").stdout.strip() == "enabled"


def set_bt_overlay(on):
    """Comment the disable-bt overlays in config.txt in or out (a Pi; the next boot). True if it changed."""
    if not IS_PI:
        return False
    with guard_lock():
        text = boot_config_text()
        new = re.sub(r"^#?(dtoverlay=disable-bt(-pi5)?)$", ("#" if on else "") + r"\1", text, flags=re.M)
        if new != text or new.encode("utf-8") != (read_card(CONFIG_TXT) or b""):
            write_boot_config(new)
    return new != text


def apply_bluetooth():
    """After an input's settings were saved: Bluetooth on when an input uses the remote, off when none does
    (install.sh switches it off on a PiNDI otherwise). The remote's service starts again with the new settings."""
    want = bt_input()[0] is not None
    if want != bt_enabled():
        set_bt_overlay(want)
        units = [u for u in BT_UNITS if run("systemctl", "cat", u).returncode == 0]
        if want:
            run("systemctl", "unmask", *units)
            run("systemctl", "enable", "--now", *units)
            run("rfkill", "unblock", "bluetooth")
        else:
            run("systemctl", "disable", "--now", *units)
            run("systemctl", "mask", *units)
        log("bluetooth: %s" % ("on (for the remote)" if want else "off (no input uses the remote)"))
    run("systemctl", "restart", "pindi-bt-remote.service")


# ---------------------------------------------------------------- actions

def act_bt_pair(form):
    if bt_input()[0] is None:
        return ("err", "No input sends its buttons to a Bluetooth remote.")
    if not bt_command("pair"):
        return ("err", "The Bluetooth remote isn't running yet%s." % (
            ": it switches on at the next reboot" if not bt_hardware() else ""))
    return ("ok", "Pairing for 2 minutes: on the device, open its Bluetooth settings (Fire TV: Settings, Controllers "
                  "& Bluetooth Devices, Other Bluetooth Devices) and choose %s." % (
                      bt_status().get("name") or "PiNDI"))


def act_bt_forget(form):
    if not bt_command("forget"):
        return ("err", "The Bluetooth remote isn't running.")
    return ("ok", "Forgot the paired devices: pair again to use the remote.")


def act_remote_test(form):
    """A test button on the input's card: through the sender, the way a TV's button goes (JSON)."""
    try:
        slot = int(form.get("slot", ""))
    except ValueError:
        return {"json": {"error": "unknown input"}, "code": 400}
    key = dict((n, c) for n, _, c in TEST_KEYS).get(form.get("key", ""))
    s = configured_inputs(read_env()).get(slot)
    if key is None or not s:
        return {"json": {"error": "unknown input or button"}, "code": 400}
    if not s.get("REMOTE") or s.get("ENABLED") != "1":
        return {"json": {"error": "this input doesn't pass buttons on"}, "code": 409}
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        for msg in ("44:%02x" % key, "45"):
            text = '<pindi_cec version="1" message="%s"/>' % msg
            sock.sendto(text.encode(), "%s/in%d.cec" % (RUN_DIR, slot))
    except OSError:
        return {"json": {"error": "the input isn't sending (is it connected?)"}, "code": 503}
    finally:
        sock.close()
    return {"json": {"ok": True, "sent": form.get("key")}, "code": 200}
