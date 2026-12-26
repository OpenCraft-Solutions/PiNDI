"""The Bluetooth remote's keys: HDMI-CEC buttons (as the TVs' remotes send them) turned into the reports of a
Bluetooth LE keyboard and media remote (HID over GATT). No Bluetooth here: bt_remote.py sends what this returns.

The reports follow the USB HID standard (HID Usage Tables): report 1 is a keyboard (modifiers, a reserved byte, six
keys), report 2 a media remote (one 16-bit usage of the Consumer page). Which key a button becomes depends a little on
the device: Back is a key of its own on Android TV and Fire TV, Esc on an Apple TV or a computer."""
import time

# Report descriptor (HID 1.11): report 1, keyboard; report 2, consumer control.
REPORT_MAP = bytes([
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,        # Generic Desktop, Keyboard, collection, report 1
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,  # modifiers
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,                    # reserved byte
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,  # LEDs (output)
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,                    # LED padding
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,  # six keys
    0xC0,
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02,        # Consumer, Consumer Control, collection, report 2
    0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
    0xC0,
])
KEYBOARD, CONSUMER = 1, 2  # report IDs

DEVICE_TYPES = [("android", "Android TV, Google TV or Fire TV"), ("apple", "Apple TV"), ("pc", "A computer")]

# Keyboard page (0x07) and Consumer page (0x0C) usages.
K_ENTER, K_ESC, K_BACKSPACE, K_APP = 0x28, 0x29, 0x2A, 0x65
K_RIGHT, K_LEFT, K_DOWN, K_UP, K_PGUP, K_PGDN = 0x4F, 0x50, 0x51, 0x52, 0x4B, 0x4E
C_MENU, C_PLAY_PAUSE, C_STOP, C_NEXT, C_PREVIOUS, C_FORWARD, C_REWIND = 0x40, 0xCD, 0xB7, 0xB5, 0xB6, 0xB3, 0xB4
C_HOME, C_BACK, C_CAPTIONS, C_GUIDE, C_CH_UP, C_CH_DOWN = 0x223, 0x224, 0x61, 0x8D, 0x9C, 0x9D


def _digits():
    """CEC 0x20-0x29 ("0"-"9") to the keyboard's 0 (0x27) and 1-9 (0x1E-0x26)."""
    return {0x20: (KEYBOARD, 0x27), **{0x20 + d: (KEYBOARD, 0x1D + d) for d in range(1, 10)}}


# HDMI-CEC User Control codes (CEC 1.4, table 27) to (report, usage), the same on every device...
COMMON = {
    0x00: (KEYBOARD, K_ENTER), 0x01: (KEYBOARD, K_UP), 0x02: (KEYBOARD, K_DOWN), 0x03: (KEYBOARD, K_LEFT),
    0x04: (KEYBOARD, K_RIGHT), 0x09: (CONSUMER, C_HOME), **_digits(), 0x2B: (KEYBOARD, K_ENTER),
    0x2C: (KEYBOARD, K_BACKSPACE), 0x37: (KEYBOARD, K_PGUP), 0x38: (KEYBOARD, K_PGDN),
    0x44: (CONSUMER, C_PLAY_PAUSE), 0x46: (CONSUMER, C_PLAY_PAUSE), 0x60: (CONSUMER, C_PLAY_PAUSE),
    0x61: (CONSUMER, C_PLAY_PAUSE), 0x45: (CONSUMER, C_STOP), 0x64: (CONSUMER, C_STOP),
    0x48: (CONSUMER, C_REWIND), 0x49: (CONSUMER, C_FORWARD), 0x4B: (CONSUMER, C_NEXT), 0x4C: (CONSUMER, C_PREVIOUS),
    0x51: (CONSUMER, C_CAPTIONS), 0x53: (CONSUMER, C_GUIDE),
}
# ... and where the devices differ: Back, the menu buttons, channel up and down.
MENUS = (0x0A, 0x0B, 0x10, 0x11)  # setup, contents, media top and media context menu
BY_DEVICE = {
    "android": {0x0D: (CONSUMER, C_BACK), **{m: (CONSUMER, C_MENU) for m in MENUS},
                0x30: (CONSUMER, C_CH_UP), 0x31: (CONSUMER, C_CH_DOWN)},
    "apple": {0x0D: (KEYBOARD, K_ESC), 0x30: (KEYBOARD, K_PGUP), 0x31: (KEYBOARD, K_PGDN)},
    "pc": {0x0D: (KEYBOARD, K_ESC), **{m: (KEYBOARD, K_APP) for m in MENUS},
           0x30: (KEYBOARD, K_PGUP), 0x31: (KEYBOARD, K_PGDN)},
}
# Some TVs send their play buttons as Play (0x41, a mode) or Deck Control (0x42) instead: a tap, no release.
PLAY_MODES = {0x24: C_PLAY_PAUSE, 0x25: C_PLAY_PAUSE, 0x05: C_FORWARD, 0x06: C_FORWARD, 0x07: C_FORWARD,
              0x09: C_REWIND, 0x0A: C_REWIND, 0x0B: C_REWIND}
