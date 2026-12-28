"""The Bluetooth remote without Bluetooth: its keys (agent/web/bt_hid.py: which key each TV button becomes, a key held
while the TV repeats its button, let go on the release, on another button or when the repeats stop), the D-Bus wire
format (dbus_lite.py), and pindi-bt-remote itself on a private bus (dbus-daemon) with a stand-in for BlueZ."""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "agent"))
from web.bt_hid import (CONSUMER, HOLD_S, KEYBOARD, REPORT_MAP, TEST_KEYS, Keys, key_for,  # noqa: E402
                        parse, report)

bad = []


def check(what, ok):
    print(("ok   " if ok else "FAIL ") + "bt-remote: " + what)
    if not ok:
        bad.append(what)


class Clock:
    t = 100.0

    def __call__(self):
        return self.t


def kbd(usage):
    return KEYBOARD, bytes([0, 0, usage, 0, 0, 0, 0, 0])


def cons(usage):
    return CONSUMER, usage.to_bytes(2, "little")


KUP = kbd(0)
CUP = cons(0)

check("the report map opens and closes its two collections", REPORT_MAP.count(0xA1) == 2 and REPORT_MAP[-1] == 0xC0
      and bytes([0x85, 0x01]) in REPORT_MAP and bytes([0x85, 0x02]) in REPORT_MAP)
check("arrows, OK and the digits are keyboard keys", key_for(0x01, "android") == (KEYBOARD, 0x52) and
      key_for(0x04, "pc") == (KEYBOARD, 0x4F) and key_for(0x00, "apple") == (KEYBOARD, 0x28) and
      key_for(0x20, "android") == (KEYBOARD, 0x27) and key_for(0x21, "android") == (KEYBOARD, 0x1E) and
      key_for(0x29, "android") == (KEYBOARD, 0x26))
check("Back: Android's own Back, Esc on an Apple TV and a computer", key_for(0x0D, "android") == (CONSUMER, 0x224)
      and key_for(0x0D, "apple") == (KEYBOARD, 0x29) and key_for(0x0D, "pc") == (KEYBOARD, 0x29))
check("Home and play/pause are media keys", key_for(0x09, "android") == (CONSUMER, 0x223) and
      key_for(0x44, "android") == key_for(0x46, "apple") == (CONSUMER, 0xCD))
check("the TV's own buttons and unknown ones are no key", all(key_for(c, "android") is None
      for c in (0x40, 0x41, 0x42, 0x43, 0x6B, 0x6C, 0x6D, 0x34, 0x69, 0x05, 0x7F)))
check("an unknown kind of device is taken as Android", key_for(0x0D, "toaster") == (CONSUMER, 0x224))
check("every Try button is a key", all(key_for(c, d) for _, _, c in TEST_KEYS for d in ("android", "apple", "pc")))
check("reports: keyboard 8 bytes, media 2", report((KEYBOARD, 0x52), True) == kbd(0x52) and
      report((KEYBOARD, 0x52), False) == KUP and report((CONSUMER, 0x224), True) == cons(0x224) and
      report((CONSUMER, 0x224), False) == CUP)
check("messages from the sender", parse("key 44:01") == b"\x44\x01" and parse("key 45") == b"\x45" and
      parse("pair") is None and parse("key zz") is None and parse("key ") is None and parse(None) is None)

clock = Clock()
k = Keys("android", clock)
check("a press: the key goes down", k.message(b"\x44\x01") == [kbd(0x52)])
clock.t += 0.4
check("the TV repeats it while held: nothing new", k.message(b"\x44\x01") == [] and k.tick() == [])
clock.t += 0.4
check("still held within the repeats", k.tick() == [])
check("the release: the key comes up", k.message(b"\x45") == [KUP] and k.held is None)
check("a release with nothing held: nothing", k.message(b"\x45") == [])
check("another button while one is held: up, then down", k.message(b"\x44\x01") == [kbd(0x52)] and
      k.message(b"\x44\x0d") == [KUP, cons(0x224)])
