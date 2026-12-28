"""pindi-bt-remote: this device as a Bluetooth remote for the device an input captures (pindi-web.py --bt-remote).

For an input whose PINDI_IN<n>_REMOTE is "bluetooth", the TVs' remote buttons that pindi-sender passes on become the
keys of a Bluetooth LE keyboard and media remote (HID over GATT, the standard Bluetooth remotes and keyboards use), so
an Android TV, Google TV or Fire TV, an Apple TV or a computer obeys them with nothing installed there. BlueZ does
the Bluetooth, reached over D-Bus with dbus_lite.py (so nothing beyond BlueZ is needed); bt_hid.py makes the keys.
One input per device: there is one Bluetooth radio.

Pairing: "pair" opens a window of PAIR_S seconds in which the device can find this one ("PiNDI <name>") and pair
without a PIN (Just Works). It reconnects by itself after that. "forget" removes every pairing.

BT_SOCKET, a datagram socket, takes "key 44:01" (pindi-sender, cec_out.c), "pair" and "forget" (the broker).
BT_STATUS says what is going on, for the web interface."""
import os
import select
import socket
import time

from .bt_hid import CONSUMER, KEYBOARD, REPORT_MAP, Keys, parse
from .config import MEDIA_GROUP
from .dbus_lite import Bus, DBusError, Variant
from .env import read_env
from .hostname import device_name
from .inputs import configured_inputs
from .util import IS_PI, log, write_atomic

BT_DIR = "/run/pindi-bt"
BT_SOCKET = BT_DIR + "/remote.sock"
BT_STATUS = BT_DIR + "/status"
PAIR_S = 120

BLUEZ = "org.bluez"
OM, PROPS = "org.freedesktop.DBus.ObjectManager", "org.freedesktop.DBus.Properties"
ADAPTER, DEVICE = "org.bluez.Adapter1", "org.bluez.Device1"
GATT_MANAGER, GATT_SERVICE = "org.bluez.GattManager1", "org.bluez.GattService1"
GATT_CHRC, GATT_DESC = "org.bluez.GattCharacteristic1", "org.bluez.GattDescriptor1"
ADV_MANAGER, ADV = "org.bluez.LEAdvertisingManager1", "org.bluez.LEAdvertisement1"
AGENT_MANAGER, AGENT = "org.bluez.AgentManager1", "org.bluez.Agent1"
APP_PATH = "/org/pindi/remote"

# 16-bit Bluetooth SIG UUIDs.
def uuid16(n):
    return "0000%04x-0000-1000-8000-00805f9b34fb" % n


HID_SERVICE, BATTERY_SERVICE, INFO_SERVICE = uuid16(0x1812), uuid16(0x180F), uuid16(0x180A)
APPEARANCE_KEYBOARD = 0x03C1


def bt_input(env=None):
    """(slot, settings) of the input whose buttons go to the Bluetooth remote, or (None, None)."""
    for slot, s in sorted(configured_inputs(read_env() if env is None else env).items()):
        if s.get("REMOTE") == "bluetooth" and s.get("ENABLED") == "1":
            return slot, s
    return None, None


def advertised_name():
    """What the device's Bluetooth settings list: "PiNDI <this device's name>" (kept short for the advertisement)."""
    return ("PiNDI " + device_name())[:24]


def bt_hardware():
    """Is a Bluetooth adapter there now?"""
    try:
        return any(n.startswith("hci") for n in os.listdir("/sys/class/bluetooth"))
    except OSError:
        return False


def bt_blocked():
    """Is Bluetooth switched off with rfkill (soft or hard)?"""
    try:
        names = os.listdir("/sys/class/rfkill")
    except OSError:
        return False
    for n in names:
        d = "/sys/class/rfkill/" + n
        try:
            if open(d + "/type").read().strip() == "bluetooth" and "1" in (open(d + "/soft").read().strip(),
                                                                          open(d + "/hard").read().strip()):
                return True
        except OSError:
            pass
    return False