DECK_MODES = {0x01: C_NEXT, 0x02: C_PREVIOUS, 0x03: C_STOP}

# The test buttons on the input's card (and the API): name, label, CEC code.
TEST_KEYS = [("up", "&#9650;", 0x01), ("left", "&#9664;", 0x03), ("select", "OK", 0x00), ("right", "&#9654;", 0x04),
             ("down", "&#9660;", 0x02), ("back", "Back", 0x0D), ("home", "Home", 0x09), ("play", "&#9199;", 0x44)]

# A held button: the TV repeats its press every 200 to 500 ms. Without a repeat or a release for this long it is
# let go here (a lost message must not leave a key held down on the device).
HOLD_S = 0.7


def key_for(code, device):
    """The (report, usage) a CEC button becomes on that kind of device, or None."""
    return BY_DEVICE.get(device, BY_DEVICE["android"]).get(code) or COMMON.get(code)


def report(key, down):
    """(report ID, its bytes) for the key pressed (down) or let go."""
    rid, usage = key
    if rid == KEYBOARD:
        return KEYBOARD, bytes([0, 0, usage if down else 0, 0, 0, 0, 0, 0])
    return CONSUMER, (usage if down else 0).to_bytes(2, "little")


def parse(text):
    """"key 44:01" (from pindi-sender) -> the CEC message's bytes, or None."""
    if not isinstance(text, str) or not text.startswith("key "):
        return None
    try:
        msg = bytes(int(h, 16) for h in text[4:].strip().split(":"))
    except ValueError:
        return None
    return msg if 1 <= len(msg) <= 15 else None


class Keys:
    """Buttons in, reports out: a key goes down on a press, stays down while the TV repeats it, and comes up on the
    release, on another button, or HOLD_S after the last repeat (tick)."""

    def __init__(self, device="android", clock=time.monotonic):
        self.device, self.clock = device, clock
        self.held, self.until = None, 0.0

    def _up(self):
        out = [report(self.held, False)] if self.held else []
        self.held = None
        return out

    def message(self, msg):
        """A CEC message (opcode and operands): the reports to send, in order."""
        if not msg:
            return []
        op = msg[0]
        if op == 0x44 and len(msg) >= 2:  # User Control Pressed (again, while held)
            key = key_for(msg[1], self.device)
            if key is None:
                return self._up()
            self.until = self.clock() + HOLD_S
            if key == self.held:
                return []
            out = self._up()
            self.held = key
            return out + [report(key, True)]
        if op == 0x45:  # User Control Released
            return self._up()
        usage = (PLAY_MODES if op == 0x41 else DECK_MODES if op == 0x42 else {}).get(msg[1] if len(msg) > 1 else -1)
        if usage is None:
            return []
        return self._up() + [report((CONSUMER, usage), True), report((CONSUMER, usage), False)]

    def tick(self):
        """Called often: lets go of a key whose repeats stopped."""
        return self._up() if self.held and self.clock() > self.until else []