clock.t += HOLD_S + 0.1
check("the repeats stopped (a lost release): let go", k.tick() == [CUP] and k.tick() == [])
check("a button that is no key lets go of the held one", k.message(b"\x44\x02") == [kbd(0x51)] and
      k.message(b"\x44\x40") == [KUP])
check("Play and Deck Control are taps", k.message(b"\x41\x24") == [cons(0xCD), CUP] and
      k.message(b"\x42\x03") == [cons(0xB7), CUP] and k.message(b"\x41\x99") == [])
k = Keys("apple", clock)
check("Apple TV: Back is Esc", k.message(b"\x44\x0d") == [kbd(0x29)] and k.message(b"\x45") == [KUP])

# ---------------------------------------------------------------- D-Bus: the wire format
from web.dbus_lite import (PATH, SENDER, Bus, DBusError, Variant, decode, encode, split)  # noqa: E402

check("signatures split into complete types", split("sa{sv}as(ya{oi})v") == ["s", "a{sv}", "as", "(ya{oi})", "v"])
msg = encode(1, 7, {PATH: Variant("o", "/a/b")}, "sa{sv}as(yq)ayb",
             ("x", {"k": Variant("q", 5), "l": Variant("as", ["a", "b"])}, ["p"], (1, 2), b"\x01\x02", True))
got = decode(msg + b"next")
check("a message reads back as written", got is not None and got[1] == len(msg) and got[0]["serial"] == 7 and
      got[0]["fields"][PATH] == "/a/b" and got[0]["args"] == ["x", {"k": 5, "l": ["a", "b"]}, ["p"], (1, 2),
                                                               b"\x01\x02", True])
check("an incomplete message waits for the rest", decode(msg[:-1]) is None and decode(msg[:10]) is None)
check("empty arrays still pad to their elements", decode(encode(1, 1, {}, "a(yy)", ([],)))[0]["args"] == [[]])

# ---------------------------------------------------------------- what pindi-bt-remote says when it can't start
import types  # noqa: E402

import web.bt_remote as btr  # noqa: E402

off, blocked = btr.OFF_TEXT, btr.BLOCKED_TEXT
# A Pi at the boot after Bluetooth was switched on: no adapter, so BlueZ doesn't start, and D-Bus waits for it.
check("BlueZ not there (it timed out): off until the next reboot", btr.error_text(DBusError(
    "org.freedesktop.DBus.Error.TimedOut", "Failed to activate service 'org.bluez': timed out "
    "(service_start_timeout=25000ms)"), False) == off)
check("BlueZ unknown: off until the next reboot", btr.error_text(DBusError(
    "org.freedesktop.DBus.Error.ServiceUnknown", "The name org.bluez was not provided by any .service files"),
    False) == off)
check("no system bus: off until the next reboot", btr.error_text(FileNotFoundError(2, "No such file"), False) == off)
# The boot after: Raspberry Pi OS blocks the new radio (rfkill) and BlueZ can't power it on.
check("BlueZ fails and Bluetooth is blocked: says so", btr.error_text(DBusError("org.bluez.Error.Failed", "Failed"),
                                                                       True) == blocked)
check("BlueZ fails otherwise: its own words", btr.error_text(DBusError("org.bluez.Error.Failed", "Failed"),
                                                              False) == "org.bluez.Error.Failed: Failed")
saved = btr.bt_input, btr.bt_hardware, btr.time, btr.Remote, btr.BT_DIR, btr.BT_STATUS
started = []
tmp_st = tempfile.mkdtemp()
btr.bt_input = lambda env=None: (1, {})
btr.bt_hardware = lambda: False
btr.time = types.SimpleNamespace(sleep=lambda s: None, time=time.time, monotonic=time.monotonic)
btr.Remote = lambda *a, **k: started.append(a)
btr.BT_DIR, btr.BT_STATUS = tmp_st, tmp_st + "/status"
code = btr.bt_main()
said = open(btr.BT_STATUS).read()
check("no Bluetooth adapter: off until the next reboot, without asking BlueZ",
      code == 1 and not started and "state=error" in said and "text=" + off in said)