# No adapter: a Pi's own switches on at the boot after an input chose the remote; a PC needs one plugged in.
OFF_TEXT = ("Bluetooth is off on this device (it switches on at the next reboot)" if IS_PI else
            "No Bluetooth adapter found: plug in a USB Bluetooth adapter")
BROKEN_TEXT = ("The Bluetooth adapter isn't working: its firmware may be missing (update or install PiNDI while "
               "the device has internet access, then reboot)")
BLOCKED_TEXT = "Bluetooth is blocked (rfkill): the remote unblocks it when it starts again"


def error_text(e, blocked=None):
    """What the status says when the remote stopped on e (BlueZ not running, no adapter, Bluetooth blocked...)."""
    text = str(e).split("\n")[0][:200]
    if isinstance(e, OSError) or ("org.bluez" in text and any(
            w in text for w in ("ServiceUnknown", "not provided", "TimedOut", "NoReply"))):
        return OFF_TEXT
    if "org.bluez.Error" in text and (bt_blocked() if blocked is None else blocked):
        return BLOCKED_TEXT
    return text


def say(state, text, **more):
    os.makedirs(BT_DIR, exist_ok=True)
    lines = ["state=" + state, "text=" + text.replace("\n", " "), "t=%d" % time.time()]
    lines += ["%s=%s" % (k, str(v).replace("\n", " ")) for k, v in more.items()]
    write_atomic(BT_STATUS, "\n".join(lines) + "\n")


def bt_main():
    slot, settings = bt_input()
    if slot is None:
        say("off", "Off: no input sends its buttons to a Bluetooth remote")
        while True:  # nothing to do until the settings change (the broker restarts this service then)
            time.sleep(3600)
    if not bt_hardware():  # BlueZ doesn't start without one: asking it would wait 25 s for nothing
        say("error", OFF_TEXT)
        time.sleep(10)
        return 1
    try:
        return Remote(slot, settings.get("REMOTE_DEVICE") or "android").run()
    except Exception as e:  # noqa: BLE001 (BlueZ not running, no adapter, ...: systemd starts this again)
        say("error", error_text(e))
        log("bt-remote: %s" % (str(e).split("\n")[0][:200]))
        time.sleep(10)
        return 1


