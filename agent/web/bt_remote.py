"""pindi-bt-remote: this device as a Bluetooth remote for the device an input captures (pindi-web.py --bt-remote).

For an input whose PINDI_IN<n>_REMOTE is "bluetooth", the TVs' remote buttons that pindi-sender passes on become the
keys of a Bluetooth LE keyboard and media remote (HID over GATT, the standard Bluetooth remotes and keyboards use), so
an Android TV, Google TV or Fire TV, an Apple TV or a computer obeys them with nothing installed there. BlueZ does
the Bluetooth; bt_hid.py the keys. One input per device: there is one Bluetooth radio.

Pairing: "pair" opens a window of PAIR_S seconds in which the device can find this one ("PiNDI <name>") and pair
without a PIN (Just Works). It reconnects by itself after that. "forget" removes every pairing.

BT_SOCKET, a datagram socket, takes "key 44:01" (pindi-sender, cec_out.c), "pair" and "forget" (the broker).
BT_STATUS says what is going on, for the web interface."""
import os
import socket
import time
from importlib.util import find_spec

from .bt_hid import CONSUMER, KEYBOARD, REPORT_MAP, Keys, parse
from .config import MEDIA_GROUP
from .env import read_env
from .hostname import device_name
from .inputs import configured_inputs
from .util import log, write_atomic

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
    if not (find_spec("dbus") and find_spec("gi")):  # python3-dbus and python3-gi: only needed here
        say("error", "Bluetooth needs python3-dbus and python3-gi: run install.sh with internet access")
        time.sleep(30)
        return 1
    try:
        return Remote(slot, settings.get("REMOTE_DEVICE") or "android").run()
    except Exception as e:  # noqa: BLE001 (BlueZ not running, no adapter, ...: systemd starts this again)
        text = str(e).split("\n")[0][:200]
        if "org.bluez" in text and ("ServiceUnknown" in text or "was not provided" in text):
            text = "Bluetooth is off on this device (it switches on at the next reboot)"
        say("error", text)
        log("bt-remote: %s" % text)
        time.sleep(10)
        return 1


class Remote:
    """The running remote: BlueZ objects, the socket, the keys."""

    def __init__(self, slot, device):
        self.slot, self.keys = slot, Keys(device)
        self.pair_until = 0.0
        self.adv_registered = False

    def run(self):
        import dbus
        import dbus.mainloop.glib
        from gi.repository import GLib
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.dbus, self.GLib = dbus, GLib
        self.bus = dbus.SystemBus()
        self.adapter_path = self.find_adapter()
        if not self.adapter_path:
            say("error", "No Bluetooth adapter found (it switches on at the next reboot, or this device has none)")
            time.sleep(10)
            return 1
        obj = self.bus.get_object(BLUEZ, self.adapter_path)
        self.adapter = dbus.Interface(obj, PROPS)
        self.adapter_if = dbus.Interface(obj, ADAPTER)
        self.adapter.Set(ADAPTER, "Powered", dbus.Boolean(True))
        self.adapter.Set(ADAPTER, "Alias", dbus.String(advertised_name()))
        self.adapter.Set(ADAPTER, "Discoverable", dbus.Boolean(False))  # classic Bluetooth: never
        self.adapter.Set(ADAPTER, "Pairable", dbus.Boolean(False))

        objects = make_objects(dbus)
        self.app = objects["Application"](self.bus)
        self.reports = self.app.reports
        self.agent = objects["Agent"](self.bus, lambda: time.time() < self.pair_until)
        self.adv = objects["Advertisement"](self.bus, advertised_name())
        mgr = dbus.Interface(self.bus.get_object(BLUEZ, "/org/bluez"), AGENT_MANAGER)
        mgr.RegisterAgent(self.agent.path, "NoInputNoOutput")
        mgr.RequestDefaultAgent(self.agent.path)
        gatt = dbus.Interface(obj, GATT_MANAGER)
        gatt.RegisterApplication(self.app.path, {}, reply_handler=lambda: log("bt-remote: ready"),
                                 error_handler=lambda e: self.fail("cannot offer the remote: %s" % e))
        self.adv_mgr = dbus.Interface(obj, ADV_MANAGER)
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
        GLib.io_add_watch(self.sock.fileno(), GLib.IO_IN, self.on_socket)
        GLib.timeout_add(100, self.on_tick)
        GLib.timeout_add_seconds(2, self.on_status)
        self.on_status()
        self.loop = GLib.MainLoop()
        self.loop.run()
        return 1

    def fail(self, text):
        say("error", text)
        log("bt-remote: " + text)
        self.loop.quit()

    def find_adapter(self):
        om = self.dbus.Interface(self.bus.get_object(BLUEZ, "/"), OM)
        for path, ifaces in om.GetManagedObjects().items():
            if GATT_MANAGER in ifaces and ADV_MANAGER in ifaces:
                return path
        return None

    def advertise(self):
        """(Re)register the advertisement: findable by anyone while pairing, else only to reconnect."""
        self.adv.discoverable = time.time() < self.pair_until
        if self.adv_registered:
            try:
                self.adv_mgr.UnregisterAdvertisement(self.adv.path)
            except self.dbus.DBusException:
                pass
        self.adv_mgr.RegisterAdvertisement(self.adv.path, {}, reply_handler=lambda: None,
                                           error_handler=lambda e: log("bt-remote: advertising: %s" % e))
        self.adv_registered = True

    def devices(self):
        """[(path, name, connected)] of the devices paired with this one."""
        om = self.dbus.Interface(self.bus.get_object(BLUEZ, "/"), OM)
        out = []
        for path, ifaces in om.GetManagedObjects().items():
            d = ifaces.get(DEVICE)
            if d and d.get("Adapter") == self.adapter_path and (d.get("Paired") or d.get("Bonded")):
                out.append((path, str(d.get("Alias") or d.get("Name") or d.get("Address")), bool(d.get("Connected"))))
        return out

    def on_socket(self, fd, cond):
        while True:
            try:
                text = self.sock.recv(256).decode("utf-8", "replace").strip()
            except BlockingIOError:
                return True
            if text == "pair":
                self.pair_until = time.time() + PAIR_S
                self.adapter.Set(ADAPTER, "Pairable", self.dbus.Boolean(True))
                self.advertise()
                log("bt-remote: pairing for %d s, as %s" % (PAIR_S, advertised_name()))
                self.on_status()
            elif text == "forget":
                for path, name, _ in self.devices():
                    self.adapter_if.RemoveDevice(path)
                    log("bt-remote: forgot %s" % name)
                self.on_status()
            else:
                msg = parse(text)
                if msg:
                    self.send(self.keys.message(msg))

    def send(self, reports):
        for rid, value in reports:
            self.reports[rid].notify(value)

    def on_tick(self):
        self.send(self.keys.tick())
        return True

    def on_status(self):
        pairing = time.time() < self.pair_until
        if not pairing and self.adv.discoverable:  # the window closed
            self.adapter.Set(ADAPTER, "Pairable", self.dbus.Boolean(False))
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
        return True