btr.bt_input, btr.bt_hardware, btr.time, btr.Remote, btr.BT_DIR, btr.BT_STATUS = saved
shutil.rmtree(tmp_st, ignore_errors=True)
# An adapter Linux sees but BlueZ doesn't list (its firmware is missing, as with a Realtek USB adapter on a PC).
saved = btr.Bus, btr.Remote.find_adapter, btr.bt_hardware, btr.time, btr.BT_DIR, btr.BT_STATUS
btr.Bus = lambda address=None: None
btr.Remote.find_adapter = lambda self: None
btr.bt_hardware = lambda: True
btr.time = types.SimpleNamespace(sleep=lambda s: None, time=time.time, monotonic=time.monotonic)
tmp_st = tempfile.mkdtemp()
btr.BT_DIR, btr.BT_STATUS = tmp_st, tmp_st + "/status"
code = btr.Remote(1, "android").run()
check("an adapter BlueZ can't use: its firmware may be missing",
      code == 1 and "text=" + btr.BROKEN_TEXT in open(btr.BT_STATUS).read())
btr.Bus, btr.Remote.find_adapter, btr.bt_hardware, btr.time, btr.BT_DIR, btr.BT_STATUS = saved
shutil.rmtree(tmp_st, ignore_errors=True)

# Choosing the Bluetooth remote on a PC without the rfkill tool: Bluetooth on, and the remote started again.
import web.remote_source as rs  # noqa: E402

ran = []
saved = rs.bt_input, rs.bt_enabled, rs.set_bt_overlay, rs.run, rs.shutil, rs.log
rs.bt_input = lambda env=None: (1, {})
rs.bt_enabled = lambda: False
rs.set_bt_overlay = lambda on: False
rs.run = lambda *cmd, input=None: ran.append(cmd) or types.SimpleNamespace(returncode=0, stdout="", stderr="")
rs.shutil = types.SimpleNamespace(which=lambda name: None)
rs.log = lambda text: None
try:
    rs.apply_bluetooth()
    failed = ""
except Exception as e:  # noqa: BLE001
    failed = repr(e)
check("no rfkill tool: Bluetooth is switched on and the remote restarted",
      not failed and not any(c[0] == "rfkill" for c in ran) and
      ("systemctl", "restart", "pindi-bt-remote.service") in ran and
      any(c[:3] == ("systemctl", "enable", "--now") for c in ran))
rs.bt_input, rs.bt_enabled, rs.set_bt_overlay, rs.run, rs.shutil, rs.log = saved
install = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "agent", "install.sh")).read()
check("the installer adds rfkill, and USB Bluetooth firmware on a PC",
      'OPTIONAL_PACKAGES+=("rfkill")' in install and "firmware-realtek" in install)
unit = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "agent", "pindi-bt-remote.service")).read()
check("the service unblocks Bluetooth before each start, outside its sandbox",
      "\nExecStartPre=+-/usr/sbin/rfkill unblock bluetooth\n" in unit)

# ---------------------------------------------------------------- pindi-bt-remote with a stand-in for BlueZ
if not shutil.which("dbus-daemon"):
    print("skip bt-remote: no dbus-daemon (package dbus-daemon) for the BlueZ stand-in")