class Remote:
    """The running remote: BlueZ objects, the socket, the keys."""

    def __init__(self, slot, device, address=None):
        self.slot, self.keys, self.address = slot, Keys(device), address
        self.pair_until = 0.0
        self.adv_registered = False

    def run(self):
        self.bus = Bus(self.address)
        self.adapter_path = self.find_adapter()
        if not self.adapter_path:
            say("error", BROKEN_TEXT if bt_hardware() else OFF_TEXT)
            time.sleep(10)
            return 1
        self.set_adapter("Powered", Variant("b", True))
        self.set_adapter("Alias", Variant("s", advertised_name()))
        self.set_adapter("Discoverable", Variant("b", False))  # classic Bluetooth: never
        self.set_adapter("Pairable", Variant("b", False))

        self.app = Application(self.bus)
        self.reports = self.app.reports
        self.agent = Agent(self.bus, lambda: time.time() < self.pair_until)
        self.adv = Advertisement(self.bus, advertised_name())
        self.bluez("/org/bluez", AGENT_MANAGER, "RegisterAgent", "os", (self.agent.path, "NoInputNoOutput"))
        self.bluez("/org/bluez", AGENT_MANAGER, "RequestDefaultAgent", "o", (self.agent.path,))
        self.bluez(self.adapter_path, GATT_MANAGER, "RegisterApplication", "oa{sv}", (self.app.path, {}))
        log("bt-remote: ready")
        self.advertise()

        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            os.unlink(BT_SOCKET)
        except FileNotFoundError:
            pass
        os.makedirs(BT_DIR, exist_ok=True)
        os.chmod(BT_DIR, 0o755)
        self.sock.bind(BT_SOCKET)
        try:
            import grp
            os.chown(BT_SOCKET, 0, grp.getgrnam(MEDIA_GROUP).gr_gid)
        except (KeyError, OSError):
            pass
        os.chmod(BT_SOCKET, 0o660)
        self.sock.setblocking(False)
        self.on_status()
        tick = status = time.monotonic()
        while True:
            ready = select.select([self.bus, self.sock], [], [], 0.1)[0]
            if self.bus in ready:
                self.bus.process()
            if self.sock in ready:
                self.on_socket()
            now = time.monotonic()
            if now >= tick:
                self.send(self.keys.tick())
                tick = now + 0.1
            if now >= status:
                self.on_status()
                status = now + 2

    def bluez(self, path, iface, member, sig="", args=()):
        return self.bus.call(BLUEZ, path, iface, member, sig, args)

    def set_adapter(self, name, value):
        self.bluez(self.adapter_path, PROPS, "Set", "ssv", (ADAPTER, name, value))

    def managed(self):
        return self.bluez("/", OM, "GetManagedObjects")[0]

    def find_adapter(self):
        for path, ifaces in sorted(self.managed().items()):
            if GATT_MANAGER in ifaces and ADV_MANAGER in ifaces:
                return path
        return None

    def advertise(self):
        """(Re)register the advertisement: findable by anyone while pairing, else only to reconnect."""
        self.adv.discoverable = time.time() < self.pair_until
        if self.adv_registered:
            try:
                self.bluez(self.adapter_path, ADV_MANAGER, "UnregisterAdvertisement", "o", (self.adv.path,))
            except DBusError:
                pass
        try:
            self.bluez(self.adapter_path, ADV_MANAGER, "RegisterAdvertisement", "oa{sv}", (self.adv.path, {}))
            self.adv_registered = True
        except DBusError as e:
            log("bt-remote: advertising: %s" % e)
            self.adv_registered = False

    def devices(self):
        """[(path, name, connected)] of the devices paired with this one."""
        out = []
        for path, ifaces in sorted(self.managed().items()):
            d = ifaces.get(DEVICE)
            if d and d.get("Adapter") == self.adapter_path and (d.get("Paired") or d.get("Bonded")):
                out.append((path, str(d.get("Alias") or d.get("Name") or d.get("Address")), bool(d.get("Connected"))))
        return out

    def on_socket(self):
        while True:
            try:
                text = self.sock.recv(256).decode("utf-8", "replace").strip()
            except BlockingIOError:
                return
            if text == "pair":
                self.pair_until = time.time() + PAIR_S
                self.set_adapter("Pairable", Variant("b", True))
                self.advertise()
                log("bt-remote: pairing for %d s, as %s" % (PAIR_S, advertised_name()))
                self.on_status()
            elif text == "forget":
                for path, name, _ in self.devices():
                    self.bluez(self.adapter_path, ADAPTER, "RemoveDevice", "o", (path,))
                    log("bt-remote: forgot %s" % name)
                self.on_status()
            else:
                msg = parse(text)
                if msg:
                    self.send(self.keys.message(msg))

    def send(self, reports):
        for rid, value in reports:
            self.reports[rid].notify(value)

    def on_status(self):
        pairing = time.time() < self.pair_until
        if not pairing and self.adv.discoverable:  # the window closed
            self.set_adapter("Pairable", Variant("b", False))
            self.advertise()
        devs = self.devices()
        connected = [n for _, n, c in devs if c]
        paired = ", ".join(n for _, n, _ in devs)
        if pairing:
            say("pairing", "Pairing: on the device, open its Bluetooth settings and choose %s" % advertised_name(),
                until=int(self.pair_until), paired=paired, name=advertised_name(), input=self.slot)
        elif connected:
            say("connected", "Connected to %s" % ", ".join(connected), paired=paired, name=advertised_name(),
                input=self.slot)
        elif devs:
            say("paired", "Paired with %s, not connected (it reconnects when the device is on)" % paired,
                paired=paired, name=advertised_name(), input=self.slot)
        else:
            say("ready", "Not paired yet", paired="", name=advertised_name(), input=self.slot)