def make_objects(dbus):
    """The BlueZ D-Bus objects (GATT application, advertisement, agent), made once dbus is imported."""
    import dbus.service

    class Rejected(dbus.DBusException):
        _dbus_error_name = "org.bluez.Error.Rejected"

    class Descriptor(dbus.service.Object):
        def __init__(self, bus, chrc, n, uuid, value):
            self.path = "%s/desc%d" % (chrc.path, n)
            self.uuid, self.chrc, self.value = uuid, chrc, bytes(value)
            dbus.service.Object.__init__(self, bus, self.path)

        def props(self):
            return {GATT_DESC: {"Characteristic": dbus.ObjectPath(self.chrc.path), "UUID": self.uuid,
                                "Flags": dbus.Array(["read", "encrypt-read"], signature="s")}}

        @dbus.service.method(GATT_DESC, in_signature="a{sv}", out_signature="ay")
        def ReadValue(self, options):
            return dbus.Array(self.value, signature="y")

    class Characteristic(dbus.service.Object):
        def __init__(self, bus, service, n, uuid, flags, value=b""):
            self.path = "%s/char%d" % (service.path, n)
            self.uuid, self.service, self.flags, self.value = uuid, service, flags, bytes(value)
            self.descriptors, self.notifying = [], False
            dbus.service.Object.__init__(self, bus, self.path)

        def props(self):
            return {GATT_CHRC: {"Service": dbus.ObjectPath(self.service.path), "UUID": self.uuid,
                                "Flags": dbus.Array(self.flags, signature="s"),
                                "Descriptors": dbus.Array([dbus.ObjectPath(d.path) for d in self.descriptors],
                                                          signature="o")}}

        @dbus.service.method(GATT_CHRC, in_signature="a{sv}", out_signature="ay")
        def ReadValue(self, options):
            return dbus.Array(self.value, signature="y")

        @dbus.service.method(GATT_CHRC, in_signature="aya{sv}")
        def WriteValue(self, value, options):
            self.value = bytes(value)  # protocol mode, control point, keyboard LEDs: kept, nothing else

        @dbus.service.method(GATT_CHRC)
        def StartNotify(self):
            self.notifying = True

        @dbus.service.method(GATT_CHRC)
        def StopNotify(self):
            self.notifying = False

        @dbus.service.signal(PROPS, signature="sa{sv}as")
        def PropertiesChanged(self, interface, changed, invalidated):
            pass

        def notify(self, value):
            self.value = bytes(value)
            if self.notifying:
                self.PropertiesChanged(GATT_CHRC, {"Value": dbus.Array(self.value, signature="y")}, [])

    class Service(dbus.service.Object):
        def __init__(self, bus, app, n, uuid):
            self.path = "%s/service%d" % (app.path, n)
            self.uuid, self.characteristics = uuid, []
            dbus.service.Object.__init__(self, bus, self.path)

        def add(self, bus, uuid, flags, value=b""):
            c = Characteristic(bus, self, len(self.characteristics), uuid, flags, value)
            self.characteristics.append(c)
            return c

        def props(self):
            return {GATT_SERVICE: {"UUID": self.uuid, "Primary": dbus.Boolean(True),
                                   "Characteristics": dbus.Array([dbus.ObjectPath(c.path)
                                                                  for c in self.characteristics], signature="o")}}

    class Application(dbus.service.Object):
        """HID (keyboard and media remote), battery and device information services."""

        def __init__(self, bus):
            self.path = APP_PATH
            dbus.service.Object.__init__(self, bus, self.path)
            secure = ["read", "encrypt-read"]
            hid = Service(bus, self, 0, HID_SERVICE)
            hid.add(bus, uuid16(0x2A4A), secure, [0x11, 0x01, 0x00, 0x02])  # HID Information: 1.11, connectable
            hid.add(bus, uuid16(0x2A4B), secure, REPORT_MAP)  # Report Map
            hid.add(bus, uuid16(0x2A4C), ["write-without-response"], [0])  # HID Control Point
            hid.add(bus, uuid16(0x2A4E), ["read", "write-without-response"], [1])  # Protocol Mode: report
            self.reports = {}
            for rid, size in ((KEYBOARD, 8), (CONSUMER, 2)):
                c = hid.add(bus, uuid16(0x2A4D), ["read", "notify", "encrypt-read"], bytes(size))  # input report
                c.descriptors.append(Descriptor(bus, c, 0, uuid16(0x2908), [rid, 1]))  # Report Reference
                self.reports[rid] = c
            leds = hid.add(bus, uuid16(0x2A4D), ["read", "write", "write-without-response", "encrypt-read"], [0])
            leds.descriptors.append(Descriptor(bus, leds, 0, uuid16(0x2908), [KEYBOARD, 2]))  # output report
            battery = Service(bus, self, 1, BATTERY_SERVICE)
            battery.add(bus, uuid16(0x2A19), ["read", "notify"], [100])
            info = Service(bus, self, 2, INFO_SERVICE)
            # PnP ID: USB vendor 0x1D6B (Linux Foundation), product 0x0246, version 1.0
            info.add(bus, uuid16(0x2A50), ["read"], [0x02, 0x6B, 0x1D, 0x46, 0x02, 0x00, 0x01])
            info.add(bus, uuid16(0x2A29), ["read"], b"PiNDI")  # Manufacturer Name
            self.services = [hid, battery, info]

        @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}")
        def GetManagedObjects(self):
            out = {}
            for s in self.services:
                out[dbus.ObjectPath(s.path)] = s.props()
                for c in s.characteristics:
                    out[dbus.ObjectPath(c.path)] = c.props()
                    for d in c.descriptors:
                        out[dbus.ObjectPath(d.path)] = d.props()
            return out

    class Advertisement(dbus.service.Object):
        def __init__(self, bus, name):
            self.path = APP_PATH + "/advertisement"
            self.name, self.discoverable = name, False
            dbus.service.Object.__init__(self, bus, self.path)

        @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
        def GetAll(self, interface):
            return {"Type": "peripheral", "ServiceUUIDs": dbus.Array([HID_SERVICE], signature="s"),
                    "Appearance": dbus.UInt16(APPEARANCE_KEYBOARD), "LocalName": dbus.String(self.name),
                    "Discoverable": dbus.Boolean(self.discoverable)}

        @dbus.service.method(ADV)
        def Release(self):
            pass

    class Agent(dbus.service.Object):
        """Pairing without a PIN (Just Works), only while the pairing window is open."""

        def __init__(self, bus, open_now):
            self.path = APP_PATH + "/agent"
            self.open_now = open_now
            dbus.service.Object.__init__(self, bus, self.path)

        def check(self, device):
            if not self.open_now():
                log("bt-remote: refused a pairing from %s (press Pair first)" % device)
                raise Rejected("press Pair on the PiNDI first")
            log("bt-remote: pairing with %s" % device)

        @dbus.service.method(AGENT)
        def Release(self):
            pass

        @dbus.service.method(AGENT, in_signature="os")
        def AuthorizeService(self, device, uuid):
            pass  # a paired device: its services

        @dbus.service.method(AGENT, in_signature="o")
        def RequestAuthorization(self, device):
            self.check(device)

        @dbus.service.method(AGENT, in_signature="ou")
        def RequestConfirmation(self, device, passkey):
            self.check(device)

        @dbus.service.method(AGENT, in_signature="o", out_signature="s")
        def RequestPinCode(self, device):
            raise Rejected("no PIN")

        @dbus.service.method(AGENT, in_signature="o", out_signature="u")
        def RequestPasskey(self, device):
            raise Rejected("no passkey")

        @dbus.service.method(AGENT, in_signature="ouq")
        def DisplayPasskey(self, device, passkey, entered):
            pass

        @dbus.service.method(AGENT, in_signature="os")
        def DisplayPinCode(self, device, pincode):
            pass

        @dbus.service.method(AGENT)
        def Cancel(self):
            pass

    return {"Application": Application, "Advertisement": Advertisement, "Agent": Agent}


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