else:
    import web.bt_remote as br  # noqa: E402
    from web.bt_remote import (ADAPTER, ADV, AGENT, APP_PATH, GATT_CHRC, GATT_DESC, GATT_SERVICE,  # noqa: E402
                               HID_SERVICE, OM, PROPS, uuid16)

    daemon = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address"], stdout=subprocess.PIPE,
                              text=True)
    address = daemon.stdout.readline().strip()
    fake = Bus(address)  # BlueZ
    fake.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "su",
              ("org.bluez", 4))
    HCI, DEV = "/org/bluez/hci0", "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF"
    st = {"props": {}, "app": None, "adv": [], "agent": None, "removed": [], "signals": []}

    class Obj:
        def __init__(self, path, methods):
            self.methods = methods
            fake.objects[path] = self

    def managed():
        out = {HCI: {ADAPTER: {"Address": Variant("s", "00:11:22:33:44:55")}, "org.bluez.GattManager1": {},
                     "org.bluez.LEAdvertisingManager1": {}}}
        if DEV not in st["removed"]:
            out[DEV] = {"org.bluez.Device1": {"Adapter": Variant("o", HCI), "Alias": Variant("s", "Fire TV"),
                                              "Paired": Variant("b", True), "Connected": Variant("b", True)}}
        return out

    def register_app(path, options):
        sender = fake.current["fields"][SENDER]
        st["app"] = (sender, fake.call(sender, path, OM, "GetManagedObjects")[0])  # as BlueZ does, before replying

    def register_adv(path, options):
        st["adv"].append(fake.call(fake.current["fields"][SENDER], path, PROPS, "GetAll", "s", (ADV,))[0])

    Obj("/", {(OM, "GetManagedObjects"): ("", "a{oa{sa{sv}}}", managed)})
    Obj(HCI, {(PROPS, "Set"): ("ssv", "", lambda i, n, v: st["props"].__setitem__(n, v)),
              ("org.bluez.GattManager1", "RegisterApplication"): ("oa{sv}", "", register_app),
              ("org.bluez.LEAdvertisingManager1", "RegisterAdvertisement"): ("oa{sv}", "", register_adv),
              ("org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement"): ("o", "", lambda p: None),
              (ADAPTER, "RemoveDevice"): ("o", "", lambda p: st["removed"].append(p))})
    Obj("/org/bluez", {("org.bluez.AgentManager1", "RegisterAgent"): (
        "os", "", lambda p, cap: st.__setitem__("agent", (fake.current["fields"][SENDER], p, cap))),
        ("org.bluez.AgentManager1", "RequestDefaultAgent"): ("o", "", lambda p: None)})

    tmp = tempfile.mkdtemp()
    br.BT_DIR, br.BT_SOCKET, br.BT_STATUS = tmp, tmp + "/remote.sock", tmp + "/status"
    br.advertised_name = lambda: "PiNDI Test"
    br.log = lambda text: None
    remote = br.Remote(1, "android", address)
    threading.Thread(target=remote.run, daemon=True).start()

    def pump(cond, timeout=6):
        end = time.time() + timeout
        while time.time() < end:
            if cond():
                return True
            fake.process(0.05)
        return cond()

    def status():
        try:
            return open(br.BT_STATUS).read()
        except OSError:
            return ""

    def tell(text):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(text.encode(), br.BT_SOCKET)
        s.close()

    check("the adapter is switched on, named, and not pairable", pump(lambda: os.path.exists(br.BT_SOCKET)) and
          st["props"] == {"Powered": True, "Alias": "PiNDI Test", "Discoverable": False, "Pairable": False})
    sender, tree = st["app"] or ("", {})
    services = {ifs[GATT_SERVICE]["UUID"] for ifs in tree.values() if GATT_SERVICE in ifs}
    check("BlueZ gets the HID, battery and device information services",
          services == {HID_SERVICE, uuid16(0x180F), uuid16(0x180A)})
    chars = {p: ifs[GATT_CHRC] for p, ifs in tree.items() if GATT_CHRC in ifs}
    rmap = [p for p, c in chars.items() if c["UUID"] == uuid16(0x2A4B)]
    check("the report map reads back", len(rmap) == 1 and
          fake.call(sender, rmap[0], GATT_CHRC, "ReadValue", "a{sv}", ({},))[0] == bytes(br.REPORT_MAP))
    refs = {}
    for p, ifs in tree.items():
        if GATT_DESC in ifs and ifs[GATT_DESC]["UUID"] == uuid16(0x2908):
            refs[bytes(fake.call(sender, p, GATT_DESC, "ReadValue", "a{sv}", ({},))[0])] = \
                ifs[GATT_DESC]["Characteristic"]
    check("report references: keyboard and media input, keyboard output",
          sorted(refs) == [b"\x01\x01", b"\x01\x02", b"\x02\x01"] and
          all("notify" in chars[refs[k]]["Flags"] for k in (b"\x01\x01", b"\x02\x01")))
    adv = st["adv"][-1] if st["adv"] else {}
    check("it advertises as a keyboard, not findable yet", adv.get("LocalName") == "PiNDI Test" and
          adv.get("Appearance") == 0x03C1 and adv.get("Discoverable") is False and
          adv.get("ServiceUUIDs") == [HID_SERVICE])
    check("its pairing agent: no PIN", st["agent"] is not None and st["agent"][2] == "NoInputNoOutput")
    check("the status: connected to the paired device", pump(lambda: "state=connected" in status()) and
          "Connected to Fire TV" in status())
    agent_sender, agent_path = (st["agent"] or ("", ""))[:2]
    try:
        fake.call(agent_sender, agent_path, AGENT, "RequestConfirmation", "ou", (DEV, 123456))
        refused = ""
    except DBusError as e:
        refused = e.name
    check("a pairing before Pair is refused", refused == "org.bluez.Error.Rejected")

    tell("pair")
    check("Pair: pairable and findable", pump(lambda: st["props"]["Pairable"] is True and
                                              st["adv"][-1].get("Discoverable") is True and
                                              "state=pairing" in status()))
    try:
        accepted = fake.call(agent_sender, agent_path, AGENT, "RequestConfirmation", "ou", (DEV, 123456)) == []
    except DBusError:
        accepted = False
    check("a pairing in the window is accepted", accepted)
    remote.pair_until = 0
    check("when the window closes: neither", pump(lambda: st["props"]["Pairable"] is False and
                                                   st["adv"][-1].get("Discoverable") is False))

    kb = refs.get(b"\x01\x01", "")
    fake.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s",
              ("type='signal',interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",))
    fake.on_signal = lambda m: st["signals"].append((m["fields"][PATH], m["args"]))
    tell("key 44:01")
    tell("key 45")
    pump(lambda: False, 0.4)
    check("no key before the device asks for them", not st["signals"])
    fake.call(sender, kb, GATT_CHRC, "StartNotify")
    tell("key 44:01")
    tell("key 45")
    down = (kb, [GATT_CHRC, {"Value": bytes([0, 0, 0x52, 0, 0, 0, 0, 0])}, []])
    up = (kb, [GATT_CHRC, {"Value": bytes(8)}, []])
    check("a button and its release: the up arrow pressed and let go", pump(lambda: len(st["signals"]) >= 2) and
          st["signals"][:2] == [down, up])
    check("introspection lists its methods", "GetManagedObjects" in
          fake.call(sender, APP_PATH, "org.freedesktop.DBus.Introspectable", "Introspect")[0])
    try:
        fake.call(sender, APP_PATH, "x.y", "Nope")
        unknown = ""
    except DBusError as e:
        unknown = e.name
    check("an unknown method is an error, and the remote goes on",
          unknown == "org.freedesktop.DBus.Error.UnknownMethod")
    tell("forget")
    check("Forget removes the paired device", pump(lambda: st["removed"] == [DEV]) and
          pump(lambda: "state=ready" in status()))
    daemon.terminate()


print("bt-remote: %d failure%s" % (len(bad), "" if len(bad) == 1 else "s"))
sys.exit(1 if bad else 0)