class Exported:
    """An object on the bus: methods {(interface, member): (in signature, out signature, function)}."""

    def __init__(self, bus, path):
        self.bus, self.path, self.methods = bus, path, {}
        bus.objects[path] = self


class Descriptor(Exported):
    def __init__(self, bus, chrc, n, uuid, value):
        super().__init__(bus, "%s/desc%d" % (chrc.path, n))
        self.uuid, self.chrc, self.value = uuid, chrc, bytes(value)
        self.methods[(GATT_DESC, "ReadValue")] = ("a{sv}", "ay", lambda options: self.value)

    def props(self):
        return {GATT_DESC: {"Characteristic": Variant("o", self.chrc.path), "UUID": Variant("s", self.uuid),
                            "Flags": Variant("as", ["read", "encrypt-read"])}}


class Characteristic(Exported):
    def __init__(self, bus, service, n, uuid, flags, value=b""):
        super().__init__(bus, "%s/char%d" % (service.path, n))
        self.uuid, self.service, self.flags, self.value = uuid, service, flags, bytes(value)
        self.descriptors, self.notifying = [], False
        self.methods.update({
            (GATT_CHRC, "ReadValue"): ("a{sv}", "ay", lambda options: self.value),
            (GATT_CHRC, "WriteValue"): ("aya{sv}", "", self.write),
            (GATT_CHRC, "StartNotify"): ("", "", lambda: self.set_notify(True)),
            (GATT_CHRC, "StopNotify"): ("", "", lambda: self.set_notify(False))})

    def write(self, value, options):
        self.value = bytes(value)  # protocol mode, control point, keyboard LEDs: kept, nothing else

    def set_notify(self, on):
        self.notifying = on

    def props(self):
        return {GATT_CHRC: {"Service": Variant("o", self.service.path), "UUID": Variant("s", self.uuid),
                            "Flags": Variant("as", self.flags),
                            "Descriptors": Variant("ao", [d.path for d in self.descriptors])}}

    def notify(self, value):
        self.value = bytes(value)
        if self.notifying:
            self.bus.signal(self.path, PROPS, "PropertiesChanged", "sa{sv}as",
                            (GATT_CHRC, {"Value": Variant("ay", self.value)}, []))


class Service(Exported):
    def __init__(self, bus, app, n, uuid):
        super().__init__(bus, "%s/service%d" % (app.path, n))
        self.uuid, self.characteristics = uuid, []

    def add(self, uuid, flags, value=b""):
        c = Characteristic(self.bus, self, len(self.characteristics), uuid, flags, value)
        self.characteristics.append(c)
        return c

    def props(self):
        return {GATT_SERVICE: {"UUID": Variant("s", self.uuid), "Primary": Variant("b", True),
                               "Characteristics": Variant("ao", [c.path for c in self.characteristics])}}


class Application(Exported):
    """HID (keyboard and media remote), battery and device information services."""

    def __init__(self, bus):
        super().__init__(bus, APP_PATH)
        secure = ["read", "encrypt-read"]
        hid = Service(bus, self, 0, HID_SERVICE)
        hid.add(uuid16(0x2A4A), secure, [0x11, 0x01, 0x00, 0x02])  # HID Information: 1.11, normally connectable
        hid.add(uuid16(0x2A4B), secure, REPORT_MAP)  # Report Map
        hid.add(uuid16(0x2A4C), ["write-without-response"], [0])  # HID Control Point
        hid.add(uuid16(0x2A4E), ["read", "write-without-response"], [1])  # Protocol Mode: report
        self.reports = {}
        for rid, size in ((KEYBOARD, 8), (CONSUMER, 2)):
            c = hid.add(uuid16(0x2A4D), ["read", "notify", "encrypt-read"], bytes(size))  # input report
            c.descriptors.append(Descriptor(bus, c, 0, uuid16(0x2908), [rid, 1]))  # Report Reference
            self.reports[rid] = c
        leds = hid.add(uuid16(0x2A4D), ["read", "write", "write-without-response", "encrypt-read"], [0])
        leds.descriptors.append(Descriptor(bus, leds, 0, uuid16(0x2908), [KEYBOARD, 2]))  # output report
        battery = Service(bus, self, 1, BATTERY_SERVICE)
        battery.add(uuid16(0x2A19), ["read", "notify"], [100])
        info = Service(bus, self, 2, INFO_SERVICE)
        # PnP ID: USB vendor 0x1D6B (Linux Foundation), product 0x0246, version 1.0
        info.add(uuid16(0x2A50), ["read"], [0x02, 0x6B, 0x1D, 0x46, 0x02, 0x00, 0x01])
        info.add(uuid16(0x2A29), ["read"], b"PiNDI")  # Manufacturer Name
        self.services = [hid, battery, info]
        self.methods[(OM, "GetManagedObjects")] = ("", "a{oa{sa{sv}}}", self.managed)

    def managed(self):
        out = {}
        for s in self.services:
            out[s.path] = s.props()
            for c in s.characteristics:
                out[c.path] = c.props()
                for d in c.descriptors:
                    out[d.path] = d.props()
        return out


class Advertisement(Exported):
    def __init__(self, bus, name):
        super().__init__(bus, APP_PATH + "/advertisement")
        self.name, self.discoverable = name, False
        self.methods.update({(PROPS, "GetAll"): ("s", "a{sv}", self.get_all),
                             (ADV, "Release"): ("", "", lambda: None)})

    def get_all(self, interface):
        return {"Type": Variant("s", "peripheral"), "ServiceUUIDs": Variant("as", [HID_SERVICE]),
                "Appearance": Variant("q", APPEARANCE_KEYBOARD), "LocalName": Variant("s", self.name),
                "Discoverable": Variant("b", self.discoverable)}


class Agent(Exported):
    """Pairing without a PIN (Just Works), only while the pairing window is open."""

    def __init__(self, bus, open_now):
        super().__init__(bus, APP_PATH + "/agent")
        self.open_now = open_now
        refuse = self.refuse
        self.methods.update({
            (AGENT, "Release"): ("", "", lambda: None),
            (AGENT, "AuthorizeService"): ("os", "", lambda device, uuid: None),  # a paired device: its services
            (AGENT, "RequestAuthorization"): ("o", "", self.check),
            (AGENT, "RequestConfirmation"): ("ou", "", lambda device, passkey: self.check(device)),
            (AGENT, "RequestPinCode"): ("o", "s", lambda device: refuse("no PIN")),
            (AGENT, "RequestPasskey"): ("o", "u", lambda device: refuse("no passkey")),
            (AGENT, "DisplayPasskey"): ("ouq", "", lambda device, passkey, entered: None),
            (AGENT, "DisplayPinCode"): ("os", "", lambda device, pin: None),
            (AGENT, "Cancel"): ("", "", lambda: None)})

    @staticmethod
    def refuse(text):
        raise DBusError("org.bluez.Error.Rejected", text)

    def check(self, device):
        if not self.open_now():
            log("bt-remote: refused a pairing from %s (press Pair first)" % device)
            self.refuse("press Pair on the PiNDI first")
        log("bt-remote: pairing with %s" % device)


def bt_command(text):
    """Send "pair" or "forget" to the running service: True if it took it."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    try:
        s.sendto(text.encode(), BT_SOCKET)
        return True
    except OSError:
        return False
    finally:
        s.close()
